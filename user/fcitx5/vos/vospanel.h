/*
 * The candidate window of the vOS frontend: a frosted Lucid card under the text cursor, with the
 * input method's auxiliary text above a row of numbered candidates, the current one on an accent
 * capsule. A click picks a candidate.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#ifndef VOS_FCITX5_VOSPANEL_H
#define VOS_FCITX5_VOSPANEL_H

#include <memory>
#include <string>
#include <vector>
#include <fcitx/inputcontext.h>
#include <fcitx-utils/event.h>

extern "C" {
#include <vos_display.h>
}

namespace fcitx {

class VosFrontend;

class VosPanel {
public:
    explicit VosPanel(VosFrontend *frontend);
    ~VosPanel();

    void update(InputContext *ic);  // the input panel of ic changed
    void moved(InputContext *ic);   // its cursor moved
    void hide();        // at once
    void hide_soon();   // unless something to show comes first: between two keys the panel is
                        // often empty for a moment, and hiding then would make it flash
    void forget(InputContext *ic);  // it is going away
    // An event for one of our windows; true if it was
    bool event(const vd_event &ev);

private:
    struct Item {
        std::string label;
        std::string text;
        int x = 0;
        int w = 0;
    };

    bool fonts();
    void layout_and_draw();
    void place();

    VosFrontend *frontend_;
    vd_window *win_ = nullptr;
    vd_font *font_ = nullptr;
    vd_font *small_ = nullptr;
    int scale_ = 1;
    int width_ = 0;     // pixels
    int height_ = 0;
    InputContext *ic_ = nullptr;
    std::string aux_;
    std::vector<Item> items_;
    int cursor_ = -1;
    bool prev_ = false;
    bool next_ = false;
    int cx_ = 0;        // the text cursor, screen pixels
    int cy_ = 0;
    int cbottom_ = 0;
    std::unique_ptr<EventSourceTime> hide_timer_;
};

} // namespace fcitx

#endif
