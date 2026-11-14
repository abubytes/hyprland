#include "MonitorState.hpp"
#include "FallbackState.hpp"

#include "../event/EventBus.hpp"
#include "../output/Monitor.hpp"
#include "../render/Renderer.hpp"
#include "../config/shared/monitor/MonitorRuleManager.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../output/MonitorFrameScheduler.hpp"
#include "../Compositor.hpp"
#include "../managers/input/InputManager.hpp"
#include "../managers/ProtocolManager.hpp"
#include "../layout/LayoutManager.hpp"
#include "../layout/space/Space.hpp"
#include "../pointer/PointerManager.hpp"
#include "../pointer/PointerController.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../workspace/HLWorkspace.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../config/shared/monitor/MonitorRule.hpp"
#include "../managers/fullscreen/FullscreenController.hpp"
#include "../protocols/XDGOutput.hpp"
#include "WorkspaceState.hpp"
#include "../ipc/s2/S2.hpp"
#include "../managers/SeatManager.hpp"
#include "../managers/SessionLockManager.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../desktop/view/Popup.hpp"
#include "../desktop/view/WLSurface.hpp"

#include <cmath>
#include <ranges>
#include <format>
#include <unordered_map>
#include <unordered_set>

using namespace State;

UP<CMonitorStateTracker>& State::monitorState() {
    static UP<CMonitorStateTracker> p = makeUnique<CMonitorStateTracker>();
    return p;
}

CMonitorStateTracker::CMonitorStateTracker() {
    m_listeners.monitorAdded   = Event::bus()->m_events.monitor.added.listen([this](PHLMONITOR m) {
        if (!std::ranges::contains(m_monitors, m))
            m_monitors.emplace_back(m);
    });
    m_listeners.monitorRemoved = Event::bus()->m_events.monitor.removed.listen([this](PHLMONITOR m) { std::erase(m_monitors, m); });

    // Split-monitor: the logical (m_monitors) list is a virtual-expanded view of the
    // real outputs. Rebuild it whenever the layout changes.
    m_listeners.layoutChanged = Event::bus()->m_events.monitor.layoutChanged.listen([this]() { rebuildVirtualMonitors(); });

    // Split maximize: every path that can put the focused window or keyboard focus onto a hidden
    // head (window/workspace moves, focus changes, new windows and layers) ends up here, instead
    // of each caller having to know about hidden heads.
    m_listeners.windowMoved    = Event::bus()->m_events.window.moveToWorkspace.listen([this](PHLWINDOW, PHLWORKSPACE) { scheduleSplitHiddenFocusCheck(); });
    m_listeners.workspaceMoved = Event::bus()->m_events.workspace.moveToMonitor.listen([this](PHLWORKSPACE, PHLMONITOR) { scheduleSplitHiddenFocusCheck(); });
    m_listeners.keyboardFocus  = Event::bus()->m_events.input.keyboard.focus.listen([this](SP<CWLSurfaceResource>) { scheduleSplitHiddenFocusCheck(); });
    m_listeners.layerOpened    = Event::bus()->m_events.layer.opened.listen([this](PHLLS) { scheduleSplitHiddenFocusCheck(); });
    m_listeners.windowOpened   = Event::bus()->m_events.window.open.listen([this](PHLWINDOW) { scheduleSplitHiddenFocusCheck(); });
}

bool CMonitorStateTracker::anySplitHidden() const {
    return std::ranges::any_of(m_virtualMonitors, [](const auto& m) { return m && m->m_splitHidden; });
}

bool CMonitorStateTracker::splitHidden(PHLMONITOR monitor) const {
    return monitor && monitor->m_splitHidden;
}

bool CMonitorStateTracker::splitHidden(PHLWINDOW window) const {
    // pinned windows included: they follow the workspaces of their own monitor, which is hidden
    return window && splitHidden(window->m_monitor.lock());
}

bool CMonitorStateTracker::splitHidden(PHLLS layer) const {
    return layer && splitHidden(layer->m_monitor.lock());
}

bool CMonitorStateTracker::splitHidden(SP<CWLSurfaceResource> surface) const {
    if (!surface || !anySplitHidden())
        return false;

    const auto HLSURFACE = Desktop::View::CWLSurface::fromResource(surface);
    const auto VIEW      = HLSURFACE ? HLSURFACE->view() : nullptr;
    if (!VIEW)
        return false;

    if (const auto WINDOW = Desktop::View::CWindow::fromView(VIEW); WINDOW)
        return splitHidden(WINDOW);

    if (const auto LAYER = Desktop::View::CLayerSurface::fromView(VIEW); LAYER)
        return splitHidden(LAYER);

    if (const auto POPUP = Desktop::View::CPopup::fromView(VIEW); POPUP)
        return splitHidden(POPUP->windowOwner()) || splitHidden(POPUP->layerOwner());

    return false;
}

