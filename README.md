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
- `wayland-client`, `libxkbcommon`, and Cairo development files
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

## Usage

Run `hintbox`, or bind it in your Hyprland config. For example, with the Lua
configuration helpers used by this setup:

```lua
hl.bind("SUPER + ALT + Z", hl.dsp.exec_cmd("hintbox"), {description = "Hints: accessible controls"})
```

Type the two letters on a badge to activate its control. If its AT-SPI action
is unavailable or fails, hintbox moves the virtual pointer to the control and
clicks. Press Esc to cancel. A control that is not exposed through AT-SPI will
not receive a badge.

`hintbox-focused-pids` is a helper used to find the focused Hyprland window.
Keep it next to the executable or put it on `PATH`; it uses `hyprctl`.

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
Drew DeVault's permissive license terms. The other three protocol XML files
contain MIT license terms. Those notices are included in each XML file and
apply to those protocol files (and generated protocol code derived from them).
