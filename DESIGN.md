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
- **Listening socket:** binds an RFCOMM socket on the channel, with `BT_SECURITY_MEDIUM`, which needs an encrypted link and so a paired device. It waits in `poll()` on that socket, a `signalfd` (`SIGCHLD`, `SIGTERM`, …) and the mgmt socket.
- **Connections:** each one gets a forked **session process**, up to `--max-sessions`.
- **Connectable:** it sets the adapter connectable through the kernel's management API (`MGMT_OP_SET_CONNECTABLE` on `HCI_CHANNEL_CONTROL`). `bluetoothd` doesn't keep page scan on, and without it the box answers "Host is down" even to paired devices. It also watches `MGMT_EV_NEW_SETTINGS` and `MGMT_EV_INDEX_ADDED`, and turns connectable back on when it drops, after a power cycle or a dongle replug.
- **SDP record:** it registers a Serial Port record for its channel through the local SDP server (`/run/sdp`, which `bluetoothd --compat` provides). The record lives as long as that connection, so it goes away when `btconsole` stops. macOS needs it; Linux clients connect by channel number.

**Session process:**
- **The pty:** it opens a pty with a default 80×24 size, and forks the command (default `agetty --noissue {pty} 115200 xterm-256color`). The command gets the pty as its controlling terminal and stdio, in a new session.
- **The relay:** it relays bytes between the socket and the pty master in a blocking `poll()`.
- **Holding the slave:** it keeps its own descriptor to the pty slave, so the master doesn't report a hangup while nobody else has the slave open. `login`'s `vhangup()` hangs that descriptor up too; when the master then reports a hangup, the session process reopens the slave. The Bluetooth link never sees the hangup.
- **When the command exits** (logout): it sends any remaining output and closes the connection.
- **When the link drops:** it sends `SIGHUP` to the command's session.

**Security:**
- **Paired devices only:** only devices with an encrypted link get a prompt, which in practice means paired ones. With the adapter connectable but not pairable, an unknown device can't get in.
- **Then a login:** the getty still asks for a user name and password.
- **`bt-pair-window`:** it opens a short pairing window with a "just works" agent, for boxes with no way to confirm a passkey.

**Requirements:** no `CONFIG_BT_RFCOMM_TTY`, no `/dev/rfcommN`, and no BlueZ deprecated tools at runtime. `sdptool` isn't needed: the record is registered with libbluetooth directly.

## Possible later work

- **No `--compat`:** register the SDP record through `bluetoothd`'s D-Bus `ProfileManager1` instead. `bluetoothd` would then also own the RFCOMM listener and hand over connected sockets.
- **Window size:** pass the client's window size, which needs an in-band escape. RFCOMM has no such signal.
- **Respawn:** optionally restart the getty after logout instead of disconnecting.
