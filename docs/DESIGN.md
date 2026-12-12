# Design notes

## Why not BlueZ's `rfcomm`

The usual recipe for a Bluetooth console is `rfcomm watch hci0 1 getty rfcomm0 115200`: `rfcomm` listens, and for each connection runs a getty on the kernel's `/dev/rfcommN` tty. It has three problems.

**It's deprecated.** BlueZ builds `rfcomm` only with `--enable-deprecated`, together with `hciconfig`, `hcitool` and `sdptool`, and it hasn't changed in substance since 2013. It needs the kernel's RFCOMM tty layer (`CONFIG_BT_RFCOMM_TTY`), which btconsole doesn't.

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

On a NanoPi R76S with a session open and idle, over 10 s:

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
- **Connectable:** it sets the adapter connectable through the kernel's management API (`MGMT_OP_SET_CONNECTABLE` on `HCI_CHANNEL_CONTROL`). `bluetoothd` doesn't keep page scan on, and turns it off when pairing mode's discoverable timeout ends; without it the box answers "Host is down" even to paired devices. It also watches `MGMT_EV_NEW_SETTINGS` and `MGMT_EV_INDEX_ADDED`, and turns connectable back on when it drops, after a power cycle or a dongle replug. When the kernel answers "busy" (`MGMT_STATUS_BUSY`, typically bluetoothd's own changes right after a power-on or replug), it tries again a second later, up to 10 times.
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

## The kernel log (`--kmsg`)

With `serve --kmsg[=LEVEL]` (`btconsole serve` and `bleconsole serve`, under bluetoothd or minigatt), each connection also carries the kernel log, like a serial console with `console=ttyS0`: at the login prompt, in a session, whoever is logged in. It's for when userspace is broken (login fails, the disk is full, fork fails, the OOM killer runs), so the session process reads `/dev/kmsg` itself: no fork, no exec, no shell.

- **One reader per connection:** the session process opens `/dev/kmsg` after the ping check and the enrolment passkey, nonblocking, and polls it with the socket and the pty. Each open has its own read position, so connections don't share state. Nothing is opened for a ping.
- **New messages only,** from `lseek(SEEK_END)`, unless the client sent `ESC ] btconsole;kmsg-replay BEL` before its wake-up CR (`btconsole --dmesg`, `bleconsole --dmesg`). The server looks for it while it waits for a ping (300 ms) and, for a slow BLE link where it comes later, at the start of the client's first input. Then it reads from the oldest record kept, as fast as the link takes it: reading waits while the queue is full, and the kernel keeps the records meanwhile. After a boot that is 100 KB to 1 MB, a few seconds over RFCOMM, minutes over the BLE service. The replay is a client option because only the person connecting knows whether they want it. The server takes the marker out of the stream whether `--kmsg` is on or not.
- **The record:** `prio,seq,ts_usec,flags;text`, then ` KEY=VAL` lines. It prints `[%5lu.%06lu] text` with CRLF and drops the `KEY=VAL` lines. The level is `prio & 7` and is filtered on the server; all facilities are shown, so `echo x > /dev/kmsg` (user, warning) appears.
- **Whole lines between the session's output:** formatted lines go into an 8 KB queue. One goes out only between the session's own writes, never inside an escape sequence or a UTF-8 character (for at most 200 ms), and if the session's output stopped mid-line (`login: `), a CRLF is put in front, as the serial console's interleaving would look with the line finished. A line the link took only half of is finished before the session writes again.
- **The session's bytes come first:** a kmsg line is sent only while the link has less than 4 KB waiting (`SIOCOUTQ`; RFCOMM and L2CAP sockets give the room left instead, against `SO_SNDBUF`), and without blocking. Once caught up, a line that doesn't fit in the full queue is dropped. Losses, whether dropped here or overwritten in the kernel before they were read (`EPIPE`, counted from the gap in sequence numbers), show as `[kmsg: N lost]` before the next line.
- **The link's MTU:** an LE credit-based channel (bleconsole's L2CAP channel) refuses any one write longer than the far end's MTU (`EMSGSIZE`), stream socket or not. The session reads it (`BT_SNDMTU`) and writes everything, its own output and kmsg lines, in pieces no longer than that.
- **No Telnet escaping:** Telnet (`telnet.c`) is only between the client and the serial adapters that speak it; the servers' stream is plain bytes.
- **After logout** the connection closes, as now: there is no state between sessions for the log to appear in (see Respawn below).

