# hintbox — Vimium-style letter hints over any Wayland desktop

Press a keybind → letter hints overlay the screen → type the two letters of
your target → the pointer warps there and clicks. Esc cancels.

A minimal, single-binary, daemon-free pointer-hint tool for Hyprland (and
other layer-shell compositors).

## Why

Existing tools (warpd) break on Hyprland 0.56: hint mode spins at 100% CPU
and never renders. The root causes, found by reading warpd's Wayland backend:

1. **Missing frame event.** The `zwlr_virtual_pointer` protocol buffers
   motion events until a `frame` event is sent. warpd's pointer-discovery
   loop sends `motion` without `frame`, so Hyprland (correctly, per spec)
   never processes the motion → no `pointer_enter` → warpd spins forever.
2. **No protocol-error handling.** After a Wayland protocol error the display
   fd stays readable but every dispatch fails instantly. warpd's dispatch
   loops never check `wl_display_get_error()`, so any protocol failure
   becomes a 100% CPU spin instead of a clean exit.

hintbox is a clean-room implementation that gets both right from the start:

- every virtual-pointer `motion`/`button` is paired with a `frame`
- every dispatch checks the display error and exits cleanly instead of spinning

## Requirements

- A layer-shell compositor (Hyprland, Sway, river, …)
- `zwlr_virtual_pointer_manager_v1` (Hyprland ships it; ydotoold uses it too)
- wayland, libxkbcommon, cairo

## Build

```sh
make
```

## Usage

Run it (bind this in your compositor config):

```sh
hintbox
```

Hyprland keybind example (`~/.config/hypr/custom/keybinds.lua`):

```lua
hl.bind("SUPER + ALT + Z", hl.dsp.exec_cmd("hintbox"), {description = "Hints: letter hints over screen"})
```

- Type the **two letters** shown on the hint covering your target → the
  pointer warps there and left-clicks.
- **Esc** cancels.
- Wrong first letter? Keep typing — a no-match resets the buffer.

## How it works (single file, ~400 lines)

1. Binds `zwlr_layer_shell_v1`, `zwlr_virtual_pointer_manager_v1`, `wl_seat`,
   `wl_shm`, `xdg_output` from the registry.
2. Reads logical output geometry from `xdg_output`.
3. Renders a grid of two-letter hint badges (cairo → wl_shm buffer →
   fullscreen overlay layer surface).
4. Grabs the keyboard with an invisible 1×1 overlay surface with
   `keyboard_interactivity = exclusive`.
5. On a matching two-letter sequence: warps the virtual pointer to the
   hint's center (motion **with frame**), waits ~50 ms for the compositor to
   land it, then sends a down/up click pair (each with frame).
6. Esc or click exits; surfaces torn down; clean exit on any protocol error.

## Layout

```
protocols/          upstream wlr-protocols XMLs (layer-shell, virtual-pointer)
src/*.h, *-proto.c  wayland-scanner generated protocol code
src/hintbox.c       everything else
hintbox-focused-pids  helper: prints focused window pid/class/geometry (hyprctl);
                      looked up next to the binary, or on $PATH
```

## Limitations (v1)

- First output only (single-monitor; multi-monitor is straightforward to add)
- Spatial hints (screen grid), not element-anchored — nothing on Wayland
  exposes other apps' widget trees
- Left click only; two-pass narrowing (like warpd's `--hint2`) not yet

## License

MIT
