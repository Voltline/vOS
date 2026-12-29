# Desktop Settings Schema

vOS desktop settings are stored as `key=value` files:

- System defaults: `/etc/vos/desktop.conf`
- Per-user overrides: `~/.config/vos/desktop.conf` (takes precedence over system defaults)

The authoritative schema lives in `user/apps/vsettings.c` (`SCHEMA[]`). You can inspect it on a running system with:

```sh
vsettings keys        # aligned table
vsettings keys --kv   # machine-readable key=value lines
vsettings keys --md   # Markdown table matching this document
```

## CLI Commands

| Command | Description |
| :--- | :--- |
| `vsettings list` | Print merged effective settings (`system` overridden by `user`). |
| `vsettings get <key>` | Print the effective value for `<key>`, falling back to the schema default. Exits `1` for unknown keys. |
| `vsettings set [--system] <key> <value>` | Validate `<key>` and `<value>` against the schema and write atomically (exits `2` on unknown key or invalid value). Updating `volume` or `mute` also applies live via `/dev/mixer`. |
| `vsettings keys [--kv\|--md]` | List all known settings with their type, default, allowed values, and readers. |
| `vsettings tz [ZONE]` | Query or change the time zone (validated against `/usr/share/zoneinfo`). Root also updates `/etc/localtime`, `/etc/timezone`, and system `desktop.conf`. |
| `vsettings apply-sound` | Re-apply the merged `volume` and `mute` values to `/dev/mixer`. |

## Keys

| Key | Type | Default | Allowed | Readers |
| :--- | :--- | :--- | :--- | :--- |
| `wallpaper` | path | `/usr/share/vos/wallpapers/dusk.ppm` | absolute path or empty | vdisplay, vprefs |
| `scale` | enum | `auto` | auto\|1\|2 | vdisplay, vprefs |
| `timezone` | timezone | `UTC` | IANA zone (set via vsettings tz) | vdisplay, vprefs, vgreeter, libc |
| `dock` | path | `/etc/vos/dock.conf` | absolute path | vshell |
| `dock_size` | int | `52` | 36..76 | vshell, vdisplay, vprefs |
| `autostart` | string | `` | comma/colon commands or empty | vsession |
| `autologin` | ident | `` | username or empty | vsession, vprefs |
| `appearance` | enum | `light` | light\|dark\|auto | vdisplay, vshell, vprefs, visor |
| `accent` | enum | `blue` | blue\|purple\|pink\|red\|orange\|yellow\|green\|graphite | vprefs, visor, theme |
| `glass_level` | enum | `liquid` | solid\|frosted\|liquid_lite\|liquid\|0\|1\|2\|3 | vdisplay, vprefs |
| `compositor` | enum | `auto` | auto\|cpu | vdisplay, vprefs |
| `reduce_motion` | bool | `false` | true\|false | vdisplay, vshell, vgreeter, vprefs, theme |
| `scroll_natural` | bool | `true` | true\|false | vdisplay, vprefs |
| `scroll_natural_mouse` | bool | `` | true\|false or empty | vdisplay, vprefs |
| `scroll_natural_trackpad` | bool | `` | true\|false or empty | vdisplay, vprefs |
| `volume` | int | `100` | 0..100 | vsettings, vsoundd, vprefs |
| `mute` | bool | `false` | true\|false | vsettings, vsoundd, vprefs |
| `alert_sound` | ident | `alert` | sound name | vsoundd, vprefs |
| `interface_sounds` | bool | `true` | true\|false | vsoundd, vdisplay, vshell, vprefs |
| `clock_24h` | bool | `true` | true\|false | vshell, vgreeter, vprefs |
| `lock_after` | int | `0` | 0..86400 | vdisplay, vprefs |
| `require_password` | bool | `true` | true\|false | vdisplay, vsession, vprefs |
| `login_style` | enum | `list` | list\|name | vgreeter, vprefs |
| `key_repeat_delay_ms` | int | `500` | 150..2000 | vdisplay, vprefs |
| `key_repeat_rate_hz` | int | `30` | 2..60 | vdisplay, vprefs |
| `keyboard_layout` | keymap | `us` | [a-zA-Z0-9_-]{1,32} | vdisplay, vprefs |
| `pointer_speed` | float | `0.5` | 0.0..1.0 | vdisplay, vprefs |
| `pointer_accel` | bool | `true` | true\|false | vdisplay, vprefs |
| `primary_button` | enum | `left` | left\|right | vdisplay, vprefs |
| `double_click_ms` | int | `400` | 200..900 | vdisplay, visor, vprefs |
| `dock_magnify` | float | `0.55` | 0.0..1.0 | vshell, vprefs |
| `dock_position` | enum | `bottom` | bottom\|left\|right | vshell, vprefs |
| `dock_autohide` | bool | `false` | true\|false | vshell, vprefs |
| `dock_recent` | bool | `true` | true\|false | vshell, vprefs |
| `minimize_effect` | enum | `genie` | genie\|scale | vdisplay, vprefs |
| `night_colour` | enum | `off` | off\|sunset\|custom | vdisplay, vprefs |
| `night_from` | time | `20:00` | HH:MM | vdisplay, vprefs |
| `night_to` | time | `07:00` | HH:MM | vdisplay, vprefs |
| `night_warmth` | float | `0.5` | 0.0..1.0 | vdisplay, vprefs |
| `resolution` | resolution | `auto` | auto\|WxH | vdisplay, vprefs |
| `text_size` | enum | `default` | small\|default\|large\|larger | theme, visor, vprefs |
| `pointer_size` | float | `1.0` | 1.0..3.0 | vdisplay, vprefs |
| `contrast` | bool | `false` | true\|false | theme, vdisplay, vprefs |
| `highlight` | enum | `accent` | accent\|blue\|purple\|pink\|red\|orange\|yellow\|green\|graphite | theme, visor, vprefs |
| `scroll_bars` | enum | `auto` | auto\|always | visor, vprefs |
| `chinese_font` | enum | `misans` | misans\|harmonyos\|neo-xihei | vd_font_file, vprefs |
| `terminal_font` | enum | `noto-mono` | noto-mono\|inconsolata | vterm, vprefs |
| `language` | enum | `en` | en\|zh-Hans | i18n (every desktop program), vprefs |
| `sidebar_icon_size` | enum | `medium` | small\|medium\|large | visor, vprefs |