PHLMONITOR CMonitorStateTracker::firstShownMonitorExcept(const Monitor::CMonitor* except) const {
    PHLMONITOR any;
    for (auto const& m : m_monitors) {
        if (!m || m.get() == except)
            continue;

        if (!m->m_splitHidden)
            return m;

        if (!any)
            any = m;
    }

    return any;
}

void CMonitorStateTracker::scheduleSplitHiddenFocusCheck() {
    if (m_focusCheckPending || !anySplitHidden() || !g_pEventLoopManager)
        return;

    m_focusCheckPending = true;
    g_pEventLoopManager->doLater([this] {
        m_focusCheckPending = false;
        enforceSplitHiddenFocus();
    });
}

void CMonitorStateTracker::onSessionUnlocked() {
    if (!g_pEventLoopManager)
        return;

    // the unlock event fires while the lock still exists; act once it is gone
    g_pEventLoopManager->doLater([this] {
        if (g_pSessionLockManager->isSessionLocked())
            return;

        if (m_resumeAfterUnlock) {
            m_resumeAfterUnlock = false;
            resumeExclusiveLayerFocus();
        }

        enforceSplitHiddenFocus();
    });
}

void CMonitorStateTracker::enforceSplitHiddenFocus() {
    // a session lock owns keyboard focus: never take it from the lock surface (onSessionUnlocked
    // runs this again once the lock is gone)
    if (g_pCompositor->m_isShuttingDown || m_rebuilding || !anySplitHidden() || g_pSessionLockManager->isSessionLocked())
        return;

    const auto WINDOW         = Desktop::focusState()->window();
    const auto SURFACE        = g_pSeatManager->m_state.keyboardFocus.lock();
    const bool WINDOW_HIDDEN  = splitHidden(WINDOW);
    const bool SURFACE_HIDDEN = splitHidden(SURFACE);

    if (!WINDOW_HIDDEN && !SURFACE_HIDDEN)
        return;

    PHLMONITOR shown = WINDOW_HIDDEN ? WINDOW->m_monitor->splitVisibleMonitor() : Desktop::focusState()->monitor();
    if (shown && shown->m_splitHidden)
        shown = shown->splitVisibleMonitor();

    LOG(Log::DEBUG, "[CMonitorStateTracker] split maximize: moving keyboard focus off a hidden split head to {}", shown ? shown->m_name : "<none>");

    // drop first, so the hidden client gets wl_keyboard.leave even if nothing visible wants focus
    Desktop::focusState()->rawSurfaceFocus(nullptr);
    if (WINDOW_HIDDEN)
        Desktop::focusState()->rawWindowFocus(nullptr, Desktop::FOCUS_REASON_OTHER);

    if (shown)
        Desktop::focusState()->rawMonitorFocus(shown);

    const auto NEXT = shown && shown->m_activeWorkspace ? shown->m_activeWorkspace->getLastFocusedWindow() : nullptr;
    if (NEXT && validMapped(NEXT) && !splitHidden(NEXT))
        Desktop::focusState()->fullWindowFocus(NEXT, Desktop::FOCUS_REASON_OTHER);
    else
        g_pInputManager->refocus();
}

void CMonitorStateTracker::resumeExclusiveLayerFocus() {
    if (g_pSessionLockManager->isSessionLocked()) {
        m_resumeAfterUnlock = true;
        return;
    }

    for (auto const& ref : g_pInputManager->m_exclusiveKeyboardLSes | std::views::reverse) {
        const auto LAYER = ref.lock();
        if (!LAYER || !LAYER->mapped() || splitHidden(LAYER) || !LAYER->wlSurface() || !LAYER->wlSurface()->resource())
            continue;

        if (g_pSeatManager->m_state.keyboardFocus != LAYER->wlSurface()->resource())
            Desktop::focusState()->rawSurfaceFocus(LAYER->wlSurface()->resource());
        return;
    }
}

void CMonitorStateTracker::syncActiveMonitors() {
    // Split-monitor: m_monitors holds split heads built by rebuildVirtualMonitors(), so this must not
    // clear the list. Drop real outputs that became inactive and append newly active ones that have no
    // logical representation yet. The next layoutChanged rebuild settles the rest.
    if (m_rebuilding)
        return;

    std::erase_if(m_monitors, [](const auto& m) { return !m->isVirtual() && (!m->m_enabled || m->isMirror()); });

    for (const auto& rm : m_realMonitors) {
        if (!rm->m_enabled || rm->isMirror())
            continue;

        const bool HAS = std::ranges::any_of(m_monitors, [&rm](const auto& m) { return m == rm || (m->isVirtual() && m->m_parentMonitor.lock() == rm); });
        if (HAS)
            continue;

        m_monitors.emplace_back(rm);
    }
}

