#pragma once

#include <expected>
#include <optional>
#include <string>
#include <vector>
#include <unordered_map>
#include <aquamarine/output/Output.hpp>

#include "MonitorStateTracker.hpp"

#include "../desktop/DesktopTypes.hpp"
#include "../helpers/signal/Signal.hpp"
#include "../SharedDefs.hpp"

class CWLSurfaceResource;

namespace State {
    class CMonitorStateTracker : public IMonitorStateTracker {
      public:
        CMonitorStateTracker();
        virtual ~CMonitorStateTracker() override = default;

        virtual const std::vector<PHLMONITOR>& allMonitors() const override;
        virtual const std::vector<PHLMONITOR>& monitors() const override;

        // Split-monitor: logical monitors backed by a physical output.
        std::vector<PHLMONITOR>                getLogicalMonitorsFor(PHLMONITOR pMonitor);
        PHLMONITOR                             getPrimaryLogicalMonitor(PHLMONITOR pMonitor);

        // Split maximize: let a split head take its whole physical output (std::nullopt = toggle), or
        // restore the split. Per physical output, runtime only. Returns the new maximized state of the
        // physical output, or an error if `logical` is not a split head.
        std::expected<bool, std::string>       setSplitMaximized(PHLMONITOR logical, std::optional<bool> maximize);

        // Split maximize: the one place that answers "is this hidden behind a maximized sibling head".
        // Focus assignment, rendering, hit-testing and "wait for every monitor" consult these.
        bool anySplitHidden() const;
        bool splitHidden(PHLMONITOR monitor) const;
        bool splitHidden(PHLWINDOW window) const;
        bool splitHidden(PHLLS layer) const;
        bool splitHidden(SP<CWLSurfaceResource> surface) const;
        // first logical monitor other than `except` that is on screen, or any other one if none is
        PHLMONITOR                             firstShownMonitorExcept(const Monitor::CMonitor* except) const;

        // Split maximize leaves keyboard focus alone while a session lock is active; once unlocked,
        // focus is moved off anything hidden (and an exclusive layer shown meanwhile gets it back).
        void                                   onSessionUnlocked();

        void                                   add(PHLMONITOR mon);
        void                                   add(SP<Aquamarine::IOutput> output);
        void                                   remove(PHLMONITOR mon);

        void                                   finish();

        // adds enabled, non-mirror real monitors that aren't in monitors() yet
        void syncActiveMonitors();

      private:
        MONITORID                                  getNextAvailableMonitorID(const std::string& name);

        // Split-monitor: rebuilds the logical (virtual) monitor list from the real outputs.
        // Invoked from the monitor.layoutChanged listener. A request that arrives while a rebuild is
        // running (e.g. from a Lua hook fired by a focus change inside it) is applied by another pass
        // right after, never dropped.
        void                                       rebuildVirtualMonitors();
        void                                       rebuildVirtualMonitorsOnce(bool& unhid, bool& transitioned);

        // Split maximize: keyboard focus never stays on a hidden head (window, pinned window or layer).
        void enforceSplitHiddenFocus();
        void scheduleSplitHiddenFocusCheck();
        // after a head is shown again, a keyboard-exclusive layer on it gets its focus back
        void                                       resumeExclusiveLayerFocus();

        std::vector<PHLMONITOR>                    m_realMonitors;
        std::vector<PHLMONITOR>                    m_monitors;
        std::vector<PHLMONITOR>                    m_virtualMonitors;
        bool                                       m_rebuilding        = false;
        bool                                       m_rebuildPending    = false;
        bool                                       m_focusCheckPending = false;
        bool                                       m_resumeAfterUnlock = false;

        std::unordered_map<std::string, MONITORID> m_monitorIDMap;

        struct {
            CHyprSignalListener monitorAdded;
            CHyprSignalListener monitorRemoved;
            CHyprSignalListener layoutChanged;

            // split maximize: paths that can leave focus on a hidden head
            CHyprSignalListener windowMoved;
            CHyprSignalListener workspaceMoved;
            CHyprSignalListener keyboardFocus;
            CHyprSignalListener layerOpened;
            CHyprSignalListener windowOpened;
        } m_listeners;
    };

    UP<CMonitorStateTracker>& monitorState();
}