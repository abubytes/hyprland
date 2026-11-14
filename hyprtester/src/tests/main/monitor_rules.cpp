#include "../../hyprctlCompat.hpp"
#include "../../shared.hpp"
#include "../shared.hpp"
#include "tests.hpp"
#include "../clients/build.hpp"

#include <chrono>
#include <format>
#include <optional>
#include <string>
#include <thread>

#include <hyprutils/utils/ScopeGuard.hpp>
#include <hyprutils/memory/Casts.hpp>
#include <hyprutils/memory/UniquePtr.hpp>

#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <hyprutils/os/Process.hpp>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Hyprutils::Utils;
using namespace Hyprutils::Memory;
using namespace Hyprutils::OS;

static constexpr const char* TEST_MIRROR_SOURCE = "HYPRTEST-MIRROR-SOURCE";
static constexpr const char* TEST_MIRROR_TARGET = "HYPRTEST-MIRROR-TARGET";

static std::string           monitorBlock(const std::string& response, const std::string& name) {
    const auto HEADER = std::format("Monitor {} (ID ", name);
    const auto BEGIN  = response.find(HEADER);

    if (BEGIN == std::string::npos)
        return "";

    const auto END = response.find("\n\n", BEGIN);
    return response.substr(BEGIN, END == std::string::npos ? std::string::npos : END - BEGIN);
}

static std::string monitorBlock(const std::string& name, bool all = true) {
    return monitorBlock(getFromSocket(all ? "/monitors all" : "/monitors"), name);
}

static std::optional<std::string> monitorID(const std::string& name) {
    const auto BLOCK = monitorBlock(name);
    const auto BEGIN = BLOCK.find("(ID ");

    if (BEGIN == std::string::npos)
        return std::nullopt;

    const auto END = BLOCK.find("):", BEGIN);
    if (END == std::string::npos)
        return std::nullopt;

    return BLOCK.substr(BEGIN + 4, END - BEGIN - 4);
}

static bool waitForMonitor(const std::string& name, bool present, bool all = true) {
    for (int i = 0; i < 50; ++i) {
        const bool IS_PRESENT = !monitorBlock(name, all).empty();
        if (IS_PRESENT == present)
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return false;
}

static bool waitForMirror(const std::string& source, const std::string& targetID) {
    const auto MIRROR = std::format("mirrorOf: {}", targetID);

    for (int i = 0; i < 50; ++i) {
        if (monitorBlock(source).contains(MIRROR))
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return false;
}

static std::string expectMonitorRenderStages(const std::string& name, bool mirror, std::optional<bool> workspaceProbe = std::nullopt) {
    CScopeGuard resetRecording([] { getFromSocket("/eval hl.plugin.test.reset_monitor_render_recording()"); });
    const auto  ARMED =
        getFromSocket(std::format("/eval hl.plugin.test.arm_monitor_render_recording('{}'{})", name, workspaceProbe ? (*workspaceProbe ? ", true" : ", false") : ""));
    if (ARMED != "ok")
        return ARMED;

    std::string result;
    for (int i = 0; i < 50; ++i) {
        result = getFromSocket(std::format("/eval hl.plugin.test.check_monitor_render_recording({})", mirror ? "true" : "false"));
        if (!result.contains("Monitor render pending:"))
            return result;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return std::format("Timed out waiting for {} frame on '{}': {}", mirror ? "mirror" : "normal", name, result);
}

static void removeMirrorTestOutputs() {
    if (!monitorBlock(TEST_MIRROR_TARGET, false).empty()) {
        getFromSocket(std::format("/output remove {}", TEST_MIRROR_TARGET));
        waitForMonitor(TEST_MIRROR_TARGET, false);
        waitForMonitor(TEST_MIRROR_SOURCE, true, false);
    }

    if (!monitorBlock(TEST_MIRROR_SOURCE, false).empty()) {
        getFromSocket(std::format("/output remove {}", TEST_MIRROR_SOURCE));
        waitForMonitor(TEST_MIRROR_SOURCE, false);
    }

    getFromSocket("/reload");
}

TEST_CASE(monitorMirrorAppliedWhenTargetAppears) {
    removeMirrorTestOutputs();
    CScopeGuard guard = {[]() { removeMirrorTestOutputs(); }};

    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', mode = '1920x1080@60', position = 'auto-right', scale = '1', mirror = '{}' }}); "
                                 "hl.monitor({{ output = '{}', mode = '1920x1080@60', position = 'auto-right', scale = '1' }})",
                                 TEST_MIRROR_SOURCE, TEST_MIRROR_TARGET, TEST_MIRROR_TARGET)));

    OK(getFromSocket(std::format("/output create headless {}", TEST_MIRROR_SOURCE)));
    ASSERT(waitForMonitor(TEST_MIRROR_SOURCE, true), true);
    EXPECT_CONTAINS(monitorBlock(TEST_MIRROR_SOURCE), "mirrorOf: none");
    EXPECT(monitorBlock(TEST_MIRROR_SOURCE, false).empty(), false);
    OK(expectMonitorRenderStages(TEST_MIRROR_SOURCE, false));

    OK(getFromSocket(std::format("/output create headless {}", TEST_MIRROR_TARGET)));
    ASSERT(waitForMonitor(TEST_MIRROR_TARGET, true), true);

    const auto TARGET_ID = monitorID(TEST_MIRROR_TARGET);
    ASSERT(TARGET_ID.has_value(), true);
    ASSERT(waitForMirror(TEST_MIRROR_SOURCE, *TARGET_ID), true);
    EXPECT(monitorBlock(TEST_MIRROR_SOURCE, false).empty(), true);
    EXPECT(monitorBlock(TEST_MIRROR_TARGET, false).empty(), false);
    OK(expectMonitorRenderStages(TEST_MIRROR_SOURCE, true));
    OK(expectMonitorRenderStages(TEST_MIRROR_TARGET, false));
    // Exercise resource isolation with an existing monitor-owned mirror cache.
    OK(getFromSocket("/eval hl.config({ misc = { disable_hyprland_logo = true, disable_splash_rendering = true } })"));
    OK(expectMonitorRenderStages(TEST_MIRROR_TARGET, false, false));
    ASSERT_CONTAINS(getFromSocket("/version"), "Hyprland");

    OK(getFromSocket(std::format("/output remove {}", TEST_MIRROR_TARGET)));
    ASSERT(waitForMonitor(TEST_MIRROR_TARGET, false), true);
    ASSERT(waitForMonitor(TEST_MIRROR_SOURCE, true, false), true);
    EXPECT_CONTAINS(monitorBlock(TEST_MIRROR_SOURCE), "mirrorOf: none");
    OK(expectMonitorRenderStages(TEST_MIRROR_SOURCE, false));

    OK(getFromSocket(std::format("/output create headless {}", TEST_MIRROR_TARGET)));
    ASSERT(waitForMonitor(TEST_MIRROR_TARGET, true), true);

    const auto RECREATED_TARGET_ID = monitorID(TEST_MIRROR_TARGET);
    ASSERT(RECREATED_TARGET_ID.has_value(), true);
    ASSERT(waitForMirror(TEST_MIRROR_SOURCE, *RECREATED_TARGET_ID), true);
    EXPECT(monitorBlock(TEST_MIRROR_SOURCE, false).empty(), true);
    OK(expectMonitorRenderStages(TEST_MIRROR_SOURCE, true));
}

