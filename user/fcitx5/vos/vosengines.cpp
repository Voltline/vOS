/*
 * Input methods of vOS's own for fcitx5, built without its keyboard engine:
 *
 *   keyboard-us   English: takes no keys, so they go to the window as typed (the first input
 *                 method of a group, the one the trigger key switches back to)
 *   demo-pinyin   a few words of pinyin with candidates, for tests of the frontend and the
 *                 candidate window without the size of librime
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include <map>
#include <string>
#include <vector>
#include <fcitx-utils/i18n.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/log.h>
#include <fcitx/addonfactory.h>
#include <fcitx/addonmanager.h>
#include <fcitx/candidatelist.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputmethodengine.h>
#include <fcitx/inputmethodentry.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include <fcitx/text.h>

namespace fcitx {

namespace {

const std::map<std::string, std::vector<std::string>> &table() {
    static const std::map<std::string, std::vector<std::string>> words = {
        {"ni", {"你", "泥", "拟", "尼"}},     {"hao", {"好", "号", "毫", "豪"}},
        {"nihao", {"你好", "拟好"}},          {"zhong", {"中", "种", "重", "钟"}},
        {"wen", {"文", "问", "闻", "稳"}},    {"zhongwen", {"中文"}},
        {"shi", {"是", "时", "事", "十", "识"}}, {"jie", {"界", "节", "接", "解"}},
        {"shijie", {"世界", "视界"}},
    };
    return words;
}

class DemoWord : public CandidateWord {
public:
    DemoWord(std::string text) : CandidateWord(Text(text)), text_(std::move(text)) {}
    void select(InputContext *ic) const override;

private:
    std::string text_;
};

// What the demo has composed in each input context
struct DemoState {
    std::string typed;
};

std::map<InputContext *, DemoState> &states() {
    static std::map<InputContext *, DemoState> s;
    return s;
}

void refresh(InputContext *ic) {
    auto &st = states()[ic];
    auto &panel = ic->inputPanel();
    panel.reset();
    if (!st.typed.empty()) {
        Text pre(st.typed, TextFormatFlag::Underline);
        pre.setCursor(static_cast<int>(st.typed.size()));
        panel.setClientPreedit(pre);
        auto list = std::make_unique<CommonCandidateList>();
        list->setPageSize(5);
        list->setLabels({"1", "2", "3", "4", "5"});
        const auto &words = table();
        auto it = words.find(st.typed);
        if (it != words.end()) {
            for (const auto &w : it->second) list->append<DemoWord>(w);
        } else {
            // the longest syllable the letters start with, and the rest as they are
            for (size_t n = st.typed.size() - 1; n > 0; n--) {
                auto head = words.find(st.typed.substr(0, n));
                if (head != words.end()) {
                    for (const auto &w : head->second) list->append<DemoWord>(w + st.typed.substr(n));
                    break;
                }
            }
        }
        if (list->totalSize() > 0) {
            list->setGlobalCursorIndex(0);
            panel.setCandidateList(std::move(list));
        }
    }
    ic->updatePreedit();
    ic->updateUserInterface(UserInterfaceComponent::InputPanel);
}

void DemoWord::select(InputContext *ic) const {
    states()[ic].typed.clear();
    ic->commitString(text_);
    refresh(ic);
}

class VosEngines : public InputMethodEngineV2 {
public:
    explicit VosEngines(Instance *instance) : instance_(instance) {}

    std::vector<InputMethodEntry> listInputMethods() override {
        std::vector<InputMethodEntry> out;
        out.emplace_back("keyboard-us", "English (U.S.)", "en", "vosengines");
        out.back().setLabel("EN").setIcon("input-keyboard");
        out.emplace_back("demo-pinyin", "Chinese (Demo Pinyin)", "zh_CN", "vosengines");
        out.back().setLabel("拼").setIcon("fcitx-pinyin");
        return out;
    }

    void keyEvent(const InputMethodEntry &entry, KeyEvent &event) override {
        if (entry.uniqueName() != "demo-pinyin") {
            return;     // English: the window gets the key
        }
        auto *ic = event.inputContext();
        auto &st = states()[ic];
        const Key &key = event.key();
        if (event.isRelease()) {
            if (!st.typed.empty()) event.filterAndAccept();
            return;
        }
        if (key.states() == KeyStates() && key.sym() >= FcitxKey_a && key.sym() <= FcitxKey_z) {
            st.typed += static_cast<char>(key.sym());
            refresh(ic);
            event.filterAndAccept();
            return;
        }
        if (st.typed.empty()) {
            return;
        }
        event.filterAndAccept();
        auto list = ic->inputPanel().candidateList();
        int digit = key.digit();
        if ((key.check(FcitxKey_space) || (digit >= 1 && digit <= 5)) && list && list->size() > 0) {
            int i = key.check(FcitxKey_space) ? list->cursorIndex() : digit - 1;
            if (i >= 0 && i < list->size()) {
                list->candidate(i).select(ic);
            }
            return;
        }
        if (key.check(FcitxKey_space) || key.check(FcitxKey_Return)) {
            std::string text = st.typed;
            st.typed.clear();
            ic->commitString(text);
            refresh(ic);
            return;
        }
        if (key.check(FcitxKey_BackSpace)) {
            st.typed.pop_back();
            refresh(ic);
            return;
        }
        if (key.check(FcitxKey_Escape)) {
            st.typed.clear();
            refresh(ic);
            return;
        }
        if (list) {
            if (key.check(FcitxKey_Right) || key.check(FcitxKey_Down)) {
                if (auto *c = list->toCursorMovable()) c->nextCandidate();
                ic->updateUserInterface(UserInterfaceComponent::InputPanel);
            } else if (key.check(FcitxKey_Left) || key.check(FcitxKey_Up)) {
                if (auto *c = list->toCursorMovable()) c->prevCandidate();
                ic->updateUserInterface(UserInterfaceComponent::InputPanel);
            }
        }
    }

    void reset(const InputMethodEntry &, InputContextEvent &event) override {
        auto *ic = event.inputContext();
        states().erase(ic);
        ic->inputPanel().reset();
        ic->updatePreedit();
        ic->updateUserInterface(UserInterfaceComponent::InputPanel);
    }

    void deactivate(const InputMethodEntry &entry, InputContextEvent &event) override {
        reset(entry, event);
    }

private:
    Instance *instance_;
};

class VosEnginesFactory : public AddonFactory {
public:
    AddonInstance *create(AddonManager *manager) override {
        return new VosEngines(manager->instance());
    }
};

} // namespace

} // namespace fcitx

FCITX_ADDON_FACTORY_V2(vosengines, fcitx::VosEnginesFactory);
