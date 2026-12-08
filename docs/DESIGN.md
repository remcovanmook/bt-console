# Design notes

## Why not BlueZ's `rfcomm`

The usual recipe for a Bluetooth console is `rfcomm watch hci0 1 getty rfcomm0 115200`: `rfcomm` listens, and for each connection runs a getty on the kernel's `/dev/rfcommN` tty. It has three problems.

**It's abandoned.** BlueZ builds `rfcomm` only with `--enable-deprecated`, together with `hciconfig`, `hcitool` and `sdptool`. Its last change to what it does was in 2012–2013. Since then `tools/rfcomm.c` has only had build fixes, licence headers, renamed parameters, a handle-leak fix (2022) and signal handling after `fork()` (2024). The busy loop below is still there. The kernel's RFCOMM tty layer it depends on (`CONFIG_BT_RFCOMM_TTY`) is a separate kernel option, which btconsole doesn't need.

**It burns a CPU core.** `rfcomm` starts the command from `run_cmdline()`. While it runs, it waits like this:

```c
while (1) {
	child = waitpid(-1, &status, WNOHANG);
	...
	ts.tv_sec  = 0;
	ts.tv_nsec = 200;
	if (ppoll(p, 1, &ts, sigs) || __io_canceled) {
```

It has to poll for the child, because it sets `SIGCHLD` to `SIG_IGN`, so nothing wakes `ppoll()` when the getty exits. With a 200 ns timeout that's a busy loop.

Measured on a NanoPi R76S with a session open and idle, over 10 s:

| | CPU time | context switches |
|---|---|---|
| stock `rfcomm watch` | 3.09 s | 143,378 |
| `btconsole serve` | 0 | 0 |

**It doesn't work with getty and login.** A getty expects a terminal it can hang up and reopen; `/dev/rfcommN` is the Bluetooth link itself. util-linux `login` calls `vhangup()` on its terminal at startup, to drop other processes' access to it. On `/dev/rfcommN` the hangup shuts the tty port down, and `rfcomm_dev_shutdown()` closes the RFCOMM DLC. The client sees the connection close right after it sends the user name. Nothing reaches PAM, so nothing is logged. `agetty` itself doesn't hang up the terminal unless asked to, which is why the prompt appears and only the login fails.

## How `btconsole serve` works

```
 RFCOMM socket ──accept──▶ session process ──pty master/slave──▶ agetty → login → shell
 (one listener)            (one per client: poll() relay)
```