TEST_CASE(monitorBackgroundWorkspaceAndXpMode) {
    removeMirrorTestOutputs();
    CScopeGuard cleanup([] { removeMirrorTestOutputs(); });
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', mode = '1920x1080@60', position = 'auto-right', scale = '1' }}); "
                                 "hl.config({{ misc = {{ disable_hyprland_logo = true, disable_splash_rendering = true }} }})",
                                 TEST_MIRROR_SOURCE)));
    OK(getFromSocket(std::format("/output create headless {}", TEST_MIRROR_SOURCE)));
    ASSERT(waitForMonitor(TEST_MIRROR_SOURCE, true, false), true);
    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", TEST_MIRROR_SOURCE)));
    for (const bool XP_MODE : {false, true}) {
        OK(getFromSocket(std::format("/eval hl.config({{ render = {{ xp_mode = {} }} }})", XP_MODE ? "true" : "false")));
        for (const bool WITH_WORKSPACE : {true, false}) {
            NLog::log("Checking background: workspace {}, xp_mode {}", WITH_WORKSPACE, XP_MODE);
            EXPECT_OK(expectMonitorRenderStages(TEST_MIRROR_SOURCE, false, WITH_WORKSPACE));
        }
    }
}

static constexpr const char* TEST_SPLIT_OUTPUT = "HYPRTEST-SPLIT";
static constexpr const char* TEST_SPLIT_RULE   = "mode = '2560x1440@60', scale = '1', split = 'cols:3fr|1fr', disabled = false";

static const std::string     SPLIT_MAIN = std::format("{}~1", TEST_SPLIT_OUTPUT);
static const std::string     SPLIT_SIDE = std::format("{}~2", TEST_SPLIT_OUTPUT);