## Pairing mode (`btconsole pairing`)

A headless box has no display or keyboard, so it can't do passkey or numeric-comparison pairing; only "just works" is possible. `btconsole pairing` limits *when* that can happen:

- **The agent:** an `org.bluez.Agent1` on the system bus (sd-bus), registered with `bluetoothd` as the default agent only while pairing mode is open.
  - **Accepts** `RequestConfirmation` and `RequestAuthorization` while open, and only from `bluetoothd`'s unique bus name.
  - **Refuses** legacy PIN and passkey entry.
  - **Refuses** `AuthorizeService`, i.e. untrusted devices using other profiles.
- **Opening:** it sets the adapter's `Pairable` and `Discoverable` properties with matching timeouts. The adapters are looked up when the window opens (`GetManagedObjects`), not at startup, so a replugged or renumbered dongle is found: every adapter by default, or the one `--adapter` names, as `hciN` or by address.
- **Closing:** it watches `PropertiesChanged` for a device under those adapters whose `Paired` or `Bonded` turns true. It closes at the first one or at the timeout: discoverable and pairable off, agent unregistered. Paired devices are **not** marked trusted.
- **A device that is paired already:** `bluetoothd` doesn't pair again with a device it has keys for (`JustWorksRepairing = never`, the default) and doesn't ask the agent. Pairing mode watches the kernel's management socket for the failed attempt (`MGMT_EV_AUTH_FAILED`) and logs what to do: `btconsole devices remove`, then pair.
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
- **The check:** in the session process, before the pty and getty, `serve` checks whether a passkey is set (`/etc/btconsole/passkey`, a SHA-512-crypt `$6$` hash at 200,000 rounds, from btconsole's own implementation in `src/sha512crypt.c`) and whether the peer is listed in `/var/lib/btconsole/enrolled`.
- **The prompt:** a device that isn't listed gets a prompt on the RFCOMM socket. Input is echoed as `*`, an empty line asks again, and a line has 60 s. It compares in constant time and allows 3 attempts, with a 3 s sleep after each wrong one. On success it appends the peer to the enrolled list and continues to the getty.
- **`btconsole passkey set`:** reads the passkey twice from `/dev/tty` without echo, or from stdin for scripts. It then offers to enrol the devices already bonded, so turning it on doesn't lock them out.

**What it doesn't do:** it doesn't authenticate the pairing itself. Someone who intercepts the pairing learns the link key and can read the passkey off the encrypted link when the real device enrols.

## The clients

All three clients connect to RFCOMM channel 22 directly, answer the server's size query for the terminal, and quit on `~.` at the start of a line. Escape sequences in what is typed (arrow keys, the terminal's own replies) don't count as typing for `~.`.

- **Linux** (`btconsole NAME`, in `src/btconsole.c`): with several adapters it connects from the one paired with the box; `-i hci1` picks one. It looks names up among the paired devices through BlueZ over D-Bus; built with `DBUS=0` it only knows addresses and the hosts file.
- **macOS** (`macos/src/btconsole/main.swift`, IOBluetooth): `/dev/cu.<name>` doesn't work on macOS 26: the port opens but no channel is ever set up. The client opens the channel itself; the header of the Swift file lists what macOS 26 needs for that. macOS asks once per terminal app for Bluetooth access. `BTCONSOLE_DEBUG=1` traces the SDP query and channel open. `--probe NAME` prints the prompt and exits. The first connection after the box restarted can time out ("no RFCOMM connection within 30 s"); the next one works.
- **Windows** (`windows/btconsole.c`): Winsock's Bluetooth sockets, so no COM port. It runs the console in its VT modes, so Windows Terminal and the console window (Windows 10 1809 or later) handle what a Linux console sends. `BTCONSOLE_DEBUG=1` traces each key event and what is sent, passwords included. The release builds aren't code-signed, so Smart App Control blocks them.
- **Other clients:** anything that speaks the Serial Port Profile should work, such as `rfcomm connect hci0 ADDRESS 22` with `screen /dev/rfcomm0`, or Android serial-terminal apps. Most terminals report their size at the start; kitty, foot, ghostty and other terminals with "mode 2048" follow resizes too. Otherwise the session stays at 80×24: run `stty rows N cols M`. A client that isn't a terminal (a script) sees the size queries as escape codes: `btconsole serve --no-winsize` turns them off.