const std::vector<PHLMONITOR>& CMonitorStateTracker::allMonitors() const {
    return m_realMonitors;
}

const std::vector<PHLMONITOR>& CMonitorStateTracker::monitors() const {
    return m_monitors;
}

MONITORID CMonitorStateTracker::getNextAvailableMonitorID(const std::string& name) {
    // reuse ID if it's already in the map, and the monitor with that ID is not being used by another monitor
    if (m_monitorIDMap.contains(name) && !std::ranges::any_of(m_realMonitors, [&](auto m) { return m->m_id == m_monitorIDMap[name]; }))
        return m_monitorIDMap[name];

    // otherwise, find minimum available ID that is not in the map
    std::unordered_set<MONITORID> usedIDs;
    for (auto const& monitor : m_realMonitors) {
        usedIDs.insert(monitor->m_id);
    }

    MONITORID nextID = 0;
    while (usedIDs.contains(nextID)) {
        nextID++;
    }
    m_monitorIDMap[name] = nextID;
    return nextID;
}

static void checkDefaultCursorWarp(PHLMONITOR monitor) {
    static auto PCURSORMONITOR    = CConfigValue<std::string>("cursor:default_monitor");
    static bool cursorDefaultDone = false;
    static bool firstLaunch       = true;

    const auto  POS = monitor->middle();

    // by default, cursor should be set to first monitor detected
    // this is needed as a default if the monitor given in config above doesn't exist
    if (firstLaunch) {
        firstLaunch = false;
        Pointer::pointerController()->warpTo(POS, true);
        g_pInputManager->refocus();
        return;
    }

    if (!cursorDefaultDone && *PCURSORMONITOR != STRVAL_EMPTY) {
        const auto MONITOR = State::monitorState()->query().configString(*PCURSORMONITOR).run();
        if (MONITOR && MONITOR->m_id == monitor->m_id) {
            cursorDefaultDone = true;
            Pointer::pointerController()->warpTo(POS, true);
            g_pInputManager->refocus();
            return;
        }
    }

    // modechange happened check if cursor is on that monitor and warp it to middle to not place it out of bounds if resolution changed.
    if (State::monitorState()->query().vec(Pointer::mgr()->untransformedPosition()).run() == monitor) {
        Pointer::pointerController()->warpTo(POS, true);
        g_pInputManager->refocus();
    }
}

void CMonitorStateTracker::add(PHLMONITOR mon) {

    mon->m_id   = getNextAvailableMonitorID(mon->m_name);
    mon->m_self = mon;

    m_realMonitors.emplace_back(mon);

    LOG(Log::DEBUG, "[CMonitorStateTracker] New monitor: {}", mon->m_name);

    Event::bus()->m_events.monitor.newMon.emit(mon);

    mon->onConnect(false);

    if (!mon->m_enabled)
        return;

    // ready to process if we have a real monitor

    if ((!g_pHyprRenderer->m_mostHzMonitor || mon->m_refreshRate > g_pHyprRenderer->m_mostHzMonitor->m_refreshRate) && mon->m_enabled)
        g_pHyprRenderer->m_mostHzMonitor = mon;

    Config::monitorRuleMgr()->scheduleReload();

    mon->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEW_MONITOR);

    checkDefaultCursorWarp(mon);

    mon->updateSurfaceScaleTransformDetails();

    g_pHyprRenderer->damageMonitor(mon);
    mon->m_frameScheduler->onFrame();

    if (PROTO::colorManagement && g_pCompositor->shouldChangePreferredImageDescription()) {
        LOG(Log::ERR, "FIXME: color management protocol is enabled, need a preferred image description id");
        PROTO::colorManagement->onImagePreferredChanged(0);
    }
}

void CMonitorStateTracker::add(SP<Aquamarine::IOutput> output) {
    add(makeShared<Monitor::CMonitor>(output));
}

void CMonitorStateTracker::remove(PHLMONITOR mon) {
    std::erase(m_realMonitors, mon);
    std::erase(m_monitors, mon);

    Event::bus()->m_events.monitor.destroyMon.emit(mon);
}

void CMonitorStateTracker::finish() {
    m_realMonitors.clear();
    m_monitors.clear();
    m_virtualMonitors.clear();
}

