# Keyboard shortcuts

Ctrl is the main modifier, as on Linux and Windows. QEMU's window on a Mac keeps the Command key
for macOS and its own menus, so Command shortcuts would never reach vOS.

In a terminal, Ctrl with a letter belongs to the programs running in it (Ctrl+C, Ctrl+W and the
rest), so the terminal's own shortcuts add Shift: Ctrl+Shift+C copies, Ctrl+Shift+W closes.

## Everywhere

The window server takes these before the focused window sees the key
(`vdisplay.vl`, `shortcut`). None of them act on the login screen.

| Keys | What they do |
|------|--------------|
| Ctrl+W | Close the window (Ctrl+Shift+W in a terminal) |
| Ctrl+Q | Quit the program: close all its windows (Ctrl+Shift+Q in a terminal) |
| Ctrl+M | Minimize the window into the Dock (Ctrl+Shift+M in a terminal) |
| Ctrl+H | Hide the program: minimize all its windows (Ctrl+Shift+H in a terminal) |
| Alt+Tab, Alt+Shift+Tab | The window switcher; letting go of Alt picks the window |
| Alt+\`, Alt+Shift+\` | The program's next window, or its previous one |
| Alt+F4 | Close the window |
| F4 | Open or close the Launchpad |
| Ctrl+Alt+L | Lock the screen |
| Esc | Close the open menu, or cancel a drag |

F4 and Ctrl+Alt+L are passed to the shell as `SHORTCUT` events
([display-protocol.md](display-protocol.md)). The shell does what they ask.

## Text fields

Visor's text fields (`visor/kit.vl`, `TextField`) support these keys:

| Keys | What they do |
|------|--------------|
| Ctrl+A | Select all |
| Ctrl+C, Ctrl+X, Ctrl+V | Copy, cut, paste (a password field copies nothing) |
| Ctrl+Z | Undo; a run of typed characters is undone in one step |

## In programs

A program's own shortcuts are in its menus. The menu bar shows them to the right of each item
(the fourth field of `WINDOW_SET_MENUS`). Programs name them with `Ctrl+` and keep to the usual
ones:

| Keys | Usual meaning |
|------|---------------|
| Ctrl+N | New |
| Ctrl+O | Open |
| Ctrl+S | Save |
| Ctrl+F | Find |
| Ctrl+, | Settings |
| Ctrl+1, Ctrl+2, … | The views of a window, in order |

Files also has Ctrl+Backspace, which moves the selected item to the Trash ([trash.md](trash.md)).
