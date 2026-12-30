# hyprSwitch

A keyboard window switcher for Hyprland. Press a hotkey, get a centered popup (launcher style, drawn by the compositor, not a window) with a grid of every open window
(including ones on other workspaces and special workspaces), type the start of an app name
to narrow it down. When one window is left it is focused and the grid closes.

- `c` shows chromium and google-chrome; `ch` still both; `chromi` focuses chromium.
- `wh` focuses WhatsApp (also works for Chrome PWAs: the name is taken from the class).
- Each card shows the app icon (from its `.desktop` entry and your icon themes) and the first letter of its name big and in the accent colour: that is the key to press. `google-chrome` is shown as `chrome`.
- Backspace removes a letter, Esc or a click cancels.
- Enter opens the highlighted card (the first one at first). Tab, Shift+Tab and the arrow keys move the highlight.
- Several windows of the same app (two kitty windows): they all stay in the grid and get number badges.
  Press `1` to `9` to open that card, or move the highlight and press Enter. Cards are in screen order (floating windows last).
- A key that would match nothing is ignored.
- Matching uses the start of each word in the app's class name. Window titles are only
  consulted when nothing matches by class.

## Workspaces and the mouse

- The popup has the hyprSwitch wordmark on top, then the search field, then one row per workspace with that workspace's windows as a grid of cards. Typing hides rows with no match.
- Special workspaces appear as "Hidden · name" rows; focusing a window there reveals it.
- Hover a card to select it (same as the arrow keys), click to open it.
- Each card has a `×` button that closes its window.
- Each row mirrors the workspace: cards go left to right like the windows do, and windows sharing a column are stacked top over bottom.
- Drag a card onto the middle of another to stack the two top-bottom (upper half: above it, lower half: below it).
- Drag to the side of a card or the gap between cards: a vertical accent bar shows where the window goes.
  Rearranging needs the `scrolling` layout; in other layouts, and for floating windows, dragging only changes workspace.
- Drag a card onto another workspace's header or empty space to move the window there. Click a row header to switch to that workspace.
- `+ New workspace` adds an empty row (next free number). Drop a window on it or click its header and Hyprland creates the workspace.
- Clicking outside the panel dismisses it, as does Esc.

Scripting helpers: `hl.plugin.hyprswitch.newworkspace()`, `.moveselected("2")`, `.cards()`, `.drag(n, x, y)`, `.drop()`.

Windows on special workspaces are listed as "hidden (special:name)" and focusing them reveals them.
Hyprland has no real minimize state, so this is what "minimized" means here.

Inspired by [zakk4223/hyprland-easymotion](https://github.com/zakk4223/hyprland-easymotion);
the code is new and written for the Hyprland 0.57 plugin API.

## Install

```sh
sudo pacman -S librsvg   # icon rendering (usually already installed)
hyprpm update
hyprpm add /path/to/hyprSwitch      # or a git URL
hyprpm enable hyprSwitch
```

## Bind it (Lua config)

```lua
hl.bind("SUPER + Z", function() hl.plugin.hyprswitch.toggle() end)
```

`hl.plugin.hyprswitch.type("wh")`, `.move("next")` and `.confirm()` act like the keys, handy for scripting and tests.
With a hyprlang config the dispatcher is `hyprswitch`: `bind = SUPER, Z, hyprswitch`.

## Look

Colours (the Shizuku palette from the dotfiles), font, rounding and spacing are constants at the top of `main.cpp`; edit and rebuild.

## Develop

```sh
make test   # unit tests for the matching logic (no Hyprland needed)
make all    # build against the headers pkg-config finds
```