std::vector<PHLMONITOR> CMonitorStateTracker::getLogicalMonitorsFor(PHLMONITOR pMonitor) {
    std::vector<PHLMONITOR> result;
    if (!pMonitor)
        return result;

    const auto PHYSICAL = pMonitor->physicalMonitor();
    if (!PHYSICAL)
        return result;

    for (auto const& m : m_monitors) {
        if (!m || !m->m_enabled)
            continue;

        // split maximize: a hidden head is not part of what the physical output shows
        if (m->m_splitHidden)
            continue;

        if (m->physicalMonitor() == PHYSICAL)
            result.emplace_back(m);
    }

    return result;
}

PHLMONITOR CMonitorStateTracker::getPrimaryLogicalMonitor(PHLMONITOR pMonitor) {
    const auto LOGICAL = getLogicalMonitorsFor(pMonitor);
    if (!LOGICAL.empty())
        return LOGICAL.front();

    return pMonitor;
}

static ::Workspace::WorkspaceIDContainer nextFreeWorkspaceID() {
    ::Workspace::WorkspaceIDContainer id = 1;
    while (State::workspaceState()->query().numbered(::Workspace::SWorkspaceNumberedID{id}).run())
        ++id;

    return id;
}

void CMonitorStateTracker::rebuildVirtualMonitors() {
    if (g_pCompositor->m_isShuttingDown)
        return;

    // A split maximize requested while a rebuild runs (Lua hook fired by a focus change inside it)
    // only changed m_maximizedSplit; run another pass afterwards so it is applied, and announced, once.
    if (m_rebuilding) {
        m_rebuildPending = true;
        return;
    }

    bool unhid        = false;
    bool transitioned = false;
    bool reran        = false;
    int  passes       = 0;
    do {
        m_rebuildPending = false;
        m_rebuilding     = true;
        rebuildVirtualMonitorsOnce(unhid, transitioned);
        m_rebuilding = false;
        reran        = reran || passes > 0;
    } while (m_rebuildPending && ++passes < 8 && !g_pCompositor->m_isShuttingDown);

    // listeners that ran during the pass that got superseded saw stale geometry
    if (reran)
        Event::bus()->m_events.monitor.layoutChanged.emit();

    if (unhid)
        resumeExclusiveLayerFocus();

    enforceSplitHiddenFocus();

    // pointer focus follows what is now under the (unmoved) cursor: never a surface that just got
    // hidden, and the right one immediately after a restore, without waiting for mouse motion
    if (transitioned)
        g_pInputManager->refocusPointer();
}

