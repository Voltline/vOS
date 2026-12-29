/*
 * The vOS frontend of fcitx5; see vosfrontend.h.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "vosfrontend.h"

#include <cerrno>
#include <cstring>
#include <fcitx-utils/capabilityflags.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <fcitx-utils/utf8.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/inputmethodentry.h>
#include <fcitx/inputmethodgroup.h>
#include <fcitx/inputmethodmanager.h>
#include <fcitx/inputpanel.h>
#include "vospanel.h"

namespace fcitx {

namespace {

// evdev key codes that do not type a character, as X keysyms
KeySym special_key(int code) {
    switch (code) {
    case 1: return FcitxKey_Escape;
    case 14: return FcitxKey_BackSpace;
    case 15: return FcitxKey_Tab;
    case 28: return FcitxKey_Return;
    case 29: return FcitxKey_Control_L;
    case 42: return FcitxKey_Shift_L;
    case 54: return FcitxKey_Shift_R;
    case 56: return FcitxKey_Alt_L;
    case 57: return FcitxKey_space;
    case 58: return FcitxKey_Caps_Lock;
    case 96: return FcitxKey_KP_Enter;
    case 97: return FcitxKey_Control_R;
    case 100: return FcitxKey_Alt_R;
    case 102: return FcitxKey_Home;
    case 103: return FcitxKey_Up;
    case 104: return FcitxKey_Page_Up;
    case 105: return FcitxKey_Left;
    case 106: return FcitxKey_Right;
    case 107: return FcitxKey_End;
    case 108: return FcitxKey_Down;
    case 109: return FcitxKey_Page_Down;
    case 110: return FcitxKey_Insert;
    case 111: return FcitxKey_Delete;
    case 125: return FcitxKey_Super_L;
    case 126: return FcitxKey_Super_R;
    default: break;
    }
    if (code >= 59 && code <= 68) {
        return static_cast<KeySym>(FcitxKey_F1 + (code - 59));
    }
    return FcitxKey_None;
}

// The US layout's unshifted character for an evdev code, for keys whose character the window
// server leaves out (Ctrl+letter gives a control code)
uint32_t us_char(int code) {
    static const char row1[] = "1234567890-=";   // codes 2..13
    static const char row2[] = "qwertyuiop[]";   // 16..27
    static const char row3[] = "asdfghjkl;'`";   // 30..41
    static const char row4[] = "\\zxcvbnm,./";   // 43..53
    if (code >= 2 && code <= 13) return static_cast<uint8_t>(row1[code - 2]);
    if (code >= 16 && code <= 27) return static_cast<uint8_t>(row2[code - 16]);
    if (code >= 30 && code <= 41) return static_cast<uint8_t>(row3[code - 30]);
    if (code >= 43 && code <= 53) return static_cast<uint8_t>(row4[code - 43]);
    return 0;
}

Key key_of(int code, int ch, int mods) {
    KeyStates states;
    if (mods & VD_MOD_SHIFT) states |= KeyState::Shift;
    if (mods & VD_MOD_CTRL) states |= KeyState::Ctrl;
    if (mods & VD_MOD_ALT) states |= KeyState::Alt;
    if (mods & VD_MOD_CAPS) states |= KeyState::CapsLock;
    KeySym sym = special_key(code);
    if (sym == FcitxKey_None) {
        uint32_t c = ch >= 32 && ch != 127 ? static_cast<uint32_t>(ch) : us_char(code);
        if (c != 0) {
            sym = Key::keySymFromUnicode(c);
        }
    }
    // XKB key codes are evdev codes plus 8
    return Key(sym, states, code + 8);
}

// Bytes of the first `chars` characters of s from byte `from`
int utf8_bytes(const std::string &s, size_t from, int chars) {
    size_t at = from;
    for (int i = 0; i < chars && at < s.size(); i++) {
        at++;
        while (at < s.size() && (static_cast<uint8_t>(s[at]) & 0xc0) == 0x80) at++;
    }
    return static_cast<int>(at - from);
}

} // namespace

class VosInputContext : public InputContext {
public:
    VosInputContext(VosFrontend *frontend, int handle, const std::string &program)
        : InputContext(frontend->instance()->inputContextManager(), program),
          frontend_(frontend), handle_(handle) {
        created();
    }
    ~VosInputContext() override {
        if (frontend_->panel()) {
            frontend_->panel()->forget(this);
        }
        destroy();
    }

    const char *frontend() const override { return "vos"; }
    int handle() const { return handle_; }

    void commitStringImpl(const std::string &text) override {
        if (frontend_->connection()) {
            vd_im_commit(frontend_->connection(), handle_, text.c_str());
        }
    }

    void forwardKeyImpl(const ForwardKeyEvent &key) override {
        // The protocol has no way to type into a window: only answers to its own keys
        FCITX_DEBUG() << "vos: forward key " << key.key().toString() << " dropped";
    }

    void deleteSurroundingTextImpl(int offset, unsigned int size) override {
        if (!frontend_->connection()) {
            return;
        }
        // fcitx counts characters from the cursor; the window bytes around it
        const auto &st = surroundingText();
        const std::string &text = st.text();
        size_t cursor = static_cast<size_t>(utf8_bytes(text, 0, static_cast<int>(st.cursor())));
        int before = 0;
        int after = 0;
        if (offset < 0) {
            int back = -offset;
            size_t start = static_cast<size_t>(utf8_bytes(text, 0, static_cast<int>(st.cursor()) - back));
            before = static_cast<int>(cursor - start);
            int rest = static_cast<int>(size) - back;
            if (rest > 0) after = utf8_bytes(text, cursor, rest);
        } else {
            size_t from = cursor + static_cast<size_t>(utf8_bytes(text, cursor, offset));
            if (offset == 0) after = utf8_bytes(text, cursor, static_cast<int>(size));
            else after = static_cast<int>(from - cursor) + utf8_bytes(text, from, static_cast<int>(size));
        }
        vd_im_delete_surrounding(frontend_->connection(), handle_, before, after);
    }

    void updatePreeditImpl() override {
        if (!frontend_->connection()) {
            return;
        }
        const Text &pre = inputPanel().clientPreedit();
        std::string text = pre.toString();
        int cursor = pre.cursor();
        vd_im_preedit(frontend_->connection(), handle_, text.c_str(), cursor, cursor);
    }

    void updateClientSideUIImpl() override {
        if (frontend_->panel()) {
            frontend_->panel()->update(this);
        }
    }

private:
    VosFrontend *frontend_;
    int handle_;
};

VosFrontend::VosFrontend(Instance *instance) : instance_(instance) {
    for (auto type : {EventType::InputContextSwitchInputMethod, EventType::InputMethodGroupChanged,
                      EventType::InputContextFocusIn}) {
        watchers_.push_back(instance_->watchEvent(type, EventWatcherPhase::PostInputMethod,
                                                  [this](Event &) { send_status(); }));
    }
    if (!connect()) {
        // The window server may come up after us (or restart): try again every second
        retry_ = instance_->eventLoop().addTimeEvent(
            CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000000, 0,
            [this](EventSourceTime *source, uint64_t) {
                if (connect()) {
                    return true;
                }
                source->setNextInterval(1000000);
                source->setOneShot();
                return true;
            });
    }
}

VosFrontend::~VosFrontend() {
    // The status watchers first: destroying the contexts below can still raise events
    watchers_.clear();
    disconnect();
}

bool VosFrontend::connect() {
    if (conn_) {
        return true;
    }
    conn_ = vd_connect();
    if (!conn_) {
        return false;
    }
    if (vd_im_bind(conn_) < 0) {
        vd_disconnect(conn_);
        conn_ = nullptr;
        return false;
    }
    FCITX_INFO() << "vos: bound as the input method";
    panel_ = std::make_unique<VosPanel>(this);
    sent_.clear();
    send_status();
    io_ = instance_->eventLoop().addIOEvent(
        vd_fd(conn_), IOEventFlag::In,
        [this](EventSourceIO *, int, IOEventFlags) {
            dispatch();
            return true;
        });
    return true;
}

void VosFrontend::disconnect() {
    io_.reset();
    // The contexts before the panel: a context going away hides its candidates
    for (auto &entry : contexts_) {
        delete entry.second.get();
    }
    contexts_.clear();
    panel_.reset();
    active_ = -1;
    if (conn_) {
        vd_disconnect(conn_);
        conn_ = nullptr;
    }
}

void VosFrontend::dispatch() {
    vd_event ev;
    for (;;) {
        int r = vd_next_event(conn_, &ev, 0);
        if (r < 0) {
            FCITX_WARN() << "vos: the window server went away";
            disconnect();
            retry_ = instance_->eventLoop().addTimeEvent(
                CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 1000000, 0,
                [this](EventSourceTime *source, uint64_t) {
                    if (!connect()) {
                        source->setNextInterval(1000000);
                        source->setOneShot();
                    }
                    return true;
                });
            return;
        }
        if (r == 0) {
            return;
        }
        handle(ev);
        if (!conn_) {
            return;
        }
    }
}

void VosFrontend::send_status() {
    if (!conn_) {
        return;
    }
    auto &ims = instance_->inputMethodManager();
    // Before fcitx5 has read the profile there are no groups, and currentGroup() has nothing to
    // give: the group's load sends InputMethodGroupChanged, and the status goes then
    if (ims.groupCount() == 0) {
        return;
    }
    std::string list;
    for (const auto &item : ims.currentGroup().inputMethodList()) {
        const auto *entry = ims.entry(item.name());
        if (!entry) {
            continue;
        }
        std::string label = entry->label().empty() ? entry->uniqueName() : entry->label();
        std::string name = entry->nativeName().empty() ? entry->name() : entry->nativeName();
        list += entry->uniqueName() + "\t" + label + "\t" + name + "\n";
    }
    std::string current = instance_->currentInputMethod();
    if (current + "\n" + list == sent_) {
        return;
    }
    sent_ = current + "\n" + list;
    vd_im_status(conn_, current.c_str(), list.c_str());
}

VosInputContext *VosFrontend::context(int handle, bool make) {
    auto it = contexts_.find(handle);
    if (it != contexts_.end()) {
        if (auto *ic = it->second.get()) {
            return static_cast<VosInputContext *>(ic);
        }
        contexts_.erase(it);
    }
    if (!make) {
        return nullptr;
    }
    auto *ic = new VosInputContext(this, handle, "");
    contexts_.emplace(handle, ic->watch());
    return ic;
}

void VosFrontend::handle(const vd_event &ev) {
    switch (ev.type) {
    case VD_IM_ACTIVATE: {
        auto *ic = context(ev.context, true);
        CapabilityFlags caps{CapabilityFlag::Preedit, CapabilityFlag::FormattedPreedit,
                             CapabilityFlag::ClientSideInputPanel};
        if (ev.purpose == VD_TEXT_TERMINAL) {
            caps |= CapabilityFlag::Terminal;
        } else {
            caps |= CapabilityFlag::SurroundingText;
        }
        ic->setCapabilityFlags(caps);
        active_ = ev.context;
        ic->focusIn();
        break;
    }
    case VD_IM_DEACTIVATE:
        if (auto *ic = context(ev.context, false)) {
            ic->reset();
            ic->focusOut();
        }
        if (ev.context == active_) {
            active_ = -1;
            if (panel_) panel_->hide();
        }
        // The window may be gone for good: drop contexts that are not shown
        for (auto it = contexts_.begin(); it != contexts_.end();) {
            if (it->first != active_ && contexts_.size() > 16) {
                delete it->second.get();
                it = contexts_.erase(it);
            } else {
                ++it;
            }
        }
        break;
    case VD_IM_CURSOR:
        if (auto *ic = context(ev.context, false)) {
            ic->setCursorRect(Rect(ev.x, ev.y, ev.x + ev.width, ev.y + ev.height));
            if (panel_) panel_->moved(ic);
        }
        break;
    case VD_IM_SURROUNDING:
        if (auto *ic = context(ev.context, false)) {
            std::string text = ev.text ? ev.text : "";
            if (!utf8::validate(text)) {
                break;
            }
            auto chars = [&text](int bytes) {
                if (bytes < 0) bytes = 0;
                if (static_cast<size_t>(bytes) > text.size()) bytes = static_cast<int>(text.size());
                return static_cast<unsigned int>(utf8::length(text, 0, static_cast<size_t>(bytes)));
            };
            ic->surroundingText().setText(text, chars(ev.x), chars(ev.y));
            ic->updateSurroundingText();
        }
        break;
    case VD_IM_SELECT: {
        std::string id = ev.text ? ev.text : "";
        if (auto *ic = instance_->mostRecentInputContext()) {
            instance_->setCurrentInputMethod(ic, id, false);
        } else {
            instance_->setCurrentInputMethod(id);
        }
        send_status();
        break;
    }
    case VD_IM_KEY: {
        bool handled = false;
        auto *ic = context(ev.context, false);
        if (ic && ev.context == active_) {
            KeyEvent key(ic, key_of(ev.code, ev.ch, ev.mods), ev.pressed == 0);
            handled = ic->keyEvent(key);
        }
        if (conn_) {
            vd_im_key_done(conn_, ev.serial, handled ? 1 : 0);
        }
        break;
    }
    default:
        if (panel_) panel_->event(ev);
        break;
    }
}

class VosFrontendFactory : public AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override {
        return new VosFrontend(manager->instance());
    }
};

} // namespace fcitx

FCITX_ADDON_FACTORY_V2(vosfrontend, fcitx::VosFrontendFactory);
