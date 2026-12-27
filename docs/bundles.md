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

The program starts with `VOS_BUNDLE` set to the bundle's directory, so it finds its resources as
`$VOS_BUNDLE/Resources/...`. Bundles use the system's shared libraries; a bundle may carry its
own in `lib/`.

Starting one:

- `vopen /Applications/Lens.app [arguments]`, or `vopen -a "Glass Lens"` by name or id;
  `vopen -l` lists what is installed.
- Double-clicking a bundle in Files starts it instead of opening the folder.
- A Dock entry runs `vopen` with the bundle's path (`/etc/vos/dock.conf`).

vLang programs read bundles with the `bundle` module (`user/display/bundle.vl`): `load(path)`,
`scan()`, and `launch(bundle, args)`.

The first system bundle is Glass Lens (`/Applications/Lens.app`). Later: icons drawn from `icon` in
the Dock and in Files, and an installer that shares identical files between bundles by reflink once
the file system has block reference counts (Phase 27).
