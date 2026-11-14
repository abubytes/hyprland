// Session lock test client: locks the session with a lock surface on every output and records,
// one line each, to the log file given as argv[1]:
//   locked <ms since the lock request>   when the compositor confirms the lock
//   enter <output name> / leave           keyboard focus on our lock surfaces
//   finished                              when the compositor refuses or ends the lock
// It unlocks and exits once the file named by argv[2] exists.

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland.hpp>
#include <ext-session-lock-v1.hpp>

#include <hyprutils/memory/Casts.hpp>
#include <hyprutils/memory/SharedPtr.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

using namespace Hyprutils::Memory;
using namespace Hyprutils::OS;

struct SOutput {
    CSharedPointer<CCWlOutput>                output;
    std::string                               name;
    CSharedPointer<CCWlSurface>               surface;
    CSharedPointer<CCExtSessionLockSurfaceV1> lockSurface;
    CSharedPointer<CCWlShmPool>               pool;
    CSharedPointer<CCWlBuffer>                buffer;
    CFileDescriptor                           fd;
};

struct SState {
    CSharedPointer<CCWlRegistry>              registry;
    CSharedPointer<CCWlCompositor>            compositor;
    CSharedPointer<CCWlShm>                   shm;
    CSharedPointer<CCWlSeat>                  seat;
    CSharedPointer<CCWlKeyboard>              keyboard;
    CSharedPointer<CCExtSessionLockManagerV1> manager;
    CSharedPointer<CCExtSessionLockV1>        lock;
    std::vector<CSharedPointer<SOutput>>      outputs;
    std::ofstream                             log;
    bool                                      finished = false;
};

static void logLine(SState& state, const std::string& line) {
    state.log << line << "\n";
    state.log.flush();
}

int main(int argc, char** argv) {
    if (argc < 3)
        return 1;

    const std::string UNLOCK_FILE = argv[2];
    const auto        DISPLAY     = wl_display_connect(nullptr);
    if (!DISPLAY)
        return 1;

    SState state;
    state.log.open(argv[1], std::ios::app);

    state.registry = makeShared<CCWlRegistry>(rc<wl_proxy*>(wl_display_get_registry(DISPLAY)));
    state.registry->setGlobal([&state](CCWlRegistry* registry, uint32_t id, const char* interface, uint32_t version) {
        const std::string INTERFACE = interface;
        const auto        REG       = rc<wl_registry*>(registry->resource());
        if (INTERFACE == "wl_compositor")
            state.compositor = makeShared<CCWlCompositor>(rc<wl_proxy*>(wl_registry_bind(REG, id, &wl_compositor_interface, std::min(version, 4U))));
        else if (INTERFACE == "wl_shm")
            state.shm = makeShared<CCWlShm>(rc<wl_proxy*>(wl_registry_bind(REG, id, &wl_shm_interface, 1)));
        else if (INTERFACE == "wl_seat")
            state.seat = makeShared<CCWlSeat>(rc<wl_proxy*>(wl_registry_bind(REG, id, &wl_seat_interface, std::min(version, 5U))));
        else if (INTERFACE == "ext_session_lock_manager_v1")
            state.manager = makeShared<CCExtSessionLockManagerV1>(rc<wl_proxy*>(wl_registry_bind(REG, id, &ext_session_lock_manager_v1_interface, 1)));
        else if (INTERFACE == "wl_output") {
            auto output    = makeShared<SOutput>();
            output->output = makeShared<CCWlOutput>(rc<wl_proxy*>(wl_registry_bind(REG, id, &wl_output_interface, std::min(version, 4U))));
            output->output->setName([output](CCWlOutput*, const char* name) { output->name = name; });
            state.outputs.emplace_back(output);
        }
    });

    if (wl_display_roundtrip(DISPLAY) < 0 || wl_display_roundtrip(DISPLAY) < 0 || !state.compositor || !state.shm || !state.seat || !state.manager)
        return 1;

    state.keyboard = makeShared<CCWlKeyboard>(state.seat->sendGetKeyboard());
    state.keyboard->setKeymap([](CCWlKeyboard*, enum wl_keyboard_keymap_format, int32_t fd, uint32_t) { close(fd); });
    state.keyboard->setEnter([&state](CCWlKeyboard*, uint32_t, wl_proxy* surface, wl_array*) {
        std::string name = "?";
        for (const auto& o : state.outputs) {
            if (o->surface && rc<wl_proxy*>(o->surface->resource()) == surface)
                name = o->name;
        }
        logLine(state, std::format("enter {}", name));
    });
    state.keyboard->setLeave([&state](CCWlKeyboard*, uint32_t, wl_proxy*) { logLine(state, "leave"); });

    const auto START = std::chrono::steady_clock::now();
    state.lock       = makeShared<CCExtSessionLockV1>(state.manager->sendLock());
    state.lock->setLocked([&state, START](CCExtSessionLockV1*) {
        logLine(state, std::format("locked {}", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - START).count()));
    });
    state.lock->setFinished([&state](CCExtSessionLockV1*) {
        logLine(state, "finished");
        state.finished = true;
    });

    for (const auto& output : state.outputs) {
        output->surface     = makeShared<CCWlSurface>(state.compositor->sendCreateSurface());
        output->lockSurface = makeShared<CCExtSessionLockSurfaceV1>(state.lock->sendGetLockSurface(output->surface->resource(), output->output->resource()));
        output->lockSurface->setConfigure([&state, output](CCExtSessionLockSurfaceV1*, uint32_t serial, uint32_t width, uint32_t height) {
            output->lockSurface->sendAckConfigure(serial);

            const size_t STRIDE = sc<size_t>(width) * 4;
            const size_t BYTES  = STRIDE * height;
            output->fd          = CFileDescriptor{memfd_create("session-lock", MFD_CLOEXEC)};
            if (output->fd.get() < 0 || ftruncate(output->fd.get(), sc<off_t>(BYTES)) < 0)
                return;

            output->pool   = makeShared<CCWlShmPool>(state.shm->sendCreatePool(output->fd.get(), sc<int32_t>(BYTES)));
            output->buffer = makeShared<CCWlBuffer>(output->pool->sendCreateBuffer(0, width, height, sc<int32_t>(STRIDE), WL_SHM_FORMAT_XRGB8888));
            output->surface->sendAttach(output->buffer.get(), 0, 0);
            output->surface->sendDamage(0, 0, width, height);
            output->surface->sendCommit();
        });
    }

    const int FD = wl_display_get_fd(DISPLAY);
    while (!state.finished) {
        if (std::filesystem::exists(UNLOCK_FILE)) {
            state.lock->sendUnlockAndDestroy();
            wl_display_roundtrip(DISPLAY);
            logLine(state, "unlocked");
            wl_display_disconnect(DISPLAY);
            return 0;
        }

        wl_display_flush(DISPLAY);
        pollfd pfd = {.fd = FD, .events = POLLIN};
        if (poll(&pfd, 1, 50) > 0 && wl_display_dispatch(DISPLAY) < 0)
            break;
        wl_display_dispatch_pending(DISPLAY);
    }

    wl_display_disconnect(DISPLAY);
    return state.finished ? 2 : 1;
}