// collects socket2 lines of one event type
class CSocket2Collector {
  public:
    CSocket2Collector(std::string event) : m_event(std::move(event)) {
        const auto XDG  = getenv("XDG_RUNTIME_DIR");
        const auto PATH = std::format("{}/hypr/{}/.socket2.sock", XDG ? XDG : "/tmp", HIS);

        m_fd             = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        sockaddr_un addr = {.sun_family = AF_UNIX};
        strncpy(addr.sun_path, PATH.c_str(), sizeof(addr.sun_path) - 1);
        if (m_fd >= 0 && connect(m_fd, rc<sockaddr*>(&addr), sizeof(addr)) != 0) {
            close(m_fd);
            m_fd = -1;
        }
    }

    ~CSocket2Collector() {
        if (m_fd >= 0)
            close(m_fd);
    }

    // everything received since the last call, settling for a moment first
    std::vector<std::string> take() {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        char buf[4096];
        while (m_fd >= 0) {
            const auto LEN = read(m_fd, buf, sizeof(buf));
            if (LEN <= 0)
                break;
            m_buffer.append(buf, LEN);
        }

        std::vector<std::string> result;
        size_t                   nl = 0;
        while ((nl = m_buffer.find('\n')) != std::string::npos) {
            const auto LINE = m_buffer.substr(0, nl);
            m_buffer.erase(0, nl + 1);
            if (LINE.starts_with(m_event + ">>"))
                result.emplace_back(LINE.substr(m_event.size() + 2));
        }
        return result;
    }

    bool good() const {
        return m_fd >= 0;
    }

  private:
    int         m_fd = -1;
    std::string m_event;
    std::string m_buffer;
};

static void removeSplitTestOutput() {
    Tests::killAllWindows();
    Tests::killAllLayers();

    if (!monitorBlock(TEST_SPLIT_OUTPUT).empty()) {
        getFromSocket(std::format("/output remove {}", TEST_SPLIT_OUTPUT));
        waitForMonitor(TEST_SPLIT_OUTPUT, false);
    }

    getFromSocket("/reload");
}

