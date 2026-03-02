# bluetu

Minimal Bluetooth TUI for Arch Linux, built in C.

## Build

Requirements:
- BlueZ + systemd (libsystemd provides sd-bus)
- ncurses

Build:

```sh
make
```

Run:

```sh
./bluetu
```

## Keys

- Up/Down: move
- Tab: switch section
- Enter: connect/disconnect
- s: start/stop discovery
- p: power on/off
- u: show unnamed devices
- q: quit