**Main process:**
- **Listening socket:** binds an RFCOMM socket on the channel, with `BT_SECURITY_MEDIUM`, which requires an encrypted link. It waits in `poll()` on that socket, a `signalfd` (`SIGCHLD`, `SIGTERM`, …) and the mgmt socket.
- **Connections:** each accepted connection is checked for a bond (see Security below). If it passes, it gets a forked **session process**, up to `--max-sessions`.
- **Ping:** the session process first reads the client's first bytes, for up to 300 ms. Every client sends a CR as soon as it connects, so that costs a session nothing. If the bytes are the ping marker (`ESC ] btconsole;ping BEL`), it consumes them, answers one line, `btconsole-pong host=… version=… uptime=… sessions=…`, and closes, without starting a login. To a device that hasn't entered the enrolment passkey yet it gives only `host=… enrolled=no`. Bytes that aren't a ping go to the session as its first input. After the pong the server waits up to 2 s for the client to hang up: on macOS a close can overtake the data. Reads are non-blocking, because after a quick hang-up RFCOMM can report POLLHUP with nothing to read and no EOF, and a blocking read() then hangs. The client falls back to an SDP query (L2CAP PSM 1, no root needed) to tell "box there, console not answering" from "nothing there".
- **macOS first connection:** on a first connection to a box macOS may run the client's SDP query on the wire and never call it back, apparently merged with its own lookup of the new device. The Mac client watches the device instead: when its service records are updated it carries on, and if the link has been up 1.5 s with no answer it asks again. The RFCOMM open is retried only after an outright failure or a dropped link, never on a timer: a retry while the first open was still being set up left a channel that carried nothing.
- **Connectable:** it sets the adapter connectable through the kernel's management API (`MGMT_OP_SET_CONNECTABLE` on `HCI_CHANNEL_CONTROL`). `bluetoothd` doesn't keep page scan on, and without it the box answers "Host is down" even to paired devices. It also watches `MGMT_EV_NEW_SETTINGS` and `MGMT_EV_INDEX_ADDED`, and turns connectable back on when it drops, after a power cycle or a dongle replug. When the kernel answers "busy" (`MGMT_STATUS_BUSY`, typically bluetoothd's own changes right after a power-on or replug), it tries again a second later, up to 10 times.
- **Which adapters:** by default every adapter: the ones listed at startup (`MGMT_OP_READ_INDEX_LIST`) and any added later, so a USB dongle can be plugged in, pulled and replugged, under whatever `hciN` it gets. With no adapter at all it waits for one. `--adapter hciN` limits connectable to that index. `--adapter ADDRESS` limits it to that adapter, matched by address (`HCIGETDEVINFO`) whichever index it gets, and binds the RFCOMM listener to that address, so connections to other adapters aren't accepted.
- **SDP record:** it registers a Serial Port record for its channel through the local SDP server (`/run/sdp`, which `bluetoothd --compat` provides). The record lives as long as that connection, so it goes away when `btconsole` stops. macOS needs it; Linux clients connect by channel number.
- **Nobody there:** a connection that sends no key within `--first-input-timeout` of connecting (default 30 s) is dropped without a warning: no one is reading it. The client's wake-up CR and its replies to the terminal-size query don't count as keys. This is much shorter than login's own 60 s timeout, and it also covers a client that connects and never answers the prompt.
- **Idle logout:** with `--idle-timeout` (seconds, or `15m`, `1h`), a session that has had no input from the client for that long is hung up, like a closed link. A minute before, it prints a warning on the terminal; any key resets the timer. It counts input, not output, so a forgotten `top` or `tail -f` doesn't keep a logged-in console open. Off by default.
- **Stopping:** on `SIGTERM` it sends `SIGTERM` to each session process it started, which hangs up its command, and exits. Only those: under runit the server shares its process group with its `runsv`, so signalling the group would take the supervisor down too.

**Session process:**
- **The pty:** it opens a pty with a default 80×24 size, and forks the command. The default is the first one installed of `agetty --noissue {pty} 115200 xterm-256color`, OpenWrt's `/usr/libexec/login.sh` (a login or a root shell, as its `ttylogin` setting says for the serial console), busybox `getty -i 115200 {pty} xterm-256color` and `/bin/login`, chosen at startup and logged. The command gets the pty as its controlling terminal and stdio, in a new session, with `TERM=xterm-256color` unless set.
- **The wake-up CR:** the clients send a CR on connecting, to wake a getty that's already waiting (`rfcomm watch`, a serial getty). Here the command has only just started, and a CR as the session's first input byte is dropped: a getty flushes its input anyway, but `login` would take it as an empty user name (a `Password:` prompt and a failed login in the log), a shell would print a second prompt, and the passkey prompt would ask twice.
- **The relay:** it relays bytes between the socket and the pty master in a blocking `poll()`.
- **Holding the slave:** it keeps its own descriptor to the pty slave, so the master doesn't report a hangup while nobody else has the slave open. `login`'s `vhangup()` hangs that descriptor up too; when the master then reports a hangup, the session process reopens the slave. The Bluetooth link never sees the hangup.
- **When the command exits** (logout): it sends any remaining output and closes the connection.
- **When the link drops:** it sends `SIGHUP` to the command's session.

**Security:**
- **Encryption isn't proof of pairing.** With no pairing agent registered, `bluetoothd` sets the adapter's IO capability to NoInputNoOutput. The kernel then auto-accepts "just works" pairing that doesn't bond, from any device, even when the adapter isn't pairable. The result is an encrypted link with a throwaway key. `BT_SECURITY_MEDIUM` is satisfied by that link, so on its own it doesn't keep unknown devices out. (`rfcomm watch` uses no security level at all.)
- **Bonded devices only:** after `accept()`, `btconsole` looks for a stored link key in `bluetoothd`'s state, `/var/lib/bluetooth/<adapter>/<peer>/info` (`[LinkKey]`). Without one it closes the connection before any session starts. The check reads `bluetoothd`'s files rather than asking it over D-Bus, so `btconsole serve` doesn't need D-Bus.
- **Then a login:** the getty still asks for a user name and password.

## Pairing mode (`btconsole pairing`)

A headless box has no display or keyboard, so it can't do passkey or numeric-comparison pairing; only "just works" is possible. `btconsole pairing` limits *when* that can happen:

- **The agent:** an `org.bluez.Agent1` on the system bus (sd-bus), registered with `bluetoothd` as the default agent only while pairing mode is open.
  - **Accepts** `RequestConfirmation` and `RequestAuthorization` while open, and only from `bluetoothd`'s unique bus name.
  - **Refuses** legacy PIN and passkey entry.
  - **Refuses** `AuthorizeService`, i.e. untrusted devices using other profiles.
- **Opening:** it sets the adapter's `Pairable` and `Discoverable` properties with matching timeouts. The adapters are looked up when the window opens (`GetManagedObjects`), not at startup, so a replugged or renumbered dongle is found: every adapter by default, or the one `--adapter` names, as `hciN` or by address.
- **Closing:** it watches `PropertiesChanged` for a device under those adapters whose `Paired` or `Bonded` turns true. It closes at the first one or at the timeout: discoverable and pairable off, agent unregistered. Paired devices are **not** marked trusted.
- **The trigger:** a long press of a key on one named evdev device, held for `--hold`. It takes the device with `EVIOCGRAB`, so that logind's power or reboot handling for that button doesn't fire. Devices with bus type Bluetooth or virtual are refused, so a paired AVRCP remote can't open pairing mode. `--now` opens pairing mode once from a shell.
- **LED:** it sets the LED's trigger to `timer` while open, and restores the previous trigger and brightness afterwards.

**Requirements:** no `CONFIG_BT_RFCOMM_TTY`, no `/dev/rfcommN`, and no BlueZ deprecated tools at runtime. `sdptool` isn't needed, and neither is libbluetooth: btconsole sends bluetoothd a fixed, pre-encoded record over its local SDP socket, and gets the socket definitions from `src/bt.h`.

## Window size

RFCOMM is a plain byte stream, and its out-of-band signals (modem status, port settings) carry no window size and can't be set from a Linux RFCOMM socket. SSH and telnet have their own messages for it; a serial line has none. So the size goes in-band, with escape sequences terminals already use, rather than a protocol of our own:

| Server sends | Answer | Used for |
|---|---|---|
| `CSI 18 t` | `CSI 8 ; rows ; cols t` | the size at session start (xterm, iTerm2, VTE, kitty, …) |
| `ESC 7`, `CSI 999;999 H`, `CSI 6 n`, `ESC 8` | `CSI row ; col R` | the same, for terminals that only report the cursor (as xterm's `resize` does) |
| `CSI ? 2048 h` | `CSI 48 ; rows ; cols ; ypx ; xpx t` on every resize | live resizing ("in-band resize notifications", kitty, foot, ghostty, contour) |

- **Server:** sends the three at session start, right after the pty is made. In the input it recognises the replies and sets the pty size with `TIOCSWINSZ`; the kernel sends `SIGWINCH` to the foreground program. Replies to its own query are taken out of the input, as are mode 2048 reports unless a program in the session turned mode 2048 on itself (it watches the session's output for that, and turns it back on if a program turns it off). A `CSI 8 … t` reply to a program's own query is passed through, and applied. The cursor reply is only taken during the first 3 s, since `CSI 1 ; 2 R` is also Shift+F3 in xterm. When the session ends it sends `CSI ? 2048 l`.
- **Clients:** the btconsole clients answer `CSI 18 t` themselves from their own `TIOCGWINSZ`, and on `CSI ? 2048 h` send a report straight away and on every `SIGWINCH`. They take both out of the output, so the terminal neither answers twice nor gets left in mode 2048 after a dropped link. The cursor query goes through to the terminal, which answers it.
- **Escape key:** an unfinished sequence is held back at most 30 ms (on the server for the input, in the clients for the output), so a lone `ESC` isn't delayed noticeably.
- **Compatibility:** an older client passes the queries to its terminal, which answers or ignores them. An older server never sends them, so a newer client never sends size reports to it.

## Possible later work

- **No `--compat`:** register the SDP record through `bluetoothd`'s D-Bus `ProfileManager1` instead. `bluetoothd` would then also own the RFCOMM listener and hand over connected sockets.
- **Respawn:** optionally restart the getty after logout instead of disconnecting.

## Names instead of addresses

**`btconsole devices`** (server side) reads paired devices from `bluetoothd`'s `ObjectManager` over D-Bus. "console" is the `Bonded` property, the same as the stored link key that `serve` checks.
- **`untrust`** sets `Trusted` to false.
- **`remove`** calls `Adapter1.RemoveDevice`, which deletes the bond and with it console access.
- **Partial names:** a selection by part of a name needs at least 3 characters and must be unique.
- **Confirmation:** `remove` asks first at a terminal, and without one it refuses unless given `--yes`.

**The client** resolves a name in this order:
1. an address
2. `~/.btconsole/hosts`, a directory of mode 0700 with lines of `name address [channel]`
3. the machine's paired devices: `bluetoothd` over D-Bus on Linux, `IOBluetoothDevice.pairedDevices()` on macOS

A name found among the paired devices is appended to the hosts file under the name that was typed, so the hosts file fills itself. Both clients use the same file format.

## Enrolment passkey

**The problem:** a headless box can only do "just works" pairing. Secure Simple Pairing's passkey is generated by the controller of the side that displays it, so it can't be configured. The enrolment passkey is a check at the application layer instead.

**How it works:**
- **The check:** in the session process, before the pty and getty, `serve` checks whether a passkey is set (`/etc/btconsole/passkey`, a SHA-512-crypt `$6$` hash at 200,000 rounds, from btconsole's own implementation in `src/sha512crypt.c`; checked against the system `crypt()` and the published test vectors) and whether the peer is listed in `/var/lib/btconsole/enrolled`.
- **The prompt:** a device that isn't listed gets a prompt on the RFCOMM socket. Input is echoed as `*`, an empty line asks again, and a line has 60 s. It compares in constant time and allows 3 attempts, with a 3 s sleep after each wrong one. On success it appends the peer to the enrolled list and continues to the getty.
- **`btconsole passkey set`:** reads the passkey twice from `/dev/tty` without echo, or from stdin for scripts. It then offers to enrol the devices already bonded, so turning it on doesn't lock them out.

**What it doesn't do:** it doesn't authenticate the pairing itself. Someone who intercepts the pairing learns the link key and can read the passkey off the encrypted link when the real device enrols.

## The clients

All three clients connect to RFCOMM channel 22 directly, answer the server's size query for the terminal, and quit on `~.` at the start of a line. Escape sequences in what is typed (arrow keys, the terminal's own replies) don't count as typing for `~.`.

- **Linux** (`btconsole NAME`, in `src/btconsole.c`): with several adapters it connects from the one paired with the box; `-i hci1` picks one. It looks names up among the paired devices through BlueZ over D-Bus; built with `DBUS=0` it only knows addresses and the hosts file.
- **macOS** (`macos/btconsole.swift`, IOBluetooth): `/dev/cu.<name>` doesn't work on macOS 26: the port opens but no channel is ever set up. The client opens the channel itself; the header of the Swift file lists what macOS 26 needs for that. macOS asks once per terminal app for Bluetooth access. `BTCONSOLE_DEBUG=1` traces the SDP query and channel open. `--probe NAME` prints the prompt and exits. The first connection after the box rebooted or restarted `bluetoothd` sometimes times out ("no RFCOMM connection within 30 s"); the next one works.
- **Windows** (`windows/btconsole.c`): Winsock's Bluetooth sockets, so no COM port. It runs the console in its VT modes, so Windows Terminal and the console window (Windows 10 1809 or later) handle what a Linux console sends. `BTCONSOLE_DEBUG=1` traces each key event and what is sent, passwords included.
- **Other clients:** anything that speaks the Serial Port Profile should work, such as `rfcomm connect hci0 ADDRESS 22` with `screen /dev/rfcomm0`, or Android serial-terminal apps. Most terminals report their size at the start; kitty, foot, ghostty and other terminals with "mode 2048" follow resizes too. Otherwise the session stays at 80×24: run `stty rows N cols M`. A client that isn't a terminal (a script) sees the size queries as escape codes: `btconsole serve --no-winsize` turns them off.

## bleconsole

The console over Bluetooth Low Energy is a second binary, `bleconsole`, that shares the session (`src/session.c`), the client's terminal loop (`src/console.c`) and the device management with btconsole. [BLE.md](BLE.md) describes it. The choices that aren't obvious:

- **A binary of its own,** not `btconsole --ble`: RFCOMM and GATT share nothing below the session, the options differ, and a box with only one kind of controller needs only one of them running.
- **The Linux client speaks ATT itself** on an L2CAP socket, not through bluetoothd's GATT client. bluetoothd picks the bearer for a dual-mode device by itself (and picks BR/EDR for a box it paired with that way), its write sockets give no backpressure, and a `DBUS=0` build would have no client at all.
- **The server does go through bluetoothd:** the kernel gives the ATT channel of an incoming LE connection to whoever listens on it, and that is bluetoothd, which also owns pairing and the GATT database every central expects.
- **The Nordic UART Service** for the server, not a UUID of our own: every BLE terminal app knows it.
- **Writes arrive as method calls** (`WriteValue`), not through a socket from `AcquireWrite`: a call says which device wrote, a socket doesn't.

## Tested on

This list is `btconsole`'s. `bleconsole serve` was tested on a radio with BlueZ 5.85 and an Intel BE200 (Ubuntu, kernel 7.0), with pairing and repeated sessions from the Linux client, macOS 26 and an Android phone. The two boards below both had controller or driver trouble with Low Energy: see [BLE.md](BLE.md#what-is-and-isnt-tested).

**Servers:**

| Board | Bluetooth | OS / kernel | Pairing button |
|---|---|---|---|
| FriendlyELEC NanoPi R76S (RK3576) | on-board Realtek, UART (`hci_uart_h5`) | Debian 13, vendor 6.1 | `gpio-keys` `BTN_1` (not tested yet) |
| Banana Pi BPI-R4 (MT7988A) | RTL8851BU USB stick (`btusb`; needs `usb-modeswitch` to leave its "driver CD" mode) | Debian 13, 6.18 | WPS button (`gpio-keys` `KEY_RESTART`), LED `blue:wps` |

**Clients:**
- Ubuntu 24.04 (BlueZ 5.72, Intel controller)
- macOS 26.6
- Windows 11, in Windows Terminal: login, `~.` (against the BPI-R4). Smart App Control blocks the unsigned .exe; the releases aren't code-signed yet.

**Checks** on both servers, from the Linux and macOS clients:
- the login prompt
- user name → `Password:` → `Login incorrect` → `login:`, with the link up throughout
- several sessions at once
- cleanup after a disconnect

**Pairing mode** (BPI-R4):
- **Pairing works:** opened by the button and by `--now`; the first device to pair is accepted and pairing mode closes.
- **Refusals:** an unpaired device that connects directly is refused, and logind no longer reboots on the grabbed button.
- **Connectable kept on:** when pairing mode's discoverable timeout ends, `bluetoothd` also turns connectable off. `btconsole serve` turns it back on, for the adapters it serves. On an adapter it doesn't serve (another `--adapter`, or v0.1.0, which kept only one adapter connectable) connectable stays off: the kernel then turns away every classic connection (`Connection Rejected due to Unacceptable BD_ADDR` in `btmon`) except from devices on its accept list, which a device paired over classic Bluetooth is and one paired through `bleconsole` isn't.
- **A device that is paired already:** `bluetoothd` doesn't pair again with a device it has keys for (`JustWorksRepairing = never`, the default in `main.conf`), and doesn't ask the agent. That is what a device that forgot the box runs into. Pairing mode watches the kernel's management socket for the failed attempt (`MGMT_EV_AUTH_FAILED`) and says what to do: `btconsole devices remove`, then pair.
