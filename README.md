# hintbox — accessible-control hints for Wayland

Press a keybind to show letter badges over accessible controls in the focused
window. Type a badge's two letters to activate that control. hintbox uses the
application's AT-SPI accessibility action when available, with a virtual
pointer click as a fallback. Esc cancels.

hintbox is a small native Wayland client for Hyprland. It uses the accessibility
tree exposed by applications, so it can target buttons, links, tabs, and other
controls that implement AT-SPI. It does not inspect arbitrary pixels or expose
elements that an application does not make accessible.

## Requirements

- Hyprland, with `hyprctl` available for focused-window information
- Wayland compositor protocols: layer shell, virtual pointer, and xdg-output
- `make`, a C compiler, `pkg-config`, `wayland-scanner`, and Python 3
- `wayland-client` and Cairo development files
- AT-SPI, GLib, and GIO development files (`atspi-2`, `glib-2.0`, `gio-2.0` pkg-config modules)
- A running session D-Bus and application accessibility bridges that expose controls

On Hyprland, hintbox enables the AT-SPI bus accessibility switches when it
starts. Applications still need to expose an accessibility tree; support and
available actions vary by application.

The build uses standard Linux Wayland and AT-SPI libraries and should be
portable to other Linux distributions that provide the listed dependencies. It
has only been tested on Arch Linux. Runtime integration currently targets
Hyprland: hintbox uses `hyprctl` to identify the focused window and requires a
compositor that provides the layer-shell and virtual-pointer protocols.

## Build

Install the development packages above, then run:

```sh
make
```

The Makefile generates Wayland protocol client files from the XML files in
`protocols/`. The generated files and compiled `hintbox` executable are ignored
by Git.

To build and install both executables under `~/.local/bin`, run:

```sh
bash ./install.sh
```

Set `PREFIX` to choose another installation prefix; for example,
`sudo env PREFIX=/usr/local ./install.sh` installs under `/usr/local/bin`. The
script checks for the required tools and development libraries, builds the
program, and installs `hintbox` beside `hintbox-focused-pids`. It does not
install system packages.

### Install or update from `main`

The original Arch `PKGBUILD` is pinned to older code and does not ship the
new pointer modes. For the latest source, install the build dependencies
above, then run these commands as your normal user:

```sh
git clone --branch main --single-branch https://github.com/Tiyea/hintbox.git
cd hintbox
bash ./install.sh
~/.local/bin/hintbox --help
```

In an existing clone of `main`, run `git pull --ff-only origin main` and
rerun `bash ./install.sh`. The two executables are replaced together; your
Hyprland config is not edited. Check for `--pointer` and `--hint-move` in
the help output before setting up the shortcuts.

## Quick start

Pick a mode; no shortcuts are installed automatically.

| Example shortcut | Command | What it does |
| --- | --- | --- |
| Super+H | `hintbox` | Show two-letter badges in the focused app. Type a badge to activate its control. |
| Super+Shift+H | `hintbox --pointer` | Steer the cursor from its current position; no accessibility tree needed. |
| Super+Alt+H | `hintbox --hint-move` | Type a badge to move there **without clicking**, then steer or click yourself. |

Super is the Meta/Windows key. Try the commands as your normal user. If
`hintbox` is not found, use the installed executable’s full path. Keep
`hintbox-focused-pids` beside it or on `PATH`.

### Set up shortcuts in Hyprland (Lua)

1. Open the Lua keybind file already loaded by Hyprland (usually
   `~/.config/hypr/hyprland.lua` or a file it loads). Check `hyprctl binds`
   first. Keep an existing Hintbox bind and only add the two new ones; if
   these combinations are taken, pick unused ones.
2. Paste the bindings below. The example uses `hintbox` on Hyprland’s
   `PATH`. For a default local install, replace it with your full path,
   such as `/home/YOUR_USER/.local/bin/hintbox`.

```lua
local hintbox = "hintbox"
hl.bind("SUPER + H", hl.dsp.exec_cmd(hintbox), { description = "Hintbox: activate a hint" })
hl.bind("SUPER + SHIFT + H", hl.dsp.exec_cmd(hintbox .. " --pointer"), { release = true, description = "Hintbox: keyboard pointer" })
hl.bind("SUPER + ALT + H", hl.dsp.exec_cmd(hintbox .. " --hint-move"), { release = true, description = "Hintbox: move to a hint" })
```

