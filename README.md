![Windows](screenshot-win.png)

## Linux framebuffer (fbdev)

Software-rendered backend for GPU-less Linux boards (e.g. i.MX8). Draws directly into the
framebuffer (`/dev/fb0`) and reads keyboards/gamepads via evdev (`/dev/input/event*`).
No X11/Wayland/SDL needed.

```sh
make -C linux                               # native build
make -C linux CC=aarch64-linux-gnu-gcc      # cross build (or use your Yocto SDK's $CC)
```

Run it from a text console (not under a desktop session), as root or as a user in the
`video` and `input` groups:

```sh
./linux/assteroids -d           # -d prints the detected render mode and debug log
```

Options: `-f <device>` framebuffer device (default `$FRAMEBUFFER` or `/dev/fb0`),
`-1` force single-buffer mode, `-o <file.ppm> [-n frames]` offscreen test render, `-h` help.

Rendering uses page flipping when the driver supports it: the game draws straight into the
invisible page of video memory and pans to it with `FBIOPAN_DISPLAY`. If the driver does not
allow two pages, it falls back to a RAM back buffer copied to the screen each frame.
On DRM-based kernels (fbdev emulation) two pages are only available when the fbdev buffer is
over-allocated, e.g. `CONFIG_DRM_FBDEV_OVERALLOC=200` or the `drm_kms_helper.drm_fbdev_overalloc=200`
boot parameter (the parameter's module name varies between kernel versions).

Controls: keyboard arrows/WASD, Space fire, Enter restart, R new level, Esc quit;
gamepad A/Cross thrust, R2/B fire, D-pad/left stick rotate, Start restart, Start+Select quit.
