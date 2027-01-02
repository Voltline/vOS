# The Trash

What the user throws away goes into `~/.Trash` first. It stays there until the Trash is emptied,
and until then it can be put back.

## Putting things in

| From | How |
|------|-----|
| Files | Move to Trash in an item's context menu, or Ctrl+Backspace |
| The Dock | A file or bundle dragged onto the Trash, the Dock's last icon |
| The Launchpad | Move to Trash in an app's context menu (bundles in the home folder only), or the app dragged onto the Dock's Trash |
| A shell | `vtrash FILE...` |

An item keeps its name in the Trash. When that name is taken, it gets " 2", " 3" and so on,
before any extension (`notes 2.txt`, `Lens 2.app`). `~/.Trash/.origins` records where each item
came from, one line per item: its name, a tab, and the path it had. An item moved from another
filesystem (such as `/tmp`) is copied, then removed.

## Taking things out

- **Put Back.** In Files, right-click an item while showing the Trash and choose Put Back, or run
  `vtrash --put-back NAME`. The item returns to the folder it came from. If something has taken
  its name there, it returns under a free name. It cannot go back if that folder is gone.
- **Empty Trash.** This removes everything in the Trash for good. It always asks first:
  - The Dock's Trash menu shows an alert; Return chooses Empty Trash and Escape cancels.
  - Files, when the Trash is shown, asks in a second menu where its context menu was.
  - `vtrash --empty` asks nothing.

The Dock's Trash looks full while anything is in it. The shell looks at the folder every two
seconds, and right after a drop or an emptying.

`vtrash --list` prints what is in the Trash, with where each item came from.

## For programs

vLang programs use the `trash` module (`user/display/trash.vl`):

| Function | What it does |
|----------|--------------|
| `put(home, path)` | Moves the item in; returns its name there |
| `put_back(home, name)` | Returns the item; returns the path it went back to |
| `empty(home)` | Removes everything in the Trash |
| `items(home)` | The names in the Trash |
| `origin(home, name)` | The path an item came from |
| `is_empty(home)` | Whether the Trash is empty |
| `dir(home)` | The Trash folder |
