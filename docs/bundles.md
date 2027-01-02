# Application bundles

A desktop program can ship as a self-contained directory, `Name.app`. Copying it into
`/Applications` (for everyone) or `~/Applications` (for one user) installs it; removing the
directory uninstalls it. Nothing else on the system refers to its files.

```
Lens.app/
    Info              description, key = value lines
    bin/vlens         the program
    Resources/...     images, fonts, and data it ships with
```

`Info` keys:

| Key | Meaning |
| --- | --- |
| `name` | Shown in the Dock and in Files (default: the directory name without `.app`) |
| `id` | Reverse-DNS identity, such as `org.vos.lens` |
| `exec` | The program, a file name in `bin/` |
| `icon` | An image inside the bundle, relative to it |
| `version` | Free text |
| `args` | Words the program always starts with, before any others |

The program starts with `VOS_BUNDLE` set to the bundle's directory, so it finds its resources as
`$VOS_BUNDLE/Resources/...`. Bundles use the system's shared libraries; a bundle may carry its
own in `lib/`.

Starting one:

- `vopen /Applications/Lens.app [arguments]`, or `vopen -a "Glass Lens"` by name or id;
  `vopen -l` lists what is installed.
- Double-clicking a bundle in Files starts it instead of opening the folder.
- A Dock entry runs `vopen` with the bundle's path (`/etc/vos/dock.conf`).
- The Launchpad shows every installed bundle.

Managing them, as on macOS:

- Files has Applications in its sidebar and shows a bundle with its own icon and its name without
  `.app`. Copying a bundle into `/Applications` or `~/Applications` installs it; moving it to the
  Trash removes it.
- Dragging a bundle from Files or the Launchpad over the Dock parts the pinned icons where it would
  go; letting go pins it there (a line `app-id|Name|vopen <path>` in the user's dock.conf, where
  the app id is the program's name, as its windows report it). The drag carries the type
  `application/x-vos-bundle` (`display.BUNDLE_MIME`, the paths one per line) besides
  `text/uri-list`, so the Dock knows before the drop. A pinned bundle shows the bundle's icon.
- The Launchpad (`vlaunchpad`, the Dock's Launchpad icon) fills the screen with the
  applications in pages of seven columns, in name order; typing searches them by name, in the
  user's language or English. A click starts one; a click on the background, Escape, or another
  window taking the keyboard closes it. Starting it again while it is open closes it.

vLang programs read bundles with the `bundle` module (`user/display/bundle.vl`): `load(path)`,
`scan()`, and `launch(bundle, args)`.

The system's desktop programs are bundles: Files, Terminal, Clock, Preview, TextEdit, Settings,
Activity Monitor, Glass Lens, Launchpad, and the demos (SDL Demo, Sprites, Vitra Cube). The
Makefile builds each from `user/bundles/<Name>.app/Info` (APP_BUNDLES): the program goes in
`bin/`, with a link to it in `/usr/bin` so it is still a command, and its icon in
`Resources/icon.vicon`. Programs that live elsewhere (the SDL examples) have a link in `bin/`
(LINKED_BUNDLES). Later: an installer that shares identical files between bundles by reflink.