## bleconsole

The console over Bluetooth Low Energy is a second binary, `bleconsole`, that shares the session (`src/session.c`), the client's terminal loop (`src/console.c`) and the device management with btconsole. [BLE.md](BLE.md) describes it. The choices that aren't obvious:

- **A binary of its own,** not `btconsole --ble`: RFCOMM and GATT share nothing below the session, the options differ, and a box with only one kind of controller needs only one of them running.
- **The Linux client speaks ATT itself** on an L2CAP socket, not through bluetoothd's GATT client. bluetoothd picks the bearer for a dual-mode device by itself (and picks BR/EDR for a box it paired with that way), its write sockets give no backpressure, and a `DBUS=0` build would have no client at all.
- **The server does go through bluetoothd:** the kernel gives the ATT channel of an incoming LE connection to whoever listens on it, and that is bluetoothd, which also owns pairing and the GATT database every central expects.
- **The Nordic UART Service** for the server, not a UUID of our own: every BLE terminal app knows it.
- **Writes arrive as method calls** (`WriteValue`), not through a socket from `AcquireWrite`: a call says which device wrote, a socket doesn't.

## Link report and access list

**Link report:** each server works out how a link is protected when a session starts (`src/link.c`): whether it is encrypted, from the kernel (`HCIGETCONNINFO`); Secure Connections or legacy, and Just Works or authenticated, from the key type bluetoothd or minigatt stored for the device; and over LE the key size (`BT_SECURITY` on the socket). It sends that as `ESC ] btconsole;link link=… encryption=… keysize=… mitm=… BEL` before anything else, and appends the same fields to the pong. The clients take the sequence out of the output (`src/linkreport.c`, and a copy in each Swift client), add what their own system tells them, and print one line or a warning. A terminal that gets the sequence anyway ignores it.

**Access list:** `src/access.c` reads `/etc/btconsole/access` in the session process, at each connection, before the enrolment passkey. The whole file is parsed every time; a line that doesn't parse refuses everyone, so a mistake can't let anyone in. For a line with user names, the session process asks the name itself on the pty (canonical mode, so the line discipline does the editing), checks it, and execs `login -p NAME` (`login -p -f NAME` for `nopasswd`); a name that isn't allowed gets the same `Login incorrect` as a wrong password. The device's address is what it goes by: the sessions need an encrypted link, and a device using a bonded device's address can't encrypt it without that bond's key.

## Plan: one daemon