static bool waitForMonitorBlock(const std::string& name, const std::string& needle) {
    for (int i = 0; i < 50; ++i) {
        if (monitorBlock(name, false).contains(needle))
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return false;
}

static std::string activeWorkspaceOf(const std::string& name) {
    const auto BLOCK = monitorBlock(name, false);
    const auto BEGIN = BLOCK.find("active workspace: ");
    if (BEGIN == std::string::npos)
        return "";

    return BLOCK.substr(BEGIN, BLOCK.find('\n', BEGIN) - BEGIN);
}

static std::string clientBlock(const std::string& cls) {
    const auto CLIENTS = getFromSocket("/clients");
    const auto AT      = CLIENTS.find(std::format("class: {}\n", cls));
    if (AT == std::string::npos)
        return "";

    const auto BEGIN = CLIENTS.rfind("Window ", AT);
    const auto END   = CLIENTS.find("\n\n", AT);
    return CLIENTS.substr(BEGIN, END == std::string::npos ? std::string::npos : END - BEGIN);
}

// placement and state of a client, without fields that legitimately change (focus history)
static std::string clientPlacement(const std::string& cls) {
    const auto  BLOCK = clientBlock(cls);
    std::string result;
    for (const auto& key : {"at: ", "size: ", "workspace: ", "floating: ", "monitor: ", "pinned: "}) {
        const auto AT = BLOCK.find(std::format("\t{}", key));
        if (AT != std::string::npos)
            result += BLOCK.substr(AT + 1, BLOCK.find('\n', AT) - AT - 1) + ";";
    }
    return result;
}

// focus moves off a hidden head asynchronously (next event loop iteration)
static bool waitForActiveNot(const std::string& cls) {
    for (int i = 0; i < 30; ++i) {
        if (!getFromSocket("/activewindow").contains(std::format("class: {}\n", cls)))
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return false;
}

// "x y" of a logical monitor, from its hyprctl block ("1920x1440@60.00000 at 1920x0")
static std::pair<int, int> monitorPosition(const std::string& name) {
    const auto BLOCK = monitorBlock(name, false);
    const auto AT    = BLOCK.find(" at ");
    if (AT == std::string::npos)
        return {};

    const auto POS = BLOCK.substr(AT + 4, BLOCK.find('\n', AT) - AT - 4);
    const auto X   = POS.find('x');
    return {std::stoi(POS.substr(0, X)), std::stoi(POS.substr(X + 1))};
}

static bool pluginOk(const std::string& expr) {
    return getFromSocket(std::format("/eval {}", expr)) == "ok";
}

static bool waitForPlugin(const std::string& expr, bool want = true) {
    for (int i = 0; i < 30; ++i) {
        if (pluginOk(expr) == want)
            return true;

        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    return false;
}

static std::string splitMaximize(const std::string& action, const std::string& monitor) {
    const auto RESULT = getFromSocket(std::format("/dispatch hl.dsp.split_maximize({{ action = '{}', monitor = '{}' }})", action, monitor));
    Tests::sync();
    return RESULT;
}

static bool createSplitTestOutput() {
    if (getFromSocket(std::format("/eval hl.monitor({{ output = '{}', position = 'auto-right', {} }})", TEST_SPLIT_OUTPUT, TEST_SPLIT_RULE)) != "ok")
        return false;
    if (getFromSocket(std::format("/output create headless {}", TEST_SPLIT_OUTPUT)) != "ok")
        return false;
    return waitForMonitor(SPLIT_MAIN, true, false) && waitForMonitor(SPLIT_SIDE, true, false);
}

TEST_CASE(monitorSplitMaximize) {
    removeSplitTestOutput();
    CScopeGuard cleanup([] { removeSplitTestOutput(); });

    const auto& MAIN = SPLIT_MAIN;
    const auto& SIDE = SPLIT_SIDE;

    ASSERT(createSplitTestOutput(), true);
    ASSERT_CONTAINS(monitorBlock(MAIN, false), "1920x1440@");
    ASSERT_CONTAINS(monitorBlock(SIDE, false), "640x1440@");

    // XWayland sees each head at its own offset inside the physical output
    EXPECT(pluginOk(std::format("hl.plugin.test.check_xwayland_offset('{}', 0, 0)", MAIN)), true);
    EXPECT(pluginOk(std::format("hl.plugin.test.check_xwayland_offset('{}', 1920, 0)", SIDE)), true);

    CSocket2Collector events("splitmaximize");
    ASSERT(events.good(), true);

    // one window on each head; the main one fullscreen
    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SIDE)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '42' })"));
    SPAWN_KITTY("split_side");
    const auto SIDE_AT   = Tests::getAttribute(getFromSocket("/activewindow"), "at");
    const auto SIDE_SIZE = Tests::getAttribute(getFromSocket("/activewindow"), "size");
    const auto SIDE_WS   = activeWorkspaceOf(SIDE);
    ASSERT_CONTAINS(SIDE_WS, "42");

    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", MAIN)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '41' })"));
    SPAWN_KITTY("split_main");
    OK(getFromSocket("/dispatch hl.dsp.window.fullscreen({ window = 'class:split_main' })"));
    Tests::sync();
    ASSERT(Tests::getAttribute(getFromSocket("/activewindow"), "size"), "1920,1440");

    // the physical output name is not a head
    EXPECT_CONTAINS(splitMaximize("toggle", TEST_SPLIT_OUTPUT), "is a split output");
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "splitMaximized: no");

    // maximize: the main head takes the whole panel, the side head keeps its workspace but is hidden
    OK(splitMaximize("toggle", MAIN));
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "2560x1440@");
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "splitMaximized: yes");
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "splitHidden: yes");
    EXPECT(activeWorkspaceOf(SIDE), SIDE_WS);
    EXPECT(getFromSocket(std::format("/repl hl.get_monitor('{}').split_hidden", SIDE)), "true");
    EXPECT(Tests::getAttribute(getFromSocket("/activewindow"), "size"), "2560,1440");
    EXPECT(events.take(), (std::vector<std::string>{std::format("{},{}", TEST_SPLIT_OUTPUT, MAIN)}));

    // the hidden head and its windows cannot take focus
    EXPECT_CONTAINS(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SIDE)), "hidden");
    EXPECT_CONTAINS(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_side' })"), "hidden");
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_main");

    // a new window while maximized lands on the maximized head
    OK(getFromSocket("/dispatch hl.dsp.window.fullscreen({ window = 'class:split_main' })"));
    SPAWN_KITTY("split_new");
    EXPECT_CONTAINS(clientBlock("split_new"), "workspace: 41 (41)");
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_new");
    getFromSocket("/dispatch hl.dsp.window.close({ window = 'class:split_new' })");
    Tests::waitUntilWindowsN(2);
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })"));
    OK(getFromSocket("/dispatch hl.dsp.window.fullscreen({ window = 'class:split_main' })"));
    Tests::sync();

    // the state survives a rebuild of the split heads (rule re-applied with another position)
    const auto ORIGIN     = monitorBlock(MAIN, false).substr(monitorBlock(MAIN, false).find(" at ") + 4);
    const auto ORIGIN_POS = ORIGIN.substr(0, ORIGIN.find('\n'));
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', position = '20000x200', {} }})", TEST_SPLIT_OUTPUT, TEST_SPLIT_RULE)));
    EXPECT(waitForMonitorBlock(MAIN, "2560x1440@60.00000 at 20000x200"), true);
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "splitHidden: yes");
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', position = '{}', {} }})", TEST_SPLIT_OUTPUT, ORIGIN_POS, TEST_SPLIT_RULE)));
    EXPECT(waitForMonitorBlock(MAIN, std::format("2560x1440@60.00000 at {}", ORIGIN_POS)), true);
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "splitHidden: yes");
    EXPECT(events.take(), (std::vector<std::string>{}));

    // enabling the other head while one is maximized switches which one is maximized
    OK(splitMaximize("enable", SIDE));
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "2560x1440@");
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "splitMaximized: yes");
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "splitHidden: yes");
    EXPECT(events.take(), (std::vector<std::string>{std::format("{},{}", TEST_SPLIT_OUTPUT, SIDE)}));
    EXPECT(waitForActiveNot("split_main"), true);

    // restore: split geometry, same workspaces, side window untouched
    OK(splitMaximize("toggle", MAIN));
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "1920x1440@");
    EXPECT_CONTAINS(monitorBlock(MAIN, false), "splitMaximized: no");
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "splitHidden: no");
    EXPECT(activeWorkspaceOf(SIDE), SIDE_WS);
    EXPECT(events.take(), (std::vector<std::string>{std::format("{},", TEST_SPLIT_OUTPUT)}));
    EXPECT_CONTAINS(clientBlock("split_main"), "size: 1920,1440");

    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_side' })"));
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_side");
    EXPECT(Tests::getAttribute(getFromSocket("/activewindow"), "at"), SIDE_AT);
    EXPECT(Tests::getAttribute(getFromSocket("/activewindow"), "size"), SIDE_SIZE);

    // a monitor without a split: no-op that says so
    EXPECT_CONTAINS(getFromSocket("/dispatch hl.dsp.split_maximize({ monitor = 'HEADLESS-2' })"), "not split");
    EXPECT(events.take(), (std::vector<std::string>{}));
}

