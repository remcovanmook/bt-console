# bt-console

A login console over Bluetooth for small Linux boxes: single-board computers, routers and other headless ARM devices that have Bluetooth but no easy serial console. Pair your laptop once; after that you get a `login:` prompt over Bluetooth, even when the network is down.

```
laptop$ btconsole AA:BB:CC:DD:EE:FF
[btconsole] connected to AA:BB:CC:DD:EE:FF channel 22; ~. to quit

nanopi login:
```

**What's here:**
- **`btconsole serve`** (Linux, C): the server. It accepts RFCOMM connections and runs a getty on a pseudo-terminal for each one.
- **`btconsole <address>`** (Linux, C): a client.
- **`macos/`:** the same client for macOS, in Swift.
- **`bt-pair-window`:** pairs a headless box with your laptop.

## Why not `rfcomm watch … getty`?

The usual recipe is BlueZ's `rfcomm watch hci0 1 getty rfcomm0 115200`. It has two problems:

1. **It burns a CPU core.** While a session is open, `rfcomm` waits for the getty in a `ppoll()` loop with a 200 ns timeout. On a NanoPi R76S that measured 31 % of a core and about 14,000 context switches a second, for as long as anyone is logged in.
2. **The connection drops as soon as you type a user name.** `login` calls `vhangup()` on its terminal, and on the kernel's RFCOMM tty a hangup closes the Bluetooth link.

`btconsole` doesn't use the RFCOMM tty at all. It accepts RFCOMM sockets itself, gives each session its own pty, and relays between the two in a blocking `poll()`. Measured on the same boxes, it uses no CPU time and makes no context switches while a session waits at a prompt.

It also:
- runs several sessions at once (default 4)
- keeps the adapter connectable, which BlueZ doesn't
- publishes a Serial Port SDP record, which macOS needs
- doesn't need `CONFIG_BT_RFCOMM_TTY`

`rfcomm` is deprecated in BlueZ anyway. [DESIGN.md](DESIGN.md) has the details.

## Requirements

- **Kernel:** `CONFIG_BT`, `CONFIG_BT_BREDR`, `CONFIG_BT_RFCOMM`, and the driver for your controller (`CONFIG_BT_HCIBTUSB` for USB dongles, `CONFIG_BT_HCIUART_*` for on-board UART chips). Classic Bluetooth (BR/EDR) is required; BLE-only controllers can't do RFCOMM.
- **BlueZ** (`bluetoothd`, `bluetoothctl`) and **libbluetooth** (`libbluetooth-dev` on Debian/Ubuntu, `bluez-libs-devel` on Fedora) to build.
- **systemd** for the unit; `btconsole serve` itself doesn't need it.
- **`agetty`** (util-linux) for the default session command.

## Server setup

On the box that should get a console, as root:

```bash
apt install build-essential libbluetooth-dev bluez
make
make install install-sdp
systemctl daemon-reload
systemctl restart bluetooth
systemctl enable --now btconsole
```

**What gets installed:**
- **`/usr/local/bin/btconsole`**
- **`/usr/local/sbin/bt-pair-window`**
- **`btconsole.service`:** started with `bluetooth.target`.
- **A `bluetooth.service` drop-in** that runs `bluetoothd --compat`, so `btconsole` can publish its SDP record. Skip `install-sdp` if you only use Linux clients. The drop-in assumes `bluetoothd` is in `/usr/libexec/bluetooth/`; on Arch it's `/usr/lib/bluetooth/`.

**Options** go in `/etc/default/btconsole`, for example `BTCONSOLE_OPTS="--channel 3 --adapter hci1"`. See `btconsole --help`.

**Building elsewhere:** the binary only links `libbluetooth.so.3`, so a build from one board runs on another with the same distribution and architecture.

**Check it:** `journalctl -u btconsole` should show:

```
SDP: Serial Port record published for channel 22
btconsole: listening on RFCOMM channel 22
hci0: connectable
```

## Pairing

The console only accepts **paired** devices: links must be encrypted (`--insecure` turns this off). Headless boxes have no screen to confirm a pairing code on. So, on the box:

```bash
bt-pair-window 120
```

1. **The box becomes discoverable and pairable** for up to 120 seconds.
2. **It accepts the first device that pairs** and trusts it.
3. **It closes the window again.**

Meanwhile, pair from the laptop:
- **macOS:** System Settings → Bluetooth → the box's name under Nearby Devices → Connect.
- **Linux:** `bluetoothctl`, then `scan on`, `pair <address>`, `trust <address>`.

While the window is open, any device in range can pair, so keep it short. The box's address is in `bluetoothctl show`.

## Clients

**Linux:** build it with `make` on the laptop, or use the box's build.

```bash
btconsole AA:BB:CC:DD:EE:FF        # channel 22 by default; "~." at the start of a line quits
```

It runs as a normal user. `rfcomm connect hci0 AA:BB:CC:DD:EE:FF 22` with `screen /dev/rfcomm0` works too.

**macOS:** `/dev/cu.<name>` doesn't work on macOS 26: the port opens but no channel is ever set up. Use the native client:

```bash
cd macos && make
./btconsole AA:BB:CC:DD:EE:FF          # or AA-BB-CC-DD-EE-FF
./btconsole --probe AA:BB:CC:DD:EE:FF  # print the prompt and exit
```

macOS asks once per terminal app for Bluetooth access. `BTCONSOLE_DEBUG=1` traces the SDP query and channel open. The header of [`macos/btconsole.swift`](macos/btconsole.swift) lists what macOS 26 needs for an RFCOMM open to work.

**Others:** anything that speaks the Serial Port Profile should work: Android serial-terminal apps, or a Windows Bluetooth COM port. These are untested.

**Window size:** sessions start at 80×24. Run `stty rows N cols M`, or `resize` from xterm, after logging in.

## Beyond a getty

`btconsole serve -- <command>` runs any command per session, with the pty as its terminal; `{pty}` becomes the pty's name. For example:

```bash
# a Bluetooth-to-UART bridge for another device's serial console
btconsole serve --channel 23 --no-sdp -- /usr/bin/picocom -b 115200 /dev/ttyUSB0
```

## Tested

**Servers:**

| Board | Bluetooth | OS / kernel |
|---|---|---|
| FriendlyELEC NanoPi R76S (RK3576) | on-board Realtek, UART (`hci_uart_h5`) | Debian 13, vendor 6.1 |
| Banana Pi BPI-R4 (MT7988A) | RTL8851BU USB stick (`btusb`; needs `usb-modeswitch` to leave its "driver CD" mode) | Debian 13, 6.18 |

**Clients:**
- Ubuntu 24.04 (BlueZ 5.72, Intel controller)
- macOS 26.6

**Checks** on both servers, from both clients:
- the login prompt
- user name → `Password:` → `Login incorrect` → `login:`, with the link up throughout
- several sessions at once
- cleanup after a disconnect

## Licence

GPL-2.0-or-later, like BlueZ, whose `rfcomm.c` and `sdptool.c` the socket and SDP code follow. See [LICENSE](LICENSE).