**Status:** being built (branch `one-daemon`); stages 1 to 4 are done: the daemon runs on either backend, with RFCOMM, the L2CAP channel, the GATT service, pairing and removal. It has two parts. The server: one daemon, `btconsole serve`, does what `btconsole serve`, `bleconsole serve`, `btconsole pairing` and `minigatt` do today. The client: one `btconsole` connects over RFCOMM or BLE ([below](#plan-one-client)). There is no installed base to carry along: no old names, no option variables to translate, no shims. What goes over the air stays as it is because it works, not for compatibility.

### Why

Today a server box runs up to four processes that each own part of the same links:

| Process | Owns |
|---|---|
| `btconsole serve` | the RFCOMM listener, connectable, the SDP record |
| `bleconsole serve` | the GATT service, the advertisement, the L2CAP channel's listener under bluetoothd |
| `btconsole pairing` | the pairing window, the agent, the button |
| `minigatt` (no bluetoothd) | the controller, keys, SDP, ATT on LE and on PSM 31, the GATT service and the L2CAP channel under minigatt |

None of them knows what the others have open to the same device, and bluetoothd and the kernel make decisions about those links that none of them sees. Two found on 2026-12-12 with a Mac and the i1340P, both of which make macOS `bleconsole` fall back from the L2CAP channel to the service ("No such L2CAP connection"):

1. **bluetoothd reconnects to the client.** With `PreferredBearer=last-used`, bluetoothd's default, a dual-mode device that connects over LE after its last connection was classic goes on the kernel's auto-connect list (`device_update_last_used()` → `device_set_auto_connect()`). After the session, the box connects back to the Mac as central as soon as the Mac advertises, and the next `bleconsole` gets that link, on which the Mac is peripheral and macOS opens no L2CAP channel.
2. **macOS keeps the classic link up.** During a `btconsole` session macOS also opens ATT over classic (PSM 31), which both bluetoothd and minigatt serve. That keeps the link up after `~.`, and the next `bleconsole` runs GATT over classic, where there is no LE credit-based channel.

The code is split the same way. `devices.c` and `pairing.c` each have a bluetoothd path and a minigatt path; `bleserve.c` hands its own options to minigatt over a control socket (`minigatt.h`, `mgclient.c`) when minigatt runs; the GATT table, the advertisement and the L2CAP listener exist once in `bleserve.c` and once in `minigatt.c`.

### The shape

```
            ┌──────────────── btconsole serve ────────────────┐
 RFCOMM ───▶│ transports: RFCOMM listener, L2CAP channel,      │──fork──▶ session (session.c)
 LE ───────▶│ the GATT service                                 │          pty, getty, kmsg,
            │ peers: every link and session, per device        │          access list, passkey
            │ pairing: window, button, LED                     │
            │ control socket: pair, reload, remove, status     │
            ├──────────────────────────────────────────────────┤
            │ backend: own (mgmt + ATT)  │ bluetoothd (D-Bus)  │
            └──────────────────────────────────────────────────┘
```

**One service, several transports,** like an inetd service that answers on TCP and UDP alike. The daemon delivers one console, with one set of features, and the transports only carry it. Whatever applies to a session applies on every transport or on none: the kernel log (`--kmsg`), the access list, the enrolment passkey, the bonded-only check, the idle and first-input timeouts, the window size, the ping and the link report. So does `--max-sessions`, which counts sessions on every transport together, 8 by default; the service's one-session rule stays, as a limit of that transport, not a setting. There are no per-transport settings for any of them, and a session can't tell which transport it runs on except from the link report. The only per-transport options are how each one listens: `--no-rfcomm`, `--channel`, `--no-sdp`, `--no-connectable` (RFCOMM); `--no-ble`, `--psm`, `--name`, `--gap` (BLE).

**One process, sessions still forked.** The main process does everything that concerns the controller and the links, in one `poll()` loop (`src/ev.c`). Each session is still a process of its own (`src/session.c`): a crash or a hang in one session takes nothing else down, and the getty gets a clean process to start from. So is the bridge that paces the GATT service's notifications (`blebridge.c`): its backpressure stays out of the main loop.

**The transports don't depend on the backend.** The RFCOMM listener and the L2CAP channel are kernel sockets under either backend. Only the GATT service differs: our own ATT server, or bluetoothd's GATT server.

**Pairing** moves in: the button, the LED and the window are the daemon's. `btconsole pairing --now`, `btconsole devices remove` and `btconsole devices` ask the daemon over its [control socket](#the-control-socket).

**Configuration:** one source, `/etc/btconsole/btconsole.conf`, and the command line for tests and overrides. No option variables in `/etc/default`; the units start `btconsole serve` with no options.

### The peer table

The table is the new part: every policy below is a rule over it, and a bug in it is the same unpredictability as today, only in one place. So it is built first, before the backends, with tests that drive it through a fake backend and fake transports and check its state after each event.

**What it holds,** for each device (by its identity address: the public address, which is also its LE address on our boxes):

- **links,** one per bearer (classic, LE): up since when, which side is central on LE, and who opened it as far as the daemon knows (the device, or the daemon itself). Links are the kernel's connections: the daemon learns of them from the backend's events (mgmt's Device Connected and Disconnected) and holds no descriptor for them.
- **sessions:** each with its process, transport (RFCOMM, L2CAP channel, service) and start time. The sessions table of stage 1 moves here.
- **what is stored:** bonded or not, the key type for the link report, enrolled or not. Read from the key files when the device first appears, and again after a pairing or a removal.

**Its invariants,** checked by the tests after every event:

- every session belongs to a device whose link for its transport's bearer is up, or is ending;
- the sessions counted against `--max-sessions` are the sessions in the table, on every transport;
- a link the daemon has asked to drop isn't counted as up, and no new session starts on it;
- a device with nothing in the table (no link, no session) is forgotten, except what is stored.

**What it answers:** the status (`btconsole status`); whether a new session may start; which links nobody uses; and, for `drop` and `remove`, everything a device has.

**The policies,** each a small rule over the table:

- **Drop a classic link nobody uses.** When a device has a classic link and no session on it for 2 s (a grace period, for `~.` followed by a quick reconnect), the daemon disconnects it. This ends cause 2 on both backends (tested with the Mac: `btconsole`, then `bleconsole` on the L2CAP channel).
- **ATT over classic stays** (own backend), though nothing of ours uses GATT there: a Mac that paired under bluetoothd asks for PSM 31 before RFCOMM, and drops the whole link when it is refused (tested on the i1340P, 2026-12-12). The classic link it keeps up with it is what the next policy drops.
- **Never connect out.** The own backend adds no device to the kernel's auto-connect list, so cause 1 can't happen there. Under bluetoothd, see below.
- **The service's one-session rule** (BLE.md) becomes a check in the table rather than a negotiation between processes.

### The two backends

**Own first.** The own backend is the main one: there the daemon decides what is served and what is connected, and both causes above have clean fixes. bluetoothd is the fallback, for boxes that need it for something else (audio, input devices, networking), where the daemon works within bluetoothd's policies.

Chosen at startup:

- **Own:** no `org.bluez` on the system bus (no bluetoothd, or no D-Bus at all). The daemon owns one controller (`hci0`, or `--adapter`) through the kernel's management socket, as minigatt does now: settings, advertising, pairing, keys in `/var/lib/bluetooth` in bluetoothd's format, the SDP server on PSM 1 and `/run/sdp`, and ATT on LE. One adapter only: more would mean a GATT table, SDP records and keys per adapter, for a rare case on a box that is only a console. It can be added later without changing the options.
- **bluetoothd:** `org.bluez` has an owner on the system bus. Everything that is bluetoothd's goes through it: the GATT application and advertisement (`GattManager1`, `LEAdvertisingManager1`), the agent, adapter properties, `Device1.Disconnect`, `Adapter1.RemoveDevice`. Connectable and the SDP record stay on the mgmt socket and `/run/sdp`. The links come from mgmt's events, read-only. Cause 1 needs `PreferredBearer` set to `bredr` or `le` for the device, which bluetoothd 5.85 offers over D-Bus only with `-E` (experimental): the daemon sets it when it can, and otherwise logs once what to do.

What a backend provides, and nothing more:

| | own | bluetoothd |
|---|---|---|
| the adapter, and its coming and going | mgmt index events | D-Bus `ObjectManager` |
| connectable, advertising | mgmt | mgmt; `LEAdvertisingManager1` |
| the GATT service, writes, notifications | own ATT server | `GattManager1`, `AcquireNotify`, `WriteValue` |
| pairing window, yes/no to a pairing | mgmt (`USER_CONFIRM_REPLY`, …) | `Agent1`, `Pairable`/`Discoverable` |
| keys: bonded?, key type for the link report | bluetoothd's files, written by us | bluetoothd's files |
| link up/down per device and bearer | mgmt events | mgmt events (read-only) |
| disconnect a device, remove a bond | mgmt | `Device1.Disconnect`, `RemoveDevice` |

**If bluetoothd appears later** on a box where the daemon owns the controller, the two would fight over it. The daemon watches for `org.bluez` to get an owner, logs it, and exits; the init system restarts it, and it starts on the bluetoothd backend. When bluetoothd goes away, the same in reverse. It never shares the controller with bluetoothd. The keys stay in bluetoothd's format and place, so switching loses no pairings.

### The control socket

Everything outside the daemon that wants it to do something goes through one Unix socket: the CLI, a button script, a provisioning tool, the init system's reload.

**Where:** `/run/btconsole/control`, in the daemon's runtime directory, mode 0750, owned by root. Where there is no `/run` the daemon uses `/var/run/btconsole/` (OpenWrt, where `/var/run` lives in `/tmp`); the CLI looks in the same two places, in the same order. `--control PATH` on both sides overrides it, for tests. The SDP socket path follows the same rule.

**Who:** the daemon checks the caller with `SO_PEERCRED`. Root may do everything. `version` and `status` are also open to one group, if `--control-group` names it. Nobody else gets an answer.

**The protocol:** the daemon greets with `btconsole VERSION protocol 1`; the client checks the protocol number, sends one request line, reads the answer and the daemon closes, except where noted. Plain text, so a script can use it too. A new request is a new word, old requests keep their answers, and the protocol number goes up only if one has to change.

| Request | Answer | |
|---|---|---|
| `pair [SECONDS]` | `open`, then `paired ADDRESS` or `refused ADDRESS` (already paired), then `closed WHY` | opens the pairing window (default 120 s). The connection stays open for the events; closing it doesn't close the window, so a button script can ask and go |
| `pair stop` | `closed` | closes it early |
| `watch` | the status, then a line per event (link up or down, session started or ended, pairing window, reload) until the client closes | `btconsole status --watch` |
| `reload` | `reloaded`, then a line per change; `restart needed: WHAT` for what can't change while running; `ignored (set on command line): WHAT` for what the command line sets again | reads the configuration again (below) |
| `remove ADDRESS` | `removed ADDRESS` or `unknown ADDRESS` | deletes the bond, ends the device's sessions and links |
| `drop ADDRESS` | `dropped ADDRESS sessions=N` | ends the device's sessions and links, keeps the bond |
| `status` | the backend, the adapter, the transports, and a line per device with its links and sessions (the peer table) | |
| `version` | `btconsole vX.Y.Z` | |

An unknown request gets `error WHAT`.

**The CLI** is the front end: `btconsole pairing --now [SECONDS]`, `btconsole devices remove`, `btconsole reload`, `btconsole status [--watch]`, `btconsole drop NAME`. They take names, as the client does, and turn them into addresses before asking. `btconsole pairing --now` at a terminal waits for the window to close and sends `pair stop` on Ctrl-C; from a script (no terminal, or `--detach`) it returns as soon as the window is open, as the OpenWrt button script needs.

**Reload:** the configuration file is read again, strictly: an option it doesn't know rejects the whole reload, and nothing changes. `SIGHUP` is the same as `reload` (systemd's `ExecReload=`, procd's `reload_service`, OpenRC's `reload`). What a reload changes, and what it can't:

- **At once, for new sessions:** the kernel log, the timeouts, the window size, `--max-sessions`, the session command. Sessions already open keep what they started with; none are ended to fit a lower limit. The access list and the passkey are read at each connection already.
- **At once, by reopening:** a transport turned on or off, `--channel`, `--psm`, `--name`, `--gap`, `--no-sdp`, `--no-connectable`. The listener, the SDP record or the advertisement is replaced; sessions on it go on.
- **Not while running:** `--adapter`, `--storage`, the control socket, and the backend. The answer says `restart needed`, and the daemon keeps the old value until it restarts.

### What goes

The `minigatt`, `bleconsole serve` and `btconsole pairing` processes and their units; `mgclient.c` and `minigatt.h`; the `mg_*` branches in `devices.c`, `pairing.c` and `bleserve.c`; the option variables in `/etc/default/btconsole` and their OpenRC, runit and OpenWrt equivalents. One unit, `btconsole.service` (and the OpenRC, sysvinit, runit and procd equivalents), starts `btconsole serve` after `bluetooth.service` if there is one, without depending on it.

**Stays:** the wire protocol (ping, link report, size, kmsg markers), `session.c`, the keys' format and location, `/etc/btconsole`, the RFCOMM channel (22) and the L2CAP PSM (`0xc3`), the GATT handles a Mac remembers (`/var/lib/btconsole/ble-handle`).

### Stages

1. **The event loop, the configuration file, the control socket** (done): `src/ev.c`, `src/serve.c`, `src/rfcomm.c`, `src/control.c`.
2. **The peer table and its policies,** against a fake backend and fake transports, with tests of the invariants above. The sessions table moves into it.
3. **The own backend:** minigatt's code into the daemon, behind the backend interface; the BLE transports (the L2CAP channel and the service) on it; pairing and removal through the control socket.
4. **The bluetoothd backend:** `bleserve.c` and `pairing.c`'s D-Bus side behind the same interface.
5. **One unit, the installer, the docs;** tested on the i1340P (bluetoothd), bpi-r4 and r76s (own), with every client.
6. **One client** ([below](#plan-one-client)).

### Open questions

- **Scope.** On the own backend the daemon is a Bluetooth host minus audio: pairing, links, keys, SDP, ATT. Is that still a tool for a handful of boxes, or infrastructure others will run? The answer decides what "done" means: how much testing, which controllers, how long it is supported.

## Plan: one client

**Status:** proposed, not built; the second part of the plan above. `btconsole NAME` connects over RFCOMM or BLE. On Linux, macOS and Windows alike, one binary; there is no `bleconsole`.

### Why

The user has to know which transport a box has and pick the binary for it, and the two clients keep separate hosts files (`~/.btconsole/hosts` with classic addresses, `~/.bleconsole/hosts` with LE addresses or, on macOS, CoreBluetooth IDs). On each platform the two share the terminal side already (`src/console.c`, `macos/src/Common.swift`, `windows/wincon.c`); what differs is only how the byte stream is opened.

### Connecting: happy eyeballs, carefully

A losing Bluetooth attempt isn't free, as a losing TCP connection is. Subscribing to the GATT service starts a session on the server, which withdraws its advertisement and disconnects other centrals; an attempt on a transport that isn't paired yet can make the OS ask to pair; and two attempts at once share one radio. So the race is narrow:

1. **Only the two stream transports race:** RFCOMM and the L2CAP channel (LE, 150–500 ms from a paired Mac). The GATT service is never part of the race: if the LE side finds no PSM characteristic, or the channel fails, it doesn't subscribe, and the service is used only once RFCOMM has failed too, or for a box that has nothing else.
2. **Only transports that are paired race.** A box not paired yet is paired over one transport first ([below](#pairing)), and the race starts from the next connection.
3. **Start the expected winner:** the last winner for this box, from the hosts file. With no history: the L2CAP channel where the box is known over LE, otherwise RFCOMM.
4. **Start the other after a head start, or at once when the first fails.** The head start is this box's usual time to connect over the first transport, from the hosts file, and 1.2 s without one: an RFCOMM connection takes 400 to 1,200 ms even when all is well (1,169 ms from the i1340P's other adapter), so a shorter one would start the second attempt nearly every time.
5. **The first open, encrypted byte stream wins.**
6. **Close the loser completely before the session starts:** its socket, its pending connection (`cancelPeripheralConnection` on macOS), and its link where the client opened one. The wake-up CR, and with it the session, goes only to the winner. A loser that already reached the server gets no session (it waits for input), and the daemon drops a link nobody uses.
7. **Remember** the winner and its time in the hosts file.

Two cases known now:

- **macOS with a classic link to the box already up** reaches the GATT service over classic, where the L2CAP channel can't exist. The client checks for that link first (`IOBluetoothDevice.isConnected()`) and, if it's there, takes RFCOMM.
- **A box that connected back to the client** (bluetoothd's auto-connect) shows up as an LE link with the client as peripheral. The client can't undo that; the server's policies have to.

`-v` (or `BTCONSOLE_DEBUG`) says which attempt started when, which won, and why the other lost.

### Knowing the box

One hosts file, `~/.btconsole/hosts`, a line per box, made for the race:

```
nanopi classic=AA:BB:CC:DD:EE:FF le=AA:BB:CC:DD:EE:FF/public last=l2cap l2cap_ms=310 rfcomm_ms=1150
```

The LE identity is an address and type on Linux and Windows, the CoreBluetooth ID on macOS; a serial adapter has `profile=NAME`. Fields the client doesn't know are kept as they are.

- **A name** is looked up in the hosts file, among the paired devices, and in an LE scan (Linux, macOS): a scan costs a few seconds, so it runs only if the hosts file has nothing for LE.
- **The same box over both:** on Linux and Windows the box's LE address is its public classic address, so they match. macOS gives no LE address, so the client matches by name the first time, and after that by the box's address, which the server puts in the pong and the link report (`addr=`, new).
- **Serial adapters** (Airconsole, Nordic UART and the other profiles in [BLE.md](BLE.md#adapters-it-knows)) are LE only, and use the service: nothing races. Classic serial adapters (SPP) are RFCOMM only.

### Pairing

One pairing gives keys for both transports: the side that pairs derives the other's (cross-transport key derivation). Which transport to pair over first is to be measured, not assumed: pairing over LE first is what macOS does with our boxes today and gives a working classic key, but how reliably each OS derives the other key, either way round, isn't known yet. Test both orders on Linux, macOS and Windows, and pair first over the one that works everywhere.

### Options

- `--no-rfcomm`, `--no-ble`: only the other; the same flags as the server's. `--no-channel`: LE through the service only.
- The rest are the two clients' options together; they don't collide except `-c/--count`, which means the same in both. Options for LE only (`--profile`, `--write`, `--notify`, `--pace`, `--raw`, `--random`, `--encrypt`) imply `--no-rfcomm`.
- `btconsole ping --all` pings over each transport the box has, one after the other, so that a box can be checked on both; `btconsole ping` pings over the race's winner.
- `btconsole scan` lists what an LE scan and the paired classic devices find, one line per box, with the transports it has. `btconsole --list` stays.

### Per platform

- **Linux** (`src/btconsole.c`, `src/bleconsole.c`): kernel sockets for both; one `poll()` loop races them.
- **macOS** (`macos/src/btconsole/main.swift`, `macos/src/bleconsole/main.swift`, `Common.swift`): IOBluetooth for RFCOMM, CoreBluetooth for LE, in one process on the main run loop. One binary also means one Bluetooth permission prompt per terminal app instead of two.
- **Windows** (`windows/btconsole.c`, `windows/bleconsole.c`): Winsock for RFCOMM, the desktop GATT functions (`BluetoothGATT*`) for LE. Those reach only devices added in Settings, offer no scan and no L2CAP channel, so there is nothing to race: RFCOMM, and the service when the box has no RFCOMM.

## Hardware

**Servers:**

| Board | Bluetooth | OS / kernel | Pairing button |
|---|---|---|---|
| FriendlyELEC NanoPi R76S (RK3576) | on-board Realtek RTL8822CS, UART (`hci_uart_h5`) | Debian 13, vendor 6.1 | `gpio-keys` `BTN_1` |
| Banana Pi BPI-R4 (MT7988A) | RTL8851BU USB stick (`btusb`; needs `usb-modeswitch` to leave its "driver CD" mode) | Debian 13, 6.18 | WPS button (`gpio-keys` `KEY_RESTART`), LED `blue:wps` |
| x86 PC | Intel BE200; a CSR USB dongle | Ubuntu, 7.0, BlueZ 5.85 | none |

**Clients:** Linux (BlueZ 5.72 and later), macOS 26, Windows 11 in Windows Terminal.

[BLE.md](BLE.md#troubleshooting) lists the controllers with known problems over Low Energy.