TEST_CASE(monitorSplitMaximizeHiddenFocus) {
    removeSplitTestOutput();
    CScopeGuard cleanup([] { removeSplitTestOutput(); });

    const auto& MAIN = SPLIT_MAIN;
    const auto& SIDE = SPLIT_SIDE;
    ASSERT(createSplitTestOutput(), true);

    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SIDE)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '42' })"));
    SPAWN_KITTY("split_pin");
    OK(getFromSocket("/dispatch hl.dsp.window.float({ action = 'enable', window = 'class:split_pin' })"));
    OK(getFromSocket("/dispatch hl.dsp.window.pin({ action = 'enable', window = 'class:split_pin' })"));
    const auto PIN_BEFORE = clientPlacement("split_pin");
    ASSERT_CONTAINS(PIN_BEFORE, "pinned: 1");

    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", MAIN)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '41' })"));
    SPAWN_KITTY("split_main");
    SPAWN_KITTY("split_main2");
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })"));

    // a pinned window on the hidden head is neither focusable nor moved onto the maximized head
    OK(splitMaximize("enable", MAIN));
    EXPECT_CONTAINS(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_pin' })"), "hidden");
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_main");
    EXPECT_CONTAINS(clientBlock("split_pin"), "workspace: 42 (42)");
    OK(splitMaximize("disable", MAIN));
    EXPECT(clientPlacement("split_pin"), PIN_BEFORE);

    // pointer focus follows what is under the unmoved cursor: off the hidden head on maximize (also
    // after a click), and back onto it on restore without any motion
    const auto SIDE_POS = monitorPosition(SIDE);
    OK(getFromSocket(std::format("/dispatch hl.dsp.cursor.move({{ x = {}, y = {} }})", SIDE_POS.first + 320, SIDE_POS.second + 720)));
    EXPECT(waitForPlugin("hl.plugin.test.check_pointer_focus_window('split_pin')"), true);
    const auto CURSOR_ON_PIN = getFromSocket("/cursorpos");
    OK(splitMaximize("enable", MAIN));
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_window('split_pin')"), false);
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_window('split_main')") || pluginOk("hl.plugin.test.check_pointer_focus_window('split_main2')"), true);
    OK(getFromSocket("/eval hl.plugin.test.click(272, 1)"));
    OK(getFromSocket("/eval hl.plugin.test.click(272, 0)"));
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_window('split_pin')"), false);
    EXPECT(getFromSocket("/cursorpos"), CURSOR_ON_PIN);
    OK(splitMaximize("disable", MAIN));
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_window('split_pin')"), true);
    EXPECT(getFromSocket("/cursorpos"), CURSOR_ON_PIN);

    // same for a layer on the hidden head
    auto ptrLayer = Tests::spawnLayerKitty("split_ptrlayer", {"--output-name", SIDE, "--layer", "overlay", "--focus-policy", "not-allowed", "--edge", "top"});
    ASSERT(!!ptrLayer, true);
    OK(getFromSocket(std::format("/dispatch hl.dsp.cursor.move({{ x = {}, y = {} }})", SIDE_POS.first + 320, SIDE_POS.second + 5)));
    EXPECT(waitForPlugin("hl.plugin.test.check_pointer_focus_layer('split_ptrlayer')"), true);
    OK(splitMaximize("enable", MAIN));
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_layer('split_ptrlayer')"), false);
    OK(splitMaximize("disable", MAIN));
    EXPECT(pluginOk("hl.plugin.test.check_pointer_focus_layer('split_ptrlayer')"), true);
    Tests::killAllLayers();
    Tests::sync();

    // a keyboard-exclusive layer on the hidden head loses focus on maximize, cannot block window
    // focus while hidden, and gets it back on restore
    auto layer = Tests::spawnLayerKitty("split_overlay", {"--output-name", SIDE, "--layer", "overlay", "--focus-policy", "exclusive", "--edge", "top"});
    ASSERT(!!layer, true);
    Tests::sync();
    getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main2' })");
    EXPECT_NOT_CONTAINS(getFromSocket("/activewindow"), "class: split_main2"); // blocked by the visible exclusive overlay
    OK(splitMaximize("enable", MAIN));
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main2' })"));
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_main2");
    OK(splitMaximize("disable", MAIN));
    getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })");
    EXPECT_NOT_CONTAINS(getFromSocket("/activewindow"), "class: split_main\n"); // exclusive overlay is back in charge
    EXPECT(pluginOk("hl.plugin.test.check_keyboard_focus_layer('split_overlay')"), true);
    Tests::killAllLayers();
    Tests::sync();

    // a keyboard-exclusive layer started on the hidden head while maximized does not get focus
    // until the split is restored
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })"));
    OK(splitMaximize("enable", MAIN));
    auto lateLayer = Tests::spawnLayerKitty("split_overlay2", {"--output-name", SIDE, "--layer", "overlay", "--focus-policy", "exclusive", "--edge", "top"});
    ASSERT(!!lateLayer, true);
    Tests::sync();
    EXPECT(pluginOk("hl.plugin.test.check_keyboard_focus_layer('split_overlay2')"), false);
    EXPECT(pluginOk("hl.plugin.test.check_keyboard_focus_window('split_main')"), true);
    OK(splitMaximize("disable", MAIN));
    EXPECT(waitForPlugin("hl.plugin.test.check_keyboard_focus_layer('split_overlay2')"), true);
    Tests::killAllLayers();
    Tests::sync();

    // explicit targets on the hidden head are allowed, but neither focus nor the cursor follow
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })"));
    OK(splitMaximize("enable", MAIN));
    OK(getFromSocket("/dispatch hl.dsp.cursor.move({ x = 2400, y = 500 })"));
    const auto CURSOR = getFromSocket("/cursorpos");
    OK(getFromSocket("/dispatch hl.dsp.window.move({ workspace = '42', window = 'class:split_main2' })"));
    EXPECT_CONTAINS(clientBlock("split_main2"), "workspace: 42 (42)");
    EXPECT(getFromSocket("/cursorpos"), CURSOR);
    EXPECT(waitForActiveNot("split_main2"), true);

    const auto WINDOWS = Tests::windowCount();
    OK(getFromSocket("/dispatch hl.dsp.exec_cmd('kitty --class split_exec', { workspace = '42' })"));
    Tests::waitUntilWindowsN(WINDOWS + 1);
    EXPECT_CONTAINS(clientBlock("split_exec"), "workspace: 42 (42)");
    EXPECT(getFromSocket("/cursorpos"), CURSOR);
    EXPECT(waitForActiveNot("split_exec"), true);
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '42' })"));
    EXPECT(getFromSocket("/cursorpos"), CURSOR);
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_main\n");

    // moving the focused window, or its whole workspace, onto the hidden head moves focus off it
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_main' })"));
    const auto CURSOR_ON_MAIN = getFromSocket("/cursorpos"); // focusing warps onto the (visible) window
    OK(getFromSocket(std::format("/dispatch hl.dsp.window.move({{ monitor = '{}' }})", SIDE)));
    EXPECT(waitForActiveNot("split_main"), true);
    EXPECT(getFromSocket("/cursorpos"), CURSOR_ON_MAIN);
    OK(splitMaximize("disable", MAIN));
    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", MAIN)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '43' })"));
    SPAWN_KITTY("split_ws43");
    OK(splitMaximize("enable", MAIN));
    EXPECT_CONTAINS(getFromSocket("/activewindow"), "class: split_ws43");
    OK(getFromSocket(std::format("/dispatch hl.dsp.workspace.move({{ workspace = '43', monitor = '{}' }})", SIDE)));
    EXPECT(waitForActiveNot("split_ws43"), true);
    EXPECT_CONTAINS(monitorBlock(SIDE, false), "active workspace: 43");
    OK(splitMaximize("disable", MAIN));
}

