# Claw caption overlay

Build on Linux with a C compiler, pkg-config, wayland-scanner, wayland-protocols, Cairo, Pango and GLib.

```sh
make
```

Start `claw-caption-overlay` in the desktop Wayland session and keep its standard input open. Send one UTF-8 caption per line. A blank line clears the overlay. Closing standard input exits the process.

The overlay wraps long captions to two lines and paints white text with a black outline. It uses a compositor-selected output and receives no keyboard, pointer or touch input.

`check-headless.sh` exercises the executable in a separate Labwc session on the Claw. It needs `wlr-randr`, `foot`, `wtype` and the existing app runtime for `grim` and Python. Set `CAPTION_FIXTURE_SIZE=1920x1080` to test a 1080p output. Set `CAPTION_FIXTURE_BACKGROUND=efe3c0` to check contrast over a bright background.