void CMonitorStateTracker::rebuildVirtualMonitorsOnce(bool& unhid, bool& transitioned) {
    std::unordered_map<std::string, PHLWORKSPACE> previousActiveWorkspaces;
    std::unordered_map<std::string, PHLMONITOR>   previousVirtualMonitors;
    std::string                                   previousFocusedMonitor;
    std::vector<PHLMONITOR>                       geometryChanged;
    // split maximize transitions actually applied by this pass: physical output -> maximized head ("" = split shown)
    std::vector<std::pair<std::string, std::string>> transitions;
    std::vector<std::string>                         previouslyMaximized;

    if (const auto FOCUSED = Desktop::focusState()->monitor())
        previousFocusedMonitor = FOCUSED->m_name;

    for (auto const& m : m_monitors) {
        if (m && m->m_activeWorkspace)
            previousActiveWorkspaces[m->m_name] = m->m_activeWorkspace;

        if (m && m->isVirtual())
            previousVirtualMonitors[m->m_name] = m;

        // by name: on unplug the parent monitor object may already be gone. Heads are named "<parent>~<suffix>".
        if (m && m->m_splitMaximized && m->m_name.contains('~'))
            previouslyMaximized.emplace_back(m->m_name.substr(0, m->m_name.rfind('~')));
    }

    auto applyMaximize = [&transitions](PHLMONITOR physical) {
        if (physical->m_appliedMaximizedSplit == physical->m_maximizedSplit)
            return;

        physical->m_appliedMaximizedSplit = physical->m_maximizedSplit;
        transitions.emplace_back(physical->m_name, physical->m_maximizedSplit);
    };

    for (auto const& m : m_realMonitors) {
        if (m)
            m->m_virtualMonitors.clear();
    }

    m_virtualMonitors.clear();
    m_monitors.clear();

    auto attachWorkspace = [&](PHLMONITOR monitor, PHLWORKSPACE workspace) {
        if (!monitor || !workspace)
            return;

        const auto OLD_MONITOR = workspace->m_monitor.lock();
        workspace->m_monitor   = monitor;
        workspace->setVisible(true);
        workspace->space()->recheckWorkArea();
        workspace->m_events.monitorChanged.emit();

        monitor->m_activeWorkspace = workspace;

        for (auto const& w : Desktop::windowState()->windows()) {
            if (w->m_workspace != workspace || (w->m_state & Desktop::View::WINDOW_STATE_PINNED))
                continue;

            w->m_monitor = monitor;

            if (OLD_MONITOR && OLD_MONITOR != monitor && w->isFloating())
                w->layoutTarget()->setPositionGlobal(w->layoutTarget()->position().translate(-OLD_MONITOR->m_position + monitor->m_position));

            if (Fullscreen::controller()->isFullscreen(w))
                w->setBox(CBox{monitor->m_position, monitor->m_size});

            w->updateToplevel();
        }
    };

    auto createWorkspaceFor = [&](PHLMONITOR monitor) -> PHLWORKSPACE {
        const auto ID = nextFreeWorkspaceID();
        return State::workspaceState()->createNumbered(::Workspace::SWorkspaceNumberedID{ID}, monitor);
    };

    struct SResolvedSplit {
        std::string suffix;
        Vector2D    offset;
        Vector2D    size;
    };

    auto resolveTracks = [](const std::vector<Config::CMonitorRule::SSplitTrack>& tracks_, double total) -> std::vector<double> {
        const std::vector<Config::CMonitorRule::SSplitTrack> defaultTracks = {Config::CMonitorRule::SSplitTrack{}};
        const auto&                                          tracks        = tracks_.empty() ? defaultTracks : tracks_;

        double                                               fixed  = 0;
        double                                               weight = 0;
        for (const auto& track : tracks) {
            if (track.type == Config::CMonitorRule::SSplitTrack::TRACK_PIXELS)
                fixed += track.value;
            else if (track.type == Config::CMonitorRule::SSplitTrack::TRACK_PERCENT)
                fixed += total * track.value;
            else
                weight += track.value;
        }

        const double        FIXED_SCALE = fixed > total && fixed > 0 ? total / fixed : 1.0;
        const double        REMAINING   = std::max(0.0, total - fixed * FIXED_SCALE);

        std::vector<double> edges;
        edges.reserve(tracks.size() + 1);
        edges.emplace_back(0);

        double cursor = 0;
        for (size_t i = 0; i < tracks.size(); ++i) {
            const auto& track = tracks[i];
            double      size  = 0;

            if (track.type == Config::CMonitorRule::SSplitTrack::TRACK_PIXELS)
                size = track.value * FIXED_SCALE;
            else if (track.type == Config::CMonitorRule::SSplitTrack::TRACK_PERCENT)
                size = total * track.value * FIXED_SCALE;
            else if (weight > 0)
                size = REMAINING * track.value / weight;

            cursor += size;
            edges.emplace_back(i + 1 == tracks.size() ? total : std::clamp(cursor, 0.0, total));
        }

        edges.back() = total;
        return edges;
    };

    auto resolveSplitsFor = [&](PHLMONITOR realMonitor) -> std::vector<SResolvedSplit> {
        std::vector<SResolvedSplit> result;

        if (!realMonitor->m_activeMonitorRule.m_splitAreas.empty()) {
            for (const auto& area : realMonitor->m_activeMonitorRule.m_splitAreas) {
                const double X1 = std::clamp(area.offset.x, 0.0, realMonitor->m_size.x);
                const double Y1 = std::clamp(area.offset.y, 0.0, realMonitor->m_size.y);
                const double X2 = std::clamp(area.offset.x + area.size.x, 0.0, realMonitor->m_size.x);
                const double Y2 = std::clamp(area.offset.y + area.size.y, 0.0, realMonitor->m_size.y);

                if (X2 <= X1 || Y2 <= Y1)
                    continue;

                result.emplace_back(SResolvedSplit{.suffix = area.name, .offset = Vector2D{X1, Y1}.round(), .size = Vector2D{X2 - X1, Y2 - Y1}.round()});
            }

            return result;
        }

        if (!realMonitor->m_activeMonitorRule.m_splitColumns.empty() || !realMonitor->m_activeMonitorRule.m_splitRows.empty()) {
            const auto XEDGES = resolveTracks(realMonitor->m_activeMonitorRule.m_splitColumns, realMonitor->m_size.x);
            const auto YEDGES = resolveTracks(realMonitor->m_activeMonitorRule.m_splitRows, realMonitor->m_size.y);

            for (size_t row = 0; row + 1 < YEDGES.size(); ++row) {
                for (size_t column = 0; column + 1 < XEDGES.size(); ++column) {
                    const auto X1 = std::round(XEDGES[column]);
                    const auto X2 = std::round(XEDGES[column + 1]);
                    const auto Y1 = std::round(YEDGES[row]);
                    const auto Y2 = std::round(YEDGES[row + 1]);

                    if (X2 <= X1 || Y2 <= Y1)
                        continue;

                    result.emplace_back(SResolvedSplit{.offset = Vector2D{X1, Y1}, .size = Vector2D{X2 - X1, Y2 - Y1}});
                }
            }

            return result;
        }

        const auto SPLIT_COLUMNS = std::max(1, sc<int>(realMonitor->m_activeMonitorRule.m_split.x));
        const auto SPLIT_ROWS    = std::max(1, sc<int>(realMonitor->m_activeMonitorRule.m_split.y));

        for (int row = 0; row < SPLIT_ROWS; ++row) {
            for (int column = 0; column < SPLIT_COLUMNS; ++column) {
                const auto X1 = std::round(realMonitor->m_size.x * column / SPLIT_COLUMNS);
                const auto X2 = std::round(realMonitor->m_size.x * (column + 1) / SPLIT_COLUMNS);
                const auto Y1 = std::round(realMonitor->m_size.y * row / SPLIT_ROWS);
                const auto Y2 = std::round(realMonitor->m_size.y * (row + 1) / SPLIT_ROWS);

                if (X2 <= X1 || Y2 <= Y1)
                    continue;

                result.emplace_back(SResolvedSplit{.offset = Vector2D{X1, Y1}, .size = Vector2D{X2 - X1, Y2 - Y1}.round()});
            }
        }

        return result;
    };

    for (auto const& realMonitor : m_realMonitors) {
        if (!realMonitor || !realMonitor->m_output || !realMonitor->m_enabled || realMonitor->isMirror() || realMonitor->m_isUnsafeFallback) {
            // split maximize does not outlive the output being disabled or mirrored
            if (realMonitor) {
                realMonitor->m_maximizedSplit.clear();
                applyMaximize(realMonitor);
            }
            continue;
        }

        const auto HAS_CUSTOM_SPLIT = !realMonitor->m_activeMonitorRule.m_splitColumns.empty() || !realMonitor->m_activeMonitorRule.m_splitRows.empty() ||
            !realMonitor->m_activeMonitorRule.m_splitAreas.empty();
        const auto SPLIT_AREAS = resolveSplitsFor(realMonitor);

        if (SPLIT_AREAS.empty() || (!HAS_CUSTOM_SPLIT && SPLIT_AREAS.size() <= 1)) {
            // split maximize: the split rule is gone, so there is nothing left to maximize
            realMonitor->m_maximizedSplit.clear();
            applyMaximize(realMonitor);

            m_monitors.emplace_back(realMonitor);
            if (!realMonitor->m_activeWorkspace)
                realMonitor->m_activeWorkspace = createWorkspaceFor(realMonitor);
            attachWorkspace(realMonitor, realMonitor->m_activeWorkspace);
            continue;
        }

        const auto BASE_ID = std::max<MONITORID>(0, realMonitor->m_id) * 64 + 10000;

        auto       headName = [&realMonitor](const SResolvedSplit& area, size_t index) {
            return area.suffix.empty() ? std::format("{}~{}", realMonitor->m_name, index + 1) : std::format("{}~{}", realMonitor->m_name, area.suffix);
        };

        // split maximize survives rebuilds (reload, hotplug, DPMS) by head name; it clears itself
        // when the maximized head no longer exists under the current split rule, or when the rule
        // leaves a single head (nothing to hide).
        if (!realMonitor->m_maximizedSplit.empty()) {
            bool found = false;
            for (size_t i = 0; SPLIT_AREAS.size() > 1 && i < SPLIT_AREAS.size() && !found; ++i) {
                found = headName(SPLIT_AREAS[i], i) == realMonitor->m_maximizedSplit;
            }

            if (!found)
                realMonitor->m_maximizedSplit.clear();
        }

        applyMaximize(realMonitor);

        const auto MAXIMIZED = realMonitor->m_maximizedSplit;

        for (size_t i = 0; i < SPLIT_AREAS.size(); ++i) {
            const auto& AREA  = SPLIT_AREAS[i];
            const int   INDEX = sc<int>(i);
            const auto  NAME  = headName(AREA, i);

            PHLMONITOR  monitor;
            bool        reused = false;
            if (const auto IT = previousVirtualMonitors.find(NAME); IT != previousVirtualMonitors.end() && IT->second && IT->second->physicalMonitor() == realMonitor) {
                monitor = IT->second;
                reused  = true;

                for (auto& layer : monitor->m_layerSurfaceLayers)
                    std::erase_if(layer, [](const auto& ls) { return ls.expired(); });
            } else {
                monitor         = makeShared<Monitor::CMonitor>(realMonitor->m_output);
                monitor->m_self = monitor;
            }

            monitor->m_isVirtual         = true;
            monitor->m_parentMonitor     = realMonitor;
            monitor->m_virtualIndex      = INDEX;
            monitor->m_enabled           = true;
            monitor->m_dpmsStatus        = realMonitor->m_dpmsStatus;
            monitor->m_name              = NAME;
            monitor->m_description       = realMonitor->m_description;
            monitor->m_shortDescription  = realMonitor->m_shortDescription;
            monitor->m_id                = BASE_ID + INDEX;
            monitor->m_scale             = realMonitor->m_scale;
            monitor->m_setScale          = realMonitor->m_setScale;
            monitor->m_transform         = realMonitor->m_transform;
            monitor->m_refreshRate       = realMonitor->m_refreshRate;
            monitor->m_activeMonitorRule = realMonitor->m_activeMonitorRule;
            monitor->m_reservedArea      = realMonitor->m_reservedArea;
            monitor->m_cmType            = realMonitor->m_cmType;
            monitor->m_sdrEotf           = realMonitor->m_sdrEotf;
            monitor->m_sdrSaturation     = realMonitor->m_sdrSaturation;
            monitor->m_sdrBrightness     = realMonitor->m_sdrBrightness;
            monitor->m_imageDescription  = realMonitor->m_imageDescription;

            const auto OLD_POSITION = monitor->m_position;
            const auto OLD_SIZE     = monitor->m_size;
            const bool WAS_HIDDEN   = monitor->m_splitHidden;

            // split maximize: the maximized head takes the parent's full box; its siblings keep their
            // own split geometry (and wl_output) but are hidden from rendering, input and focus.
            monitor->m_splitMaximized = !MAXIMIZED.empty() && NAME == MAXIMIZED;
            monitor->m_splitHidden    = !MAXIMIZED.empty() && NAME != MAXIMIZED;

            monitor->m_position        = monitor->m_splitMaximized ? realMonitor->m_position : realMonitor->m_position + AREA.offset;
            monitor->m_size            = monitor->m_splitMaximized ? realMonitor->m_size : AREA.size;
            monitor->m_pixelSize       = (monitor->m_size * monitor->m_scale).round();
            monitor->m_transformedSize = monitor->m_pixelSize;
            monitor->m_damage.setSize(monitor->m_transformedSize);

            // XWayland lays outputs out in its own space (see MonitorPositionController); a head sits
            // at its parent's XWayland origin plus its offset, so X11 clients see the real head box.
            static auto PXWLFORCESCALEZERO = CConfigValue<Config::INTEGER>("xwayland:force_zero_scaling");
            const auto  XWL_OFFSET         = (monitor->m_position - realMonitor->m_position) * (*PXWLFORCESCALEZERO ? monitor->m_scale : 1.0);
            monitor->setXWaylandPosition((realMonitor->m_xwaylandPosition + XWL_OFFSET).round());
            monitor->setXWaylandScale(realMonitor->m_xwaylandScale);

            if (WAS_HIDDEN && !monitor->m_splitHidden)
                unhid = true;

            if (reused && (OLD_POSITION != monitor->m_position || OLD_SIZE != monitor->m_size))
                geometryChanged.emplace_back(monitor);

            realMonitor->m_virtualMonitors.emplace_back(monitor);
            m_virtualMonitors.emplace_back(monitor);
            m_monitors.emplace_back(monitor);
        }
    }

    for (auto const& realMonitor : m_realMonitors) {
        if (!realMonitor || realMonitor->m_virtualMonitors.empty())
            continue;

        for (auto const& logicalRef : realMonitor->m_virtualMonitors) {
            const auto LOGICAL = logicalRef.lock();
            if (!LOGICAL)
                continue;

            PHLWORKSPACE workspace = nullptr;

            if (previousActiveWorkspaces.contains(LOGICAL->m_name))
                workspace = previousActiveWorkspaces[LOGICAL->m_name];
            else if (LOGICAL->m_virtualIndex == 0 && previousActiveWorkspaces.contains(realMonitor->m_name))
                workspace = previousActiveWorkspaces[realMonitor->m_name];
            else if (LOGICAL->m_virtualIndex == 0 && realMonitor->m_activeWorkspace)
                workspace = realMonitor->m_activeWorkspace;

            if (!workspace)
                workspace = createWorkspaceFor(LOGICAL);

            attachWorkspace(LOGICAL, workspace);
        }

        realMonitor->m_activeWorkspace = realMonitor->m_virtualMonitors.front().lock()->m_activeWorkspace;
    }

    PHLMONITOR firstShown;
    for (auto const& m : m_monitors) {
        if (m && !m->m_splitHidden) {
            firstShown = m;
            break;
        }
    }

    const auto FALLBACK_MONITOR = firstShown;
    for (auto const& workspace : State::workspaceState()->workspacesCopy()) {
        if (!workspace || workspace->type() == ::Workspace::eWorkspaceType::SPECIAL || !FALLBACK_MONITOR)
            continue;

        const auto MONITOR = workspace->m_monitor.lock();
        if (MONITOR && std::ranges::find(m_monitors, MONITOR) != m_monitors.end())
            continue;

        workspace->m_monitor = FALLBACK_MONITOR;
        workspace->setVisible(false);
        workspace->space()->recheckWorkArea();
        workspace->m_events.monitorChanged.emit();

        for (auto const& w : Desktop::windowState()->windows()) {
            if (w->m_workspace == workspace && !(w->m_state & Desktop::View::WINDOW_STATE_PINNED))
                w->m_monitor = FALLBACK_MONITOR;
        }
    }

    if (!previousFocusedMonitor.empty()) {
        if (const auto FOCUSED = State::monitorState()->query().name(previousFocusedMonitor).run())
            Desktop::focusState()->rawMonitorFocus(FOCUSED);
    }

    if ((!Desktop::focusState()->monitor() || std::ranges::find(m_monitors, Desktop::focusState()->monitor()) == m_monitors.end()) && firstShown)
        Desktop::focusState()->rawMonitorFocus(firstShown);

    // split maximize: a head that just became hidden must not keep focus
    if (const auto FOCUSED = Desktop::focusState()->monitor(); FOCUSED && FOCUSED->m_splitHidden)
        Desktop::focusState()->rawMonitorFocus(FOCUSED->splitVisibleMonitor());

    for (auto const& m : m_monitors) {
        g_pHyprRenderer->arrangeLayersForMonitor(m->m_id);
        g_layoutManager->recalculateMonitor(m);
    }

    // wl_output/xdg-output are resynced from logical m_monitors here.
    if (g_pProtocolManager)
        g_pProtocolManager->syncOutputsWithMonitorLayout();

    if (PROTO::xdgOutput)
        PROTO::xdgOutput->updateAllOutputs();

    // reused heads whose box changed (split maximize/restore, split rule edits) re-announce their
    // mode/geometry to wl_output clients, session lock surfaces and screenshare sessions
    for (auto const& m : geometryChanged) {
        m->m_events.modeChanged.emit();
    }

    // the physical output itself went away (unplug): its maximize state went with it
    for (auto const& name : previouslyMaximized) {
        const bool GONE = std::ranges::none_of(m_realMonitors, [&name](const auto& m) { return m && m->m_name == name; });
        if (GONE && !std::ranges::contains(transitions, name, &std::pair<std::string, std::string>::first))
            transitions.emplace_back(name, "");
    }

    transitioned = transitioned || !transitions.empty();

    // exactly one event per applied transition, in the order they were applied
    for (auto const& [physical, head] : transitions) {
        LOG(Log::DEBUG, "[CMonitorStateTracker] split maximize on {}: {}", physical, head.empty() ? std::string{"split shown"} : head);
        IPC::Socket2::sock()->postEvent({.event = "splitmaximize", .data = std::format("{},{}", physical, head)});
    }
}

