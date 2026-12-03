# Design notes

## The problems with `rfcomm watch … getty`

**Busy-waiting.** BlueZ's `rfcomm` (`tools/rfcomm.c`) starts the command from `run_cmdline()`. While it runs, it waits like this:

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

**login hangs up the link.** util-linux `login` calls `vhangup()` on its terminal at startup, to drop other processes' access to it. On `/dev/rfcommN` the hangup shuts the tty port down, and `rfcomm_dev_shutdown()` closes the RFCOMM DLC. The client sees the connection close right after it sends the user name. Nothing reaches PAM, so nothing is logged. `agetty` itself doesn't hang up the terminal unless asked to, which is why the prompt appears and only the login fails.

## How `btconsole serve` works

```
 RFCOMM socket ──accept──▶ session process ──pty master/slave──▶ agetty → login → shell
 (one listener)            (one per client: poll() relay)
```

**Main process:**
- **Listening socket:** binds an RFCOMM socket on the channel, with `BT_SECURITY_MEDIUM`, which requires an encrypted link. It waits in `poll()` on that socket, a `signalfd` (`SIGCHLD`, `SIGTERM`, …) and the mgmt socket.
- **Connections:** each accepted connection is checked for a bond (see Security below). If it passes, it gets a forked **session process**, up to `--max-sessions`.
- **Connectable:** it sets the adapter connectable through the kernel's management API (`MGMT_OP_SET_CONNECTABLE` on `HCI_CHANNEL_CONTROL`). `bluetoothd` doesn't keep page scan on, and without it the box answers "Host is down" even to paired devices. It also watches `MGMT_EV_NEW_SETTINGS` and `MGMT_EV_INDEX_ADDED`, and turns connectable back on when it drops, after a power cycle or a dongle replug.
- **SDP record:** it registers a Serial Port record for its channel through the local SDP server (`/run/sdp`, which `bluetoothd --compat` provides). The record lives as long as that connection, so it goes away when `btconsole` stops. macOS needs it; Linux clients connect by channel number.

**Session process:**
- **The pty:** it opens a pty with a default 80×24 size, and forks the command (default `agetty --noissue {pty} 115200 xterm-256color`). The command gets the pty as its controlling terminal and stdio, in a new session.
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
- **Opening:** it sets the adapter's `Pairable` and `Discoverable` properties with matching timeouts.
- **Closing:** it watches `PropertiesChanged` for a device under the adapter whose `Paired` or `Bonded` turns true. It closes at the first one or at the timeout: discoverable and pairable off, agent unregistered. Paired devices are **not** marked trusted.
- **The trigger:** a long press of a key on one named evdev device, held for `--hold`. It takes the device with `EVIOCGRAB`, so that logind's power or reboot handling for that button doesn't fire. Devices with bus type Bluetooth or virtual are refused, so a paired AVRCP remote can't open pairing mode. `--now` opens pairing mode once from a shell.
- **LED:** it sets the LED's trigger to `timer` while open, and restores the previous trigger and brightness afterwards.

**Requirements:** no `CONFIG_BT_RFCOMM_TTY`, no `/dev/rfcommN`, and no BlueZ deprecated tools at runtime. `sdptool` isn't needed, and neither is libbluetooth: btconsole sends bluetoothd a fixed, pre-encoded record over its local SDP socket, and gets the socket definitions from `src/bt.h`.

## Possible later work

- **No `--compat`:** register the SDP record through `bluetoothd`'s D-Bus `ProfileManager1` instead. `bluetoothd` would then also own the RFCOMM listener and hand over connected sockets.
- **Window size:** pass the client's window size, which needs an in-band escape. RFCOMM has no such signal.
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