3. Run `hyprctl reload`, then `hyprctl configerrors`. In an app with
   accessible buttons, try Super+H first. Try the pointer in a terminal
   or text editor. Press Esc to exit without clicking.

See the [Hyprland bind reference](https://wiki.hypr.land/configuring/core/binds/)
for other keyboard combinations.

### Pointer controls

| Pointer-mode key | Action |
| --- | --- |
| Arrows or physical H/J/K/L | Tap to nudge, hold to move faster |
| Shift + movement | Fine movement, useful for small targets |
| Space or Enter | Left click |
| Comma / period | Middle / right click |
| Page Up / Page Down (or physical Y / E) | Tap for one wheel notch up / down; hold for smooth scrolling; release to stop |
| V | Hold left button for drag; V again to drop (for terminal text, use your normal copy command afterward) |
| Esc | Exit and release any held button |

`--pointer` starts from the current cursor and still works in apps that have
no accessibility tree. `--hint-move` picks a two-letter hint, moves the pointer
there without clicking, then uses the same keys. Keyboard bindings use physical
positions so arrows still work on layouts without Latin letters. Tabs, apps,
or hint labels do not receive movement keys while pointer mode is active.
Held scrolling uses small continuous scroll distances, not repeated mouse
wheel clicks or keyboard auto-repeat. Holding both directions pauses scrolling.

Hintbox uses your existing session access to the keyboard device. It never
needs to run as root. On Hyprland the pointer modes require the compositor's
lock-notification protocol, so they don't grab input over a locked session.
Release shortcut modifiers before steering. The keyboard grab also ends on
disconnect, session lock, termination, or 60 seconds with no new key press.
Escape releases a held drag at the current location; that is a drop, not undo.
Ordinary runs don't write key or control names to a log.

### Troubleshooting

- **Shortcut does nothing:** Run `~/.local/bin/hintbox --help` (or use your
  custom install path). If it works in a terminal, use that full path in
  your bind, then check `hyprctl configerrors` and `hyprctl binds`.
- **No letter badges:** Focus a window with accessible buttons, like a
  browser. Terminals and canvas-based apps may expose no controls. Use
  `hintbox --pointer` to steer without badges.
- **Pointer mode won’t start:** Run the command from a terminal in your
  Hyprland session to see the error. Check that Hyprland provides the
  lock-notification protocol and that your session can read its keyboard
  device. Don’t run Hintbox with `sudo`.

### Test or package without installing

Run `make check` for offline C state-machine and window-selection tests
(Linux headers, C compiler, Python 3; no compositor or AT-SPI required).
Run `make` for a native build. For a live smoke test, use a throwaway window
or page: verify hints are still focused-window only; use a wrong second letter
and Backspace; check a working app menu and a canvas/terminal lacking hints;
verify clicks, a single scroll notch on tap and smooth scrolling only while
held; start a drag and press Escape; open two
modes at once; and confirm the keyboard returns after locking. On more than
one output, verify the existing first-output-only hint limitation separately
from the free pointer. Check both English and Persian keyboard layouts.

The checked-in release `PKGBUILD` intentionally fetches a pinned historical
GitHub release. To build this exact working tree instead, stage a separate
local recipe and source archive, then run `makepkg` without `-i`:

```sh
bash packaging/make-local-package.sh /tmp/hintbox-local-build
cd /tmp/hintbox-local-build
makepkg
```

The destination must not exist yet. Staging is offline, excludes build
artifacts and untracked files, and checksums the exact archived sources.
The local package conflicts with the regular package so installing both cannot
overwrite one another. Running the commands above does not install either.

## Limitations

- Uses the first output only; multi-monitor support is not implemented.
- Finds accessible controls, not arbitrary visual targets. Applications with
  incomplete accessibility support may expose few or no hints.
- At most 256 controls are collected in one run.
- Pointer fallback performs a left click.

## License

The hintbox source code and helper script are licensed under the MIT License;
see [LICENSE](LICENSE).

The XML files in `protocols/` are redistributed with their upstream copyright
notices and license terms intact. `wlr-layer-shell-unstable-v1.xml` contains
Drew DeVault's permissive license terms. The other three original protocol XML files contain MIT license terms.
The Hyprland lock-notify XML is BSD-3-Clause, with its notice in the XML. Those notices are included in each XML file and
apply to those protocol files (and generated protocol code derived from them).