TEST_CASE(monitorSplitMaximizeAutoClear) {
    removeSplitTestOutput();
    CScopeGuard cleanup([] { removeSplitTestOutput(); });
    ASSERT(createSplitTestOutput(), true);

    CSocket2Collector events("splitmaximize");
    ASSERT(events.good(), true);
    const auto ON  = std::format("{},{}", TEST_SPLIT_OUTPUT, SPLIT_MAIN);
    const auto OFF = std::format("{},", TEST_SPLIT_OUTPUT);

    // split rule removed
    OK(splitMaximize("enable", SPLIT_MAIN));
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', mode = '2560x1440@60', position = '20000x0', scale = '1', split = 'off' }})", TEST_SPLIT_OUTPUT)));
    EXPECT(waitForMonitor(SPLIT_MAIN, false, false), true);
    EXPECT(events.take(), (std::vector<std::string>{ON, OFF}));

    // output disabled (split rule back first, at another position so the rule change applies)
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', position = '30000x0', {} }})", TEST_SPLIT_OUTPUT, TEST_SPLIT_RULE)));
    ASSERT(waitForMonitor(SPLIT_MAIN, true, false), true);
    OK(splitMaximize("enable", SPLIT_MAIN));
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', disabled = true }})", TEST_SPLIT_OUTPUT)));
    EXPECT(waitForMonitor(SPLIT_MAIN, false, false), true);
    EXPECT(events.take(), (std::vector<std::string>{ON, OFF}));

    // output unplugged (recreate it first; it is still disabled from above)
    OK(getFromSocket(std::format("/output remove {}", TEST_SPLIT_OUTPUT)));
    ASSERT(waitForMonitor(TEST_SPLIT_OUTPUT, false), true);
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', position = '40000x0', {} }})", TEST_SPLIT_OUTPUT, TEST_SPLIT_RULE)));
    OK(getFromSocket(std::format("/output create headless {}", TEST_SPLIT_OUTPUT)));
    ASSERT(waitForMonitor(SPLIT_MAIN, true, false), true);
    OK(splitMaximize("enable", SPLIT_MAIN));
    OK(getFromSocket(std::format("/output remove {}", TEST_SPLIT_OUTPUT)));
    EXPECT(waitForMonitor(SPLIT_MAIN, false, false), true);
    EXPECT(events.take(), (std::vector<std::string>{ON, OFF}));

    // a single-head split has nothing to hide
    ASSERT(waitForMonitor(TEST_SPLIT_OUTPUT, false), true);
    OK(getFromSocket(std::format("/eval hl.monitor({{ output = '{}', mode = '1920x1080@60', position = 'auto-right', scale = '1', split = 'cols:1fr', disabled = false }})",
                                 TEST_SPLIT_OUTPUT)));
    OK(getFromSocket(std::format("/output create headless {}", TEST_SPLIT_OUTPUT)));
    ASSERT(waitForMonitor(SPLIT_MAIN, true, false), true);
    EXPECT_CONTAINS(splitMaximize("enable", SPLIT_MAIN), "only split head");
    EXPECT_CONTAINS(monitorBlock(SPLIT_MAIN, false), "splitMaximized: no");
    EXPECT(events.take(), (std::vector<std::string>{}));
}

