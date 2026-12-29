/*
 * The vOS frontend of fcitx5. It connects to the vOS window server as the input method of its
 * user's windows (IM_BIND): each window that takes text is an input context, its keys come as
 * IM_KEY and are answered with whether fcitx5 took them, and commits and preedit go back to it.
 * The candidates are drawn in a ROLE_CANDIDATE window under the text cursor (vospanel.cpp).
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef VOS_FCITX5_VOSFRONTEND_H
#define VOS_FCITX5_VOSFRONTEND_H

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <fcitx-utils/event.h>
#include <fcitx-utils/trackableobject.h>
#include <fcitx/addoninstance.h>
#include <fcitx/inputcontext.h>
#include <fcitx/instance.h>

extern "C" {
#include <vos_display.h>
}

namespace fcitx {

class VosInputContext;
class VosPanel;

class VosFrontend : public AddonInstance {
public:
    explicit VosFrontend(Instance *instance);
    ~VosFrontend() override;

    Instance *instance() { return instance_; }
    vd_connection *connection() { return conn_; }
    VosPanel *panel() { return panel_.get(); }

private:
    bool connect();
    void disconnect();
    void dispatch();
    void handle(const vd_event &ev);
    VosInputContext *context(int handle, bool make);
    void send_status();     // the input sources and the current one, for the menu bar

    Instance *instance_;
    vd_connection *conn_ = nullptr;
    std::unique_ptr<EventSourceIO> io_;
    std::unique_ptr<EventSourceTime> retry_;
    // fcitx5 deletes the input contexts that are left when it shuts down
    // (InputContextManager::finalize), before it unloads this addon: so they are held by a
    // reference that knows, and deleted here only while they are still there
    std::unordered_map<int, TrackableObjectReference<InputContext>> contexts_;
    std::unique_ptr<VosPanel> panel_;
    std::vector<std::unique_ptr<HandlerTableEntry<EventHandler>>> watchers_;
    std::string sent_;      // the status last sent
    int active_ = -1;
};

} // namespace fcitx

#endif
