/*
 * The candidate window of the vOS frontend; see vospanel.h. It follows Lucid (docs/design/lucid.md):
 * the card is frosted glass like a menu, with the outer corner radius, and the current candidate
 * sits on an accent capsule with the inner radius, inset by the same 5 points.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "vospanel.h"

#include <algorithm>
#include <cmath>
#include <fcitx/candidatelist.h>
#include <fcitx/inputpanel.h>
#include <fcitx/instance.h>
#include "vosfrontend.h"

namespace fcitx {

namespace {

const char *SANS = "/usr/share/fonts/misans/MiSans-Regular.ttf";
const double CORNER_OUTER = 12.2;   // points, as theme.vl
const double CORNER_INNER = 7.8;
const int INSET = 5;
const uint32_t PANEL = 0xf6f6f8;    // a menu's colour and opacity
const int PANEL_ALPHA = 214;
const uint32_t INK = 0x1a1a1e;
const uint32_t MUTED = 0x6e6e73;
const uint32_t ACCENT = 0x2474f5;
const uint32_t ON_ACCENT = 0xffffff;
const uint32_t ON_ACCENT_MUTED = 0xdfe8ff;

// How much of pixel (x, y) a rectangle with round corners of radius r covers, 0..1
double coverage(double x, double y, double rx, double ry, double rw, double rh, double r) {
    double px = x + 0.5 - rx;
    double py = y + 0.5 - ry;
    if (px < 0 || py < 0 || px > rw || py > rh) {
        return std::clamp(0.5 - std::max(std::max(-px, px - rw), std::max(-py, py - rh)), 0.0, 1.0);
    }
    double dx = std::max({r - px, 0.0, px - (rw - r)});
    double dy = std::max({r - py, 0.0, py - (rh - r)});
    double d = std::sqrt(dx * dx + dy * dy) - r;
    if (dx == 0 && dy == 0) {
        d = -std::min({px, py, rw - px, rh - py});
    }
    return std::clamp(0.5 - d, 0.0, 1.0);
}

uint32_t mix(uint32_t a, uint32_t b, double t) {
    uint32_t out = 0;
    for (int s = 0; s <= 16; s += 8) {
        double ca = (a >> s) & 0xff;
        double cb = (b >> s) & 0xff;
        out |= static_cast<uint32_t>(std::lround(ca + (cb - ca) * t)) << s;
    }
    return out;
}

void fill_round(uint32_t *px, int w, int h, int rx, int ry, int rw, int rh, double r, uint32_t color) {
    for (int y = std::max(0, ry); y < std::min(h, ry + rh); y++) {
        for (int x = std::max(0, rx); x < std::min(w, rx + rw); x++) {
            double c = coverage(x, y, rx, ry, rw, rh, r);
            if (c > 0) {
                px[y * w + x] = mix(px[y * w + x], color, c);
            }
        }
    }
}

} // namespace

VosPanel::VosPanel(VosFrontend *frontend) : frontend_(frontend) {}

VosPanel::~VosPanel() {
    hide();
    if (font_) vd_font_close(font_);
    if (small_) vd_font_close(small_);
}

bool VosPanel::fonts() {
    int k = vd_screen_scale(frontend_->connection());
    if (font_ && k == scale_) {
        return true;
    }
    if (font_) vd_font_close(font_);
    if (small_) vd_font_close(small_);
    scale_ = k;
    // Source Sans 3 is opened 10% larger, as text.vl's adjusted_size
    font_ = vd_font_open(SANS, (15 * k * 110 + 50) / 100);
    small_ = vd_font_open(SANS, (11 * k * 110 + 50) / 100);
    if (!font_) font_ = vd_font_open(VD_FONT_SANS, 15 * k);
    if (!small_) small_ = vd_font_open(VD_FONT_SANS, 11 * k);
    if (!font_) font_ = vd_font_builtin(2 * k);
    if (!small_) small_ = vd_font_builtin(k);
    return font_ && small_;
}

void VosPanel::update(InputContext *ic) {
    ic_ = ic;
    auto &panel = ic->inputPanel();
    items_.clear();
    cursor_ = -1;
    prev_ = next_ = false;
    // What is composed when the window cannot show it, and the engine's hints
    aux_ = panel.auxUp().toString();
    std::string pre = panel.preedit().toString();
    if (!pre.empty()) {
        aux_ = aux_.empty() ? pre : aux_ + "  " + pre;
    }
    if (auto list = panel.candidateList()) {
        for (int i = 0; i < list->size(); i++) {
            Item it;
            it.label = list->label(i).toString();
            while (!it.label.empty() && (it.label.back() == ' ' || it.label.back() == '.')) it.label.pop_back();
            it.text = list->candidate(i).text().toString();
            std::string comment = list->candidate(i).comment().toString();
            if (!comment.empty()) it.text += " " + comment;
            items_.push_back(std::move(it));
        }
        cursor_ = list->cursorIndex();
        if (auto *pages = list->toPageable()) {
            prev_ = pages->hasPrev();
            next_ = pages->hasNext();
        }
    }
    std::string down = panel.auxDown().toString();
    if (!down.empty() && items_.empty()) {
        aux_ = aux_.empty() ? down : aux_ + "  " + down;
    }
    if (items_.empty() && aux_.empty()) {
        hide_soon();
        return;
    }
    hide_timer_.reset();
    moved(ic);
}

void VosPanel::moved(InputContext *ic) {
    if (ic != ic_) {
        return;
    }
    const Rect &r = ic->cursorRect();
    cx_ = r.left();
    cy_ = r.top();
    cbottom_ = r.bottom();
    if (items_.empty() && aux_.empty()) {
        return;
    }
    layout_and_draw();
}

void VosPanel::forget(InputContext *ic) {
    if (ic == ic_) {
        hide();
        ic_ = nullptr;
    }
}

void VosPanel::hide_soon() {
    if (!win_) {
        hide();
        return;
    }
    if (hide_timer_) {
        return;
    }
    hide_timer_ = frontend_->instance()->eventLoop().addTimeEvent(
        CLOCK_MONOTONIC, now(CLOCK_MONOTONIC) + 80000, 0,
        [this](EventSourceTime *, uint64_t) {
            // The timer is reset inside hide(): take it out first, it is running
            auto keep = std::move(hide_timer_);
            if (items_.empty() && aux_.empty()) {
                hide();
            }
            return true;
        });
}

void VosPanel::hide() {
    hide_timer_.reset();
    if (win_) {
        vd_destroy_window(win_);
        win_ = nullptr;
    }
    items_.clear();
    aux_.clear();
}

void VosPanel::place() {
    int sw, sh;
    vd_screen_size(frontend_->connection(), &sw, &sh);
    int gap = 4 * scale_;
    int x = cx_ - INSET * scale_;
    int y = cbottom_ + gap;
    if (y + height_ > sh && cy_ - gap - height_ >= 0) {
        y = cy_ - gap - height_;    // no room below the cursor: above it
    }
    x = std::max(0, std::min(x, sw - width_));
    vd_move(win_, x, y);
}

void VosPanel::layout_and_draw() {
    vd_connection *c = frontend_->connection();
    if (!c || !fonts()) {
        return;
    }
    const int k = scale_;
    const int pad = INSET * k;
    const int item_h = 28 * k;
    const int aux_h = aux_.empty() ? 0 : 20 * k;
    const int label_gap = 4 * k;
    const int spacing = 6 * k;
    int x = pad;
    for (auto &it : items_) {
        it.x = x;
        it.w = 10 * k + vd_text_width(small_, it.label.c_str()) + label_gap + vd_text_width(font_, it.text.c_str()) + 10 * k;
        x += it.w + spacing;
    }
    int w = std::max(x - spacing + pad, 0);
    if (prev_ || next_) {
        w += 22 * k;
    }
    int aux_w = aux_.empty() ? 0 : 10 * k + vd_text_width(small_, aux_.c_str()) + 10 * k + 2 * pad;
    w = std::max({w, aux_w, 60 * k});
    int h = pad + aux_h + (items_.empty() ? 0 : item_h) + pad;
    if (items_.empty()) {
        h = pad + 22 * k + pad;
    }

    // A new size keeps the window (a new one would appear, fading in, on every key)
    if (win_ && (w != width_ || h != height_) && vd_resize(win_, w, h) != 0) {
        vd_destroy_window(win_);
        win_ = nullptr;
    }
    width_ = w;
    height_ = h;
    if (!win_) {
        win_ = vd_create_window(c, w, h, "candidates");
        if (!win_) {
            return;
        }
        vd_set_scale(win_, k);
        vd_set_role(win_, VD_ROLE_CANDIDATE);
        vd_set_alpha(win_, 1);
    }
    uint32_t *px = vd_pixels(win_);
    std::fill(px, px + static_cast<size_t>(w) * h, PANEL);

    int y = pad;
    if (!aux_.empty()) {
        int ty = y + (aux_h - vd_font_line_height(small_)) / 2;
        int ax = items_.empty() ? pad + 10 * k : pad + 10 * k;
        vd_draw_text(px, w, h, ax, items_.empty() ? pad + (22 * k - vd_font_line_height(small_)) / 2 : ty, MUTED, small_, aux_.c_str());
        y += aux_h;
    }
    for (size_t i = 0; i < items_.size(); i++) {
        const auto &it = items_[i];
        bool on = static_cast<int>(i) == cursor_;
        if (on) {
            fill_round(px, w, h, it.x, y, it.w, item_h, CORNER_INNER * k, ACCENT);
        }
        int lx = it.x + 10 * k;
        int ly = y + (item_h - vd_font_line_height(small_)) / 2 + k;
        vd_draw_text(px, w, h, lx, ly, on ? ON_ACCENT_MUTED : MUTED, small_, it.label.c_str());
        int tx = lx + vd_text_width(small_, it.label.c_str()) + label_gap;
        int ty = y + (item_h - vd_font_line_height(font_)) / 2;
        vd_draw_text(px, w, h, tx, ty, on ? ON_ACCENT : INK, font_, it.text.c_str());
    }
    if (prev_ || next_) {
        // Two small chevrons at the right end: more candidates on the pages before and after
        int ax = w - pad - 16 * k;
        int ay = y + item_h / 2;
        uint32_t pc = prev_ ? INK : 0xc7c7cc;
        uint32_t nc = next_ ? INK : 0xc7c7cc;
        auto put = [&](int xx, int yy, uint32_t col) {
            if (xx >= 0 && yy >= 0 && xx < w && yy < h) px[yy * w + xx] = col;
        };
        for (int d = 0; d < 4 * k; d++) {
            for (int t = 0; t <= k; t++) {
                put(ax + 4 * k - d, ay - 6 * k + d + t, pc);
                put(ax + 4 * k + d, ay - 6 * k + d + t, pc);
                put(ax + 4 * k - d, ay + 6 * k - d - t, nc);
                put(ax + 4 * k + d, ay + 6 * k - d - t, nc);
            }
        }
    }

    // The card: the panel colour at a menu's opacity inside the outer radius, with a faint edge,
    // premultiplied; the window server frosts what is behind it
    double r = CORNER_OUTER * k;
    for (int yy = 0; yy < h; yy++) {
        for (int xx = 0; xx < w; xx++) {
            double outer = coverage(xx, yy, 0, 0, w, h, r);
            double inner = coverage(xx, yy, 1, 1, w - 2, h - 2, std::max(0.0, r - 1));
            double a_in = inner * PANEL_ALPHA / 255.0;
            double a_edge = (outer - inner) * 26 / 255.0;
            uint32_t rgb = px[yy * w + xx];
            uint32_t out = 0;
            for (int s = 0; s <= 16; s += 8) {
                out |= static_cast<uint32_t>(std::lround(((rgb >> s) & 0xff) * a_in)) << s;
            }
            uint32_t a = static_cast<uint32_t>(std::lround((a_in + a_edge) * 255));
            px[yy * w + xx] = (std::min(a, 255u) << 24) | out;
        }
    }
    place();
    vd_damage(win_, 0, 0, w, h);
    vd_present(win_);
}

bool VosPanel::event(const vd_event &ev) {
    if (!win_ || ev.window != win_) {
        return false;
    }
    if (ev.type == VD_POINTER_BUTTON && ev.pressed && ev.button == VD_BTN_LEFT && ic_) {
        int pad = INSET * scale_;
        int aux_h = aux_.empty() ? 0 : 20 * scale_;
        if (ev.y < pad + aux_h) {
            return true;
        }
        auto list = ic_->inputPanel().candidateList();
        if (!list) {
            return true;
        }
        for (size_t i = 0; i < items_.size() && static_cast<int>(i) < list->size(); i++) {
            if (ev.x >= items_[i].x && ev.x < items_[i].x + items_[i].w) {
                list->candidate(static_cast<int>(i)).select(ic_);
                break;
            }
        }
        if (prev_ || next_) {
            if (auto *pages = list->toPageable(); pages && ev.x >= width_ - pad - 22 * scale_) {
                if (ev.y < pad + aux_h + 14 * scale_) {
                    if (pages->hasPrev()) pages->prev();
                } else if (pages->hasNext()) {
                    pages->next();
                }
                ic_->updateUserInterface(UserInterfaceComponent::InputPanel);
            }
        }
    }
    return true;
}

} // namespace fcitx