TEST_CASE(monitorSplitMaximizeReentrant) {
    removeSplitTestOutput();
    CScopeGuard cleanup([] {
        getFromSocket("/eval _G.splitTestArmed = false");
        removeSplitTestOutput();
    });
    ASSERT(createSplitTestOutput(), true);

    CSocket2Collector events("splitmaximize");
    ASSERT(events.good(), true);
    const auto ON  = std::format("{},{}", TEST_SPLIT_OUTPUT, SPLIT_MAIN);
    const auto OFF = std::format("{},", TEST_SPLIT_OUTPUT);

    // a monitor.focused hook that asks to restore while the maximize rebuild is still running
    OK(getFromSocket(std::format("/eval _G.splitTestArmed = false; hl.on('monitor.focused', function(m) if _G.splitTestArmed then _G.splitTestArmed = false; "
                                 "hl.dispatch(hl.dsp.split_maximize({{ action = 'disable', monitor = '{}' }})) end end)",
                                 SPLIT_MAIN)));
    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SPLIT_SIDE)));
    OK(getFromSocket("/eval _G.splitTestArmed = true"));
    OK(splitMaximize("enable", SPLIT_MAIN));

    // both requests applied in order, one event each, and the state matches the last one
    EXPECT(events.take(), (std::vector<std::string>{ON, OFF}));
    EXPECT_CONTAINS(monitorBlock(SPLIT_MAIN, false), "splitMaximized: no");
    EXPECT_CONTAINS(monitorBlock(SPLIT_SIDE, false), "splitHidden: no");

    OK(splitMaximize("disable", SPLIT_MAIN));
    EXPECT(events.take(), (std::vector<std::string>{}));
    OK(splitMaximize("toggle", SPLIT_MAIN));
    EXPECT(events.take(), (std::vector<std::string>{ON}));
    OK(splitMaximize("toggle", SPLIT_MAIN));
    EXPECT(events.take(), (std::vector<std::string>{OFF}));
}