std::expected<bool, std::string> CMonitorStateTracker::setSplitMaximized(PHLMONITOR logical, std::optional<bool> maximize) {
    if (!logical)
        return std::unexpected("no monitor");

    if (!logical->isVirtual())
        return std::unexpected(std::format("monitor {} is not split, nothing to maximize", logical->m_name));

    const auto PHYSICAL = logical->physicalMonitor();
    if (!PHYSICAL)
        return std::unexpected(std::format("monitor {} has no physical output", logical->m_name));

    if (PHYSICAL->m_virtualMonitors.size() < 2)
        return std::unexpected(std::format("monitor {} is the only split head of {}, nothing to maximize", logical->m_name, PHYSICAL->m_name));

    // toggle restores whenever any head of this output is maximized, so one bind always gets the split back
    const bool WANT   = maximize.value_or(PHYSICAL->m_maximizedSplit.empty());
    const auto TARGET = WANT ? logical->m_name : std::string{};

    if (PHYSICAL->m_maximizedSplit == TARGET)
        return WANT;

    PHYSICAL->m_maximizedSplit = TARGET;

    // rebuildVirtualMonitors() applies the geometry, announces the transition over IPC and moves
    // keyboard focus off anything that got hidden; layoutChanged also refreshes every other
    // split-aware listener (spaces, pointer bounds, xdg-output, input capture, Lua hooks).
    Event::bus()->m_events.monitor.layoutChanged.emit();

    g_pHyprRenderer->damageMonitor(PHYSICAL);
    PHYSICAL->m_forceFullFrames = std::max(PHYSICAL->m_forceFullFrames, 2);

    return WANT;
}
