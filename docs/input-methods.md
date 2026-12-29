# Input methods

vOS types Chinese, Japanese, Korean and other scripts through an input method: a program that
turns keys into text, showing the text it is still composing (the *preedit*) in the window and a
list of candidates by the cursor. The input method is [fcitx5](https://github.com/fcitx/fcitx5),
built statically with a vOS frontend in place of its Wayland, X11 and D-Bus ones.

```
 keys ──► vdisplay ──IM_KEY──► fcitx5 (vosfrontend) ──► engine (rime, hangul, …)
              ▲                    │
              │   IM_KEY_DONE,     │  candidate window (ROLE_CANDIDATE), drawn by vospanel
              │   IM_PREEDIT,      │
              │   IM_COMMIT        ▼
         window ◄── PREEDIT / COMMIT_TEXT / DELETE_SURROUNDING
```

## The protocol

The window server's side is in [display-protocol.md](display-protocol.md#input-methods). In short:

- A window that takes text asks for it with `WINDOW_TEXT_INPUT` (on, and a purpose: normal,
  terminal or password), then says where its caret is (`WINDOW_TEXT_CURSOR`) and, where it can,
  the text around it (`WINDOW_TEXT_SURROUNDING`).
- One program per user binds as the input method (`IM_BIND`). It is told which window has the
  text focus (`IM_ACTIVATE`, `IM_DEACTIVATE`), where the caret is in screen pixels (`IM_CURSOR`)
  and the surrounding text.
- Keys for that window go to the input method first (`IM_KEY`). It answers each with
  `IM_KEY_DONE`: handled, or not, when vdisplay passes the key on to the window. Keys not answered
  within 300 ms (counted from the answer to the key before) go to the window, so a stuck input
  method never takes the keyboard.
- The input method sets the preedit (`IM_PREEDIT`), commits text (`IM_COMMIT`), and deletes text
  around the caret (`IM_DELETE_SURROUNDING`). vdisplay passes these on only to the focused
  window.
- The candidate window is an ordinary window with `ROLE_CANDIDATE`: on top, never focused, frosted
  like menus.
- `IM_STATUS` tells the user's menu bar the input sources and the current one; the menu bar
  switches with `IM_SELECT`.

An input method serves only windows of its own user. Password fields (`TEXT_PASSWORD`) are not
sent to it.

## Clients

| Program | What it sends |
|---|---|
| Visor `TextField` | text input while focused; password for `secure` fields; the preedit drawn underlined at the caret |
| vedit | text input, the caret, the line as surrounding text; preedit inline |
| vterm | terminal purpose, the cursor cell; committed text goes to the pty |
| C programs | `vd_set_text_input`, `vd_set_text_cursor`, `vd_set_text_surrounding` in `vos_display.h`; `VD_PREEDIT`, `VD_COMMIT_TEXT`, `VD_DELETE_SURROUNDING` events |

## fcitx5 on vOS

`toolchain/build_fcitx5.sh` builds it, with libuv, fmt and libhangul, into `build/fcitx5-root`,
which the image installs:

- `/usr/bin/fcitx5`: one static binary with its addons linked in (`BUILD_SHARED_FCITX_ADDON=OFF`):
  the vOS frontend, the vOS engines, fcitx5-rime, fcitx5-hangul, and fcitx5's own imselector, quickphrase and
  unicode.
  fcitx5's keyboard engine (and so xkbcommon), D-Bus, X11, Wayland, emoji and spell are off.
- `/usr/share/fcitx5`: addon descriptions and data; `/usr/share/libhangul`: the hanja table;
  `/usr/share/rime-data`: Rime's schemas and dictionaries, already compiled.
- `/etc/xdg/fcitx5/config` and `profile`: the defaults. Control+Space switches the input source.

vsession starts fcitx5 for each user session; its log is `/tmp/fcitx5-<uid>.log`.

The vOS code is in `user/fcitx5/vos`:

- **vosfrontend** connects to vdisplay (`libvosdisplay`), binds as the input method, and makes an
  fcitx `InputContext` for each window that takes text. It turns vdisplay's evdev codes into
  keysyms, sends fcitx's commits and preedits back, and asks for the client-side input panel so
  that fcitx hands it the candidates.
- **vospanel** draws the candidate window in Lucid's style (a frosted card, the current candidate
  on an accent capsule, paging chevrons) under the caret, or above it when there is no room below.
  Clicking a candidate chooses it.
- **vosengines**: `keyboard-us`, which passes keys through (fcitx's keyboard engine needs
  xkbcommon), and `demo-pinyin`, a few words for testing without Rime.

The Settings app's Keyboard pane lists the input sources, adds and removes them (writing
`~/.config/fcitx5/profile` and starting fcitx5 again), and the menu bar shows the current one
left of the clock, with a menu to switch.

## Engines

- **Chinese**: fcitx5-rime 5.1.10 over librime 1.13.1, built in and shown as 拼. Full pinyin
  with sentence input: `luna_pinyin_simp` (Simplified) by default, `luna_pinyin` (Traditional)
  through Rime's schema menu (Control+`). There is no nine-key layout: that is a phone's.
  - `toolchain/build_rime.sh` builds librime and its libraries (yaml-cpp, leveldb, marisa,
    OpenCC; boost by its headers alone; no glog) static into the sysroot. librime's X11 key
    names come from fcitx5's own table, which has the same values.
  - It builds the same stack for the host too, and deploys there: `rime_deployer` compiles the
    prelude, essay and luna-pinyin data into `build/rime-data/build` (prism, table and reverse
    tables), and OpenCC's simplification tables go into `build/rime-data/opencc`. The image
    carries the result, so the first keystroke does not wait for a deployment.
  - Each user's learning (the user dictionary, a leveldb) is in
    `~/.local/share/fcitx5/rime/luna_pinyin.userdb`. `build/rime-data/default.custom.yaml` sets the
    schema list, nine candidates a page and Shift for English.
  - `/etc/xdg/fcitx5/conf/rime.conf` turns off fcitx5-rime's `PreeditCursorPositionAtBeginning`,
    which on Linux pins the caret to the start of the preedit; on vOS it stays where Rime puts it.
- **Korean**: fcitx5-hangul 5.1.6 over libhangul 0.2.0, built in. Dubeolsik by default; hanja
  through its hanja key.
- **Japanese**: the Vime engine with azooKey, later.

## Testing

The `gui` smoke group runs two checks:

- `imdemo --test`, a small input method in vLang, against its own test window: the preedit, the
  candidates, a commit, and keys it lets through.
- fcitx5 with `demo-pinyin` against `imdemo --probe`: a key reaches the window, Control+Space
  switches, a word is composed and committed through the candidate list; Control+Space again
  switches to Korean, and "gksrmf" commits 한글; once more, to Rime, where a whole sentence
  of pinyin is split into syllables with the caret at its end, and Space commits
  我正在尝试使用拼音进行输入; the user dictionary is written.