static std::vector<std::string> readLines(const std::string& path) {
    std::vector<std::string> lines;
    std::ifstream            file(path);
    for (std::string line; std::getline(file, line);) {
        lines.emplace_back(line);
    }
    return lines;
}

static std::optional<std::string> waitForLine(const std::string& path, const std::string& prefix, size_t from = 0) {
    for (int i = 0; i < 80; ++i) {
        const auto LINES = readLines(path);
        for (size_t l = from; l < LINES.size(); ++l) {
            if (LINES[l].starts_with(prefix))
                return LINES[l];
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return std::nullopt;
}

static bool linesSinceContain(const std::string& path, size_t from, const std::string& prefix) {
    const auto LINES = readLines(path);
    for (size_t l = from; l < LINES.size(); ++l) {
        if (LINES[l].starts_with(prefix))
            return true;
    }
    return false;
}

TEST_CASE(monitorSplitMaximizeSessionLock) {
    static const std::string LOG    = "/tmp/hyprtester-split-session-lock.log";
    static const std::string UNLOCK = "/tmp/hyprtester-split-session-unlock";
    std::filesystem::remove(LOG);
    std::filesystem::remove(UNLOCK);

    removeSplitTestOutput();
    CUniquePointer<CProcess> lock;
    CScopeGuard              cleanup([&lock] {
        std::ofstream{UNLOCK};
        if (lock)
            kill(lock->pid(), SIGKILL);
        removeSplitTestOutput();
    });
    ASSERT(createSplitTestOutput(), true);

    auto startLock = [&lock]() -> bool {
        std::filesystem::remove(UNLOCK);
        lock = makeUnique<CProcess>(std::format("{}/session-lock", binaryDir), std::vector<std::string>{LOG, UNLOCK});
        lock->addEnv("WAYLAND_DISPLAY", WLDISPLAY);
        return lock->runAsync();
    };
    auto unlockAndWait = [&lock]() -> bool {
        std::ofstream{UNLOCK};
        for (int i = 0; i < 60 && Tests::processAlive(lock->pid()); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return !Tests::processAlive(lock->pid());
    };
    auto lockedWithin = [](size_t from, int ms) -> bool {
        const auto LINE = waitForLine(LOG, "locked ", from);
        return LINE && std::stoi(LINE->substr(7)) < ms;
    };

    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SPLIT_SIDE)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '42' })"));
    SPAWN_KITTY("split_side");
    OK(getFromSocket(std::format("/dispatch hl.dsp.focus({{ monitor = '{}' }})", SPLIT_MAIN)));
    OK(getFromSocket("/dispatch hl.dsp.focus({ workspace = '41' })"));
    SPAWN_KITTY("split_main");
    OK(getFromSocket("/dispatch hl.dsp.focus({ window = 'class:split_side' })"));

    // locked while split, then maximize and restore while locked: the lock surface keeps keyboard focus
    ASSERT(startLock(), true);
    EXPECT(lockedWithin(0, 2000), true);
    ASSERT(waitForLine(LOG, "enter").has_value(), true);
    auto mark = readLines(LOG).size();
    OK(splitMaximize("enable", SPLIT_MAIN));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    OK(splitMaximize("disable", SPLIT_MAIN));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT(linesSinceContain(LOG, mark, "leave"), false);
    EXPECT(pluginOk("hl.plugin.test.check_keyboard_focus_none()"), false);

    // maximize while locked, unlock while maximized: focus lands on something visible
    OK(splitMaximize("enable", SPLIT_MAIN));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT(linesSinceContain(LOG, mark, "leave"), false);
    ASSERT(unlockAndWait(), true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT(pluginOk("hl.plugin.test.check_keyboard_focus_window('split_side')"), false);
    EXPECT_NOT_CONTAINS(getFromSocket("/activewindow"), "class: split_side\n");

    // locking while maximized is confirmed without the 5 s fallback, and restoring while locked
    // keeps the lock surface focused
    mark = readLines(LOG).size();
    ASSERT(startLock(), true);
    EXPECT(lockedWithin(mark, 2000), true);
    ASSERT(waitForLine(LOG, "enter", mark).has_value(), true);
    mark = readLines(LOG).size();
    OK(splitMaximize("disable", SPLIT_MAIN));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT(linesSinceContain(LOG, mark, "leave"), false);
    ASSERT(unlockAndWait(), true);
}
