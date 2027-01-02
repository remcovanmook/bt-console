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

## The daemon

```
            ┌──────────────── btconsole serve ────────────────┐
 RFCOMM ───▶│ transports: RFCOMM listener, L2CAP channel,      │──fork──▶ session (session.c)
 LE ───────▶│ the GATT service                                 │          pty, getty, kmsg,
            │ peers: every link and session, per device        │          access list, passkey
            │ forward: channels to localhost ports             │
            │ pairing: window, button, LED                     │
            │ control socket: pair, reload, remove, status     │
            ├──────────────────────────────────────────────────┤
            │ backend: own (mgmt + ATT)  │ bluetoothd (D-Bus)  │
            └──────────────────────────────────────────────────┘
```

**One process owns every link,** so it knows what each device has open on every transport, and the policies below are decisions in one place rather than negotiations between processes.

**One service, several transports,** like an inetd service that answers on TCP and UDP alike. The daemon delivers one console, with one set of features, and the transports only carry it. Whatever applies to a session applies on every transport or on none: the kernel log (`--kmsg`), the access list, the enrolment passkey, the bonded-only check, the idle and first-input timeouts, the window size, the ping and the link report. So does `--max-sessions`, which counts sessions on every transport together, 8 by default; the service's one-session rule is a limit of that transport, not a setting. A session can't tell which transport it runs on except from the link report. The only per-transport options are how each one listens: `--no-rfcomm`, `--channel`, `--no-sdp`, `--no-connectable` (RFCOMM); `--no-ble`, `--psm`, `--name` (BLE).

**One process, sessions forked.** The main process does everything that concerns the controller and the links, in one `poll()` loop (`src/ev.c`). Each session is a process of its own (`src/session.c`): a crash or a hang in one session takes nothing else down, and the getty gets a clean process to start from. For the GATT service the main process paces the session's output into notifications, without blocking: a session whose notifications can't go out yet waits on a timer.

**Port forwarding is in the main loop.** A client's control channel asks for each forwarded connection (`src/forward.c`, [FORWARDING.md](FORWARDING.md)), which runs on a data channel of its own, classic L2CAP, RFCOMM or LE L2CAP, relayed to a socket on localhost through bounded queues, without a process of its own: it has no pty and runs no command, only bytes. Data channels are reused for the client's next connections, and closed with its control channel. For `-R` the box listens on its localhost for the client and says `incoming` on the control channel for each connection; the client still opens the data channels. The peer table counts forwards as it counts sessions, on the link each one uses, for keeping a classic link up.

**The transports don't depend on the backend.** The RFCOMM listener, the L2CAP channel and the forward channel are kernel sockets under either backend. Only the GATT service differs: our own ATT server, or bluetoothd's GATT server.

**Configuration:** one source, `/etc/btconsole/btconsole.conf`, and the command line for tests and overrides. The units start `btconsole serve` with no options.

### The peer table

Every policy is a rule over one table (`src/peers.c`), with tests (`tests/peers-test.c`) that drive it through fake events and check its state after each one.

**What it holds,** for each device (by its identity address: the public address, which is also its LE address on our boxes):

- **links,** one per bearer (classic, LE): up since when, which side is central on LE, and who opened it as far as the daemon knows (the device, or the daemon itself). Links are the kernel's connections: the daemon learns of them from mgmt's Device Connected and Disconnected events and holds no descriptor for them.
- **sessions:** each with its process, transport (RFCOMM, L2CAP channel, service) and start time.
- **what is stored:** bonded or not, the key type for the link report, enrolled or not. Read from the key files when the device first appears, and again after a pairing or a removal.

**Its invariants,** checked by the tests after every event:

- every session belongs to a device whose link for its transport's bearer is up, or is ending;
- the sessions counted against `--max-sessions` are the sessions in the table, on every transport;
- a link the daemon has asked to drop isn't counted as up, and no new session starts on it;
- a device with nothing in the table (no link, no session) is forgotten, except what is stored.

**What it answers:** the status (`btconsole status`); whether a new session may start; which links nobody uses; and, for `drop` and `remove`, everything a device has.

**The policies,** each a small rule over the table:

- **Drop a classic link nobody uses.** macOS opens ATT over classic during a `btconsole` session, which keeps the link up after `~.`; a connection over LE would then run GATT over classic, where there is no LE credit-based channel. So when a device connects over LE while its classic link has no session or forward, after one has run on it, the daemon disconnects that link. A link no session has used is left alone: it may be the client's RFCOMM attempt in the same race. Otherwise an unused classic link goes after 30 s, not sooner: a client run again reuses the link, and a drop while it opens RFCOMM cuts it off.
- **ATT over classic is served** (own backend), though nothing of ours uses GATT there: a Mac that paired under bluetoothd asks for PSM 31 before RFCOMM, and drops the whole link when it is refused. The classic link it keeps up with it is what the previous policy drops.
- **Never connect out.** The own backend adds no device to the kernel's auto-connect list. Under bluetoothd, `PreferredBearer=last-used` (its default) puts a dual-mode device that connected over LE after a classic connection on that list (`device_update_last_used()` → `device_set_auto_connect()`), and the box then connects back to the client as central whenever it advertises (a Mac: every 10 s or so), a link on which macOS opens no L2CAP channel. So when the LE link of a paired device that isn't trusted goes down, the server takes it off that list (mgmt Remove Device). bluetoothd puts it back at the next LE connection, and the next disconnect takes it off again. A trusted device (a keyboard someone trusted on the box) stays on it; pairing mode never marks a device trusted. `PreferredBearer` itself is experimental in bluetoothd, so the server doesn't set it.
- **The service's one session,** and none next to the channel's: a check in the table.

### The backends

Chosen at startup: bluetoothd when it is there, else share. Own is taken only with `--backend own`, and only in a build that has it: `make OWN=1` compiles `src/own.c`, `src/gattd.c` and `src/sdp.c` in. A normal build has `src/own-none.c` in their place and refuses `--backend own`.

- **Own** (`--backend own`): the daemon owns one controller (`hci0`, or `--adapter`) through the kernel's management socket (`src/own.c`): settings, advertising, pairing, keys in `/var/lib/bluetooth` in bluetoothd's format, the SDP server on PSM 1 (`src/sdp.c`), and ATT on LE and on classic (`src/gattd.c`). One adapter: more would mean a GATT table, SDP records and keys per adapter, for a rare case on a box that is only a console. The adapter is the controller with that address: when it goes away and comes back under another index (a USB reset can renumber it), the daemon takes it up there. Whether advertising took, mgmt doesn't say: it accepts the advertisement before the kernel has sent the controller the commands. So the daemon reads the controller's answers to those commands on a raw HCI socket, and when one is refused it adds the advertisement again, up to three times; `btconsole status` says whether advertising is on.
- **bluetoothd:** `org.bluez` has an owner on the system bus (`src/bluez.c`). Everything that is bluetoothd's goes through it: the GATT application and advertisement (`GattManager1`, `LEAdvertisingManager1`), the agent, adapter properties, `Adapter1.RemoveDevice`. Connectable and the SDP record stay on the mgmt socket and `/run/sdp` (`bluetoothd --compat`). The links come from mgmt's events, read-only.

What a backend provides:

| | own | bluetoothd |
|---|---|---|
| the adapter, and its coming and going | mgmt index events | D-Bus `ObjectManager` |
| connectable, advertising | mgmt | mgmt; `LEAdvertisingManager1` |
| the GATT service, writes, notifications | own ATT server | `GattManager1`, `AcquireNotify`, `WriteValue` |
| pairing window, yes/no to a pairing | mgmt (`USER_CONFIRM_REPLY`, …) | `Agent1`, `Pairable`/`Discoverable` |
| keys: bonded?, key type for the link report | bluetoothd's files, written by us | bluetoothd's files |
| link up/down per device and bearer | mgmt events | mgmt events (read-only) |
| disconnect a device, remove a bond | mgmt | mgmt; `RemoveDevice` |

### The share backend

`src/share.c`: what the daemon runs on when there is no `org.bluez` on the system bus (no bluetoothd, or no D-Bus at all). The daemon is then one of the programs on an adapter that is shared through [btshare](https://github.com/remcovanmook/btshare), and owns nothing of it. It uses one adapter, `hci0` unless `--adapter` says otherwise, and waits for it when it is not there yet at start.

What btshare does for it:

| | share |
|---|---|
| the adapter, and its coming and going | btshare's join, and its events |
| connectable, advertising | btshare: an advertisement item, kept on air by the library; a record item makes the adapter connectable |
| the Serial Port record | a record item, in the SDP server that the programs share |
| the GATT service, writes, notifications | a GATT service item; whichever program holds the GATT server's place serves it, and a notification goes to one device (`bts_notify_to`) |
| pairing window, yes/no to a pairing | a pairing item: `allow` for the kernel's question, `store` before a key is kept |
| keys: bonded?, key type for the link report | `bts_device_keys`; the files are in `/var/lib/btshare`, and those in `/var/lib/bluetooth` are still read |
| link up/down per device and bearer | mgmt events, read-only, as under bluetoothd |
| disconnect a device, remove a bond | `bts_unuse`: the link goes if no other program uses the device; `bts_forget_links` for a removed device |

What stays the daemon's own: its listeners. The RFCOMM channel, the LE channel and the forwarding channels are kernel sockets that the daemon opens itself, as under the other backends, because the process of a session holds the connection.

What it does differently from the own backend, because the adapter is shared:

- **Nothing is switched off and no setting is forced.** The own backend removes every advertisement at start, answers every pairing on the adapter, and puts connectable back whenever it goes. Here btshare switches on what its programs need, and the daemon touches only its own advertisement, its own pairing window and its own records.
- **A link is ended only when nobody else uses the device.** The daemon records a use of every paired device that has a link, and the peer table's wish to drop an idle link takes that record back: the link ends if no other program has one.
- **The ATT connection is not closed** when a session on the service ends or a stranger lingers: other programs' services use it.
- **The pairing policy is the same, by other means.** The first device to pair closes pairing mode; the window stays three more seconds for the rest of its keys. A device that has keys already is refused: at the kernel's question where it asks, and before the key is stored where it does not. btshare takes a refused key out of the kernel and ends its link.
- **Only the daemon's own pairings count.** On a shared adapter any program that may use Bluetooth can open a pairing window, and a device it pairs has a key like any other. A stored key is what lets a device on the console, so the daemon keeps a mark for each device its own pairing mode let in: a sum of the device's key file as the pairing left it, in `/var/lib/btconsole/paired`. A device whose key file in btshare's directory has no mark that fits is refused on every transport, with a line in the log, and `btconsole devices` shows it without a console. Keys in bluetoothd's directory count as before: btshare's programs do not write there.
- **Device names** are noted in `/var/lib/btconsole/names` when a paired device connects, because btshare's key files hold keys only. `btconsole devices` lists the devices of both key directories.
- **The LE connection interval** is a wish stated to btshare, which gives the adapter the shortest that any program wants.
- **Not there:** GATT over classic Bluetooth (PSM 31), the thirteen RFCOMM channels that the own backend holds to refuse them the way bluetoothd does, and the same GATT handles as under bluetoothd. A Mac that knew the box from bluetoothd has to forget it and pair again; one that pairs with a box on this backend does not ask for any of them.

**If bluetoothd appears** on a box where the daemon runs without it, the two would fight over the adapter. The daemon watches for `org.bluez` to get an owner, logs it, and exits; the init system restarts it, and it starts on the bluetoothd backend. When bluetoothd goes away, the same in reverse. It never shares the controller with bluetoothd. With `--backend own` or `--backend share` given, it stays on that one. The keys stay in bluetoothd's format, and those in bluetoothd's directory are read on every backend, so a box that changes backend keeps its pairings. A Mac is the exception when the box changes to the share backend from either of the others: macOS remembers the handles of the GATT service, which the share backend has elsewhere, and asks for GATT over classic Bluetooth (PSM 31), which btshare does not serve. In a test with a Mac paired under the own backend, LE failed with "The handle is invalid" and RFCOMM did not open within 30 seconds, until the Mac forgot the box and paired again.

**The same GATT handles on both.** macOS caches a paired device's handles. Under bluetoothd the service is registered at fixed object paths in a fixed order, and the handle bluetoothd gave it is kept in `/var/lib/btconsole/ble-handle`; the own backend lays out its table as bluetoothd does (Generic Access, Generic Attribute, Device Information, then the service at that handle), so a Mac finds the console where it expects it on either.

### The control socket

Everything outside the daemon that wants it to do something goes through one Unix socket: the CLI, a button script, the init system's reload.

**Where:** `/run/btconsole/control`, in the daemon's runtime directory, mode 0750, owned by root. Where there is no `/run` the daemon uses `/var/run/btconsole/` (OpenWrt, where `/var/run` lives in `/tmp`); the CLI looks in the same two places, in the same order. `--control PATH` on both sides overrides it, for tests.

**Who:** the daemon checks the caller with `SO_PEERCRED`. Root may do everything. `version`, `status`, `scan` and `devices` are also open to one group, if `--control-group` names it: they change nothing. Nobody else gets an answer.

**The protocol:** the daemon greets with `btconsole VERSION protocol 1`; the client checks the protocol number, sends one request line, reads the answer and the daemon closes, except where noted. Plain text, so a script can use it too. A new request is a new word, existing requests keep their answers, and the protocol number goes up only if one has to change.

| Request | Answer | |
|---|---|---|
| `pair [SECONDS]` | `open`, then `paired ADDRESS` or `refused ADDRESS` (already paired), then `closed WHY` | opens the pairing window (default `--pairing-window`, 120 s), discoverable over LE only. The connection stays open for the events; closing it doesn't close the window, so a button script can ask and go |
| `pair-classic [SECONDS]` | as `pair` | the same, discoverable over classic too |
| `pair stop` | `closed` | closes it early |
| `on-demand [SECONDS]` | `on the air for N s` | puts the console on the air, where the daemon runs with `--on-demand` (`src/ondemand.c`). `on_air()` is the gate: the advertisement follows it, and `session_start()` and the forward channel's accept refuse while it is closed |
| `on-demand stop` | `off the air` | closes that early; open sessions go on |
| `reload` | `reloaded`, then a line per change; `restart needed: WHAT` for what can't change while running; `ignored (set on command line): WHAT` for what the command line sets again | reads the configuration again (below) |
| `remove ADDRESS` | `removed ADDRESS` or `unknown ADDRESS` | deletes the bond, ends the device's sessions and links |
| `drop ADDRESS` | `dropped ADDRESS sessions=N` | ends the device's sessions and links, keeps the bond |
| `status` | the backend, the adapter, the transports, pairing mode, and a line per device with its links and sessions (the peer table) | |
| `scan SECONDS [ADAPTER]` | `scanning ADDRESS` (the adapter's), `found ADDRESS public\|random RSSI HEX` for each device heard in the last 12 s and then as they are heard, then `done`; or `error WHAT` if the adapter goes away meanwhile | an LE scan, 1 to 120 s, on the share backend only: with bluetoothd, clients ask bluetoothd. The kernel tells of a device about once in each discovery round of ten seconds, so the daemon remembers one round for a scan that starts in the middle of it. Closing the connection ends it. A client that doesn't read its lines is closed, so that it can't hold up the daemon |
| `devices` | `devices`, then `device ADDRESS ADAPTER BONDED TRUSTED NAME` for each paired device | from the key files, which only root can read; not with bluetoothd |
| `version` | `btconsole vX.Y.Z` | |

An unknown request gets `error WHAT`.

**The CLI** is the front end: `btconsole pairing --now [-w SECONDS] [--classic]`, `btconsole devices remove`, `btconsole reload`, `btconsole status`, `btconsole drop NAME`. They take names, as the client does, and turn them into addresses before asking. `btconsole pairing --now` at a terminal waits for the window to close and sends `pair stop` on Ctrl-C; from a script (no terminal, or `--detach`) it returns as soon as the window is open, as the OpenWrt button script needs.

**Reload:** the configuration file is read again, strictly: an option it doesn't know rejects the whole reload, and nothing changes. `SIGHUP` is the same as `reload` (systemd's `ExecReload=`, procd's `reload_signal`, OpenRC's `reload`). What a reload changes, and what it can't:

- **At once, for new sessions:** the kernel log, the timeouts, the window size, `--max-sessions`, the session command. Sessions already open keep what they started with; none are ended to fit a lower limit. The access list and the passkey are read at each connection anyway.
- **At once, by reopening:** a transport turned on or off, `--channel`, `--psm`, `--name`, `--no-sdp`, `--no-connectable`, and the pairing button and LED. The listener, the SDP record or the advertisement is replaced; sessions on it go on.
- **Not while running:** `--adapter`, `--storage`, the control socket, and the backend. The answer says `restart needed`, and the daemon keeps the old value until it restarts.

**On the wire, fixed:** the ping, the link report, the size query and the kmsg markers, the keys' format and location, the RFCOMM channel (22), the L2CAP PSM (`0xc3`) and the GATT handles. Clients depend on each of them.

## RFCOMM and the sessions

```
 RFCOMM socket ──accept──▶ session process ──pty master/slave──▶ agetty → login → shell
 (one listener)            (one per client: poll() relay)
```

**Main process:**
- **Listening socket:** binds an RFCOMM socket on the channel, with `BT_SECURITY_MEDIUM`, which requires an encrypted link, and waits on it in the daemon's `poll()` loop.
- **Connections:** each accepted connection is checked for a bond (see Security below). If it passes, it gets a forked **session process**, up to `--max-sessions`; one device has all but one of them at most. A refusal is told to the client only if that takes no waiting: the daemon's loop never waits on a peer's socket.
- **Ping:** the session process first reads the client's first bytes, for up to 1 s. Every client sends a CR as soon as it connects, so that costs a session nothing; a Mac's come up to 340 ms after the RFCOMM channel opens, which is why it isn't shorter. A login message that has begun gets 2 s more for its rest, and the whole wait ends after 10 s however the bytes come. If the bytes are the ping marker (`ESC ] btconsole;ping BEL`), it consumes them, answers one line, `btconsole-pong host=… version=… uptime=… sessions=…`, and closes, without starting a login. To a device that hasn't entered the enrolment passkey yet it gives only `host=… enrolled=no`. Bytes that aren't a ping go to the session as its first input. After the pong the server waits up to 2 s for the client to hang up: on macOS a close can overtake the data. Reads are non-blocking, because after a quick hang-up RFCOMM can report POLLHUP with nothing to read and no EOF, and a blocking read() then hangs. The client falls back to an SDP query (L2CAP PSM 1, no root needed) to tell "box there, console not answering" from "nothing there".
- **macOS first connection:** on a first connection to a box macOS may run the client's SDP query on the wire and never call it back, apparently merged with its own lookup of the new device. The Mac client watches the device instead: when its service records are updated it carries on, and if the link has been up 1.5 s with no answer it asks again. The RFCOMM open is retried only after an outright failure or a dropped link, never on a timer: a retry while the first open was still being set up left a channel that carried nothing.
- **Connectable:** it sets the adapter connectable through the kernel's management API (`MGMT_OP_SET_CONNECTABLE` on `HCI_CHANNEL_CONTROL`). `bluetoothd` doesn't keep page scan on, and turns it off when pairing mode's discoverable timeout ends; without it the box answers "Host is down" even to paired devices. It also watches `MGMT_EV_NEW_SETTINGS` and `MGMT_EV_INDEX_ADDED`, and turns connectable back on when it drops, after a power cycle or a dongle replug. When the kernel answers "busy" (`MGMT_STATUS_BUSY`, typically bluetoothd's own changes right after a power-on or replug), it tries again a second later, up to 10 times.
- **Which adapters:** by default every adapter: the ones listed at startup (`MGMT_OP_READ_INDEX_LIST`) and any added later, so a USB dongle can be plugged in, pulled and replugged, under whatever `hciN` it gets. With no adapter at all it waits for one. `--adapter hciN` limits connectable to that index. `--adapter ADDRESS` limits it to that adapter, matched by address (`HCIGETDEVINFO`) whichever index it gets, and binds the RFCOMM listener to that address, so connections to other adapters aren't accepted.
- **SDP record:** a Serial Port record for the channel, for RFCOMM apps that look it up. btconsole's clients connect by channel number: the Mac client runs an SDP query first, which helps IOBluetooth open the channel, but carries on without the record. Under bluetoothd it is registered through the local SDP server (`/run/sdp`, which `bluetoothd --compat` provides) and lives as long as that connection, so it goes away when `btconsole` stops. On the own backend the daemon's SDP server has it.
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
- **Bonded devices only:** after `accept()`, `btconsole` looks for a stored key in `/var/lib/bluetooth/<adapter>/<peer>/info` (`[LinkKey]`, or the LE keys). Without one it closes the connection before any session starts. The check reads the files rather than asking bluetoothd over D-Bus, so it is the same on both backends.
- **Then a login:** the getty still asks for a user name and password.

## The kernel log (`--kmsg`)

With `serve --kmsg[=LEVEL]`, each connection, on every transport, also carries the kernel log, like a serial console with `console=ttyS0`: at the login prompt, in a session, whoever is logged in. It's for when userspace is broken (login fails, the disk is full, fork fails, the OOM killer runs), so the session process reads `/dev/kmsg` itself: no fork, no exec, no shell.

- **One reader per connection:** the session process opens `/dev/kmsg` after the ping check and the enrolment passkey, nonblocking, and polls it with the socket and the pty. Each open has its own read position, so connections don't share state. Nothing is opened for a ping.
- **New messages only,** from `lseek(SEEK_END)`, unless the client sent `ESC ] btconsole;kmsg-replay BEL` before its wake-up CR (`btconsole --dmesg`). The server looks for it while it waits for a ping (1 s) and, for a slow BLE link where it comes later, at the start of the client's first input. Then it reads from the oldest record kept, as fast as the link takes it: reading waits while the queue is full, and the kernel keeps the records meanwhile. After a boot that is 100 KB to 1 MB, a few seconds over RFCOMM, minutes over the BLE service. The replay is a client option because only the person connecting knows whether they want it. The server takes the marker out of the stream whether `--kmsg` is on or not.
- **The record:** `prio,seq,ts_usec,flags;text`, then ` KEY=VAL` lines. It prints `[%5lu.%06lu] text` with CRLF and drops the `KEY=VAL` lines. The level is `prio & 7` and is filtered on the server; all facilities are shown, so `echo x > /dev/kmsg` (user, warning) appears.
- **Whole lines between the session's output:** formatted lines go into an 8 KB queue. One goes out only between the session's own writes, never inside an escape sequence or a UTF-8 character (for at most 200 ms), and if the session's output stopped mid-line (`login: `), a CRLF is put in front, as the serial console's interleaving would look with the line finished. A line the link took only half of is finished before the session writes again.
- **The session's bytes come first:** a kmsg line is sent only while the link has less than 4 KB waiting (`SIOCOUTQ`; RFCOMM and L2CAP sockets give the room left instead, against `SO_SNDBUF`), and without blocking. Once caught up, a line that doesn't fit in the full queue is dropped. Losses, whether dropped here or overwritten in the kernel before they were read (`EPIPE`, counted from the gap in sequence numbers), show as `[kmsg: N lost]` before the next line.
- **The link's MTU:** an LE credit-based channel (the client's L2CAP channel) refuses any one write longer than the far end's MTU (`EMSGSIZE`), stream socket or not. The session reads it (`BT_SNDMTU`) and writes everything, its own output and kmsg lines, in pieces no longer than that.
- **No Telnet escaping:** Telnet (`telnet.c`) is only between the client and the serial adapters that speak it; the servers' stream is plain bytes.
- **After logout** the connection closes, as now: there is no state between sessions for the log to appear in (see Respawn below).

## Pairing mode

A headless box has no display or keyboard, so it can't do passkey or numeric-comparison pairing; only "just works" is possible. Pairing mode limits *when* that can happen. It is the daemon's (`src/pairing.c`), and opens on a `pair` request on the control socket (`btconsole pairing --now`) or a long press of the button, for `--pairing-window` seconds (120 by default). With `--on-demand` the button puts the console on the air instead.

- **While open,** the box is discoverable and pairable, and a device that asks to pair with "just works" is accepted. The first device that pairs closes it; so does the timeout, or `pair stop`. Paired devices are **not** marked trusted.
- **Discoverable over LE only:** classic stays connectable but not discoverable, and the LE advertisement carries the discoverable flag. A computer that does both then pairs over LE, with Secure Connections, and both sides derive the classic link key from it (cross-transport key derivation): one pairing gives keys for RFCOMM and for LE. Found over classic, Windows pairs over classic and asks for no LE key, so it can't use the service; and bluetoothd forgets a device bonded only over classic, classic key included, once an LE link from it drops (`device_bonding_complete()` makes it temporary). `--classic` (`pair-classic`; the server's `--pairing-classic` for the button) makes the adapter discoverable over classic too, for devices without LE; so does pairing mode when the console isn't offered over LE (`--no-ble`).
- **Falls back to classic** when nothing would find the box over LE: the console isn't offered over LE, or the box isn't advertising it (bluetoothd refused the advertisement, or the own backend's was refused, as on a controller without LE). The log says which.
- **Always refused:** legacy PIN and passkey entry, and a device that has keys already: "just works" doesn't pair again with a device the box knows (`JustWorksRepairing = never`, bluetoothd's default, and the own backend's rule). The daemon sees the failed attempt (`MGMT_EV_AUTH_FAILED`) and says what to do: `btconsole devices remove`, then pair.
- **Own backend:** bondable through mgmt, discoverable through mgmt only with `--classic`, and the advertisement's flags say LE General Discoverable while the window is open; it answers the kernel's User Confirmation Request itself, yes only while the window is open.
- **bluetoothd:** an `org.bluez.Agent1`, registered as the default agent only while the window is open. It accepts `RequestConfirmation` and `RequestAuthorization`, only from bluetoothd's unique bus name, and refuses `AuthorizeService`, i.e. untrusted devices using other profiles. It sets the served adapters' `Pairable` (and with `--classic`, `Discoverable`) with matching timeouts, registers the advertisement again with `Discoverable` true while the window is open (the property bluetoothd reads at registration, BlueZ 5.62's; registered anew only once bluetoothd has answered the unregistering, since before that it refuses the path as one it has already, and keeps the old advertisement), and watches `PropertiesChanged` for a device whose `Paired` or `Bonded` turns true.
- **The button:** a long press of a key on one named evdev device (`--button DEV[:KEY]`), held for `--hold`. The daemon takes the device with `EVIOCGRAB` (unless `--no-grab`), so that logind's power or reboot handling for that button doesn't fire. Devices with bus type Bluetooth or virtual are refused, so a paired AVRCP remote or a program on the box can't open pairing mode. A device that is missing or goes away is looked for again every 10 s.
- **Each platform's pairing,** and what happens to a device paired over classic only: [PAIRING.md](PAIRING.md).
- **LED:** `--led NAME` sets the LED's trigger to `timer` while the window is open, and restores the previous trigger and brightness afterwards.

**Requirements:** no `CONFIG_BT_RFCOMM_TTY`, no `/dev/rfcommN`, and no BlueZ deprecated tools at runtime. `sdptool` isn't needed, and neither is libbluetooth: btconsole has a fixed, pre-encoded record, which it sends bluetoothd over its local SDP socket or serves from its own SDP server, and gets the socket definitions from `src/bt.h`.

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

All three clients connect to RFCOMM channel 22 directly, or over LE where that wins the race ([BLE.md](BLE.md)), answer the server's size query for the terminal, and quit on `~.` at the start of a line. Escape sequences in what is typed (arrow keys, the terminal's own replies) don't count as typing for `~.`.

- **Linux** (`btconsole NAME`, in `src/btconsole.c`): with several adapters it connects from the one paired with the box; `-i hci1` picks one. It looks names up among the paired devices through BlueZ over D-Bus; without bluetoothd it knows only addresses and the hosts file.
- **macOS** (`macos/src/btconsole/main.swift`, IOBluetooth): `/dev/cu.<name>` doesn't work on macOS 26: the port opens but no channel is ever set up. The client opens the channel itself; the header of the Swift file lists what macOS 26 needs for that. macOS asks once per terminal app for Bluetooth access. `-vv` (or `BTCONSOLE_DEBUG=1`) traces the SDP query and channel open. `--probe NAME` prints the prompt and exits. The first connection after the box restarted can time out ("no RFCOMM connection within 30 s"); the next one works.
- **Windows** (`windows/btconsole.c`): Winsock's Bluetooth sockets, so no COM port. It runs the console in its VT modes, so Windows Terminal and the console window (Windows 10 1809 or later) handle what a Linux console sends. `-vv` (or `BTCONSOLE_DEBUG=1`) says what is tried and why it failed, never what is typed; `BTCONSOLE_DEBUG_KEYS=1` traces each key event and what is sent, passwords included. The release builds aren't code-signed, so Smart App Control blocks them.
- **Other clients:** anything that speaks the Serial Port Profile should work, such as `rfcomm connect hci0 ADDRESS 22` with `screen /dev/rfcomm0`, or Android serial-terminal apps. Most terminals report their size at the start; kitty, foot, ghostty and other terminals with "mode 2048" follow resizes too. Otherwise the session stays at 80×24: run `stty rows N cols M`. A client that isn't a terminal (a script) sees the size queries as escape codes: `btconsole serve --no-winsize` turns them off.

## The console over BLE

The daemon serves the console over Bluetooth Low Energy too, with the same session (`src/session.c`) and device management; the client reaches it the same way it reaches RFCOMM. [BLE.md](BLE.md) describes both. The choices that aren't obvious:

- **One client, two transports, raced carefully.** `btconsole NAME` opens RFCOMM and the L2CAP channel at once, as happy eyeballs does for IPv6 and IPv4, but a losing Bluetooth attempt isn't free: subscribing to the GATT service starts a session on the server (which then withdraws its advertisement and drops other centrals), an attempt on a transport that isn't paired can make the OS ask to pair, and both attempts share one radio. So:
  - **only the two streams race,** RFCOMM and the L2CAP channel. The LE side reads the service's characteristics to find the PSM but subscribes to nothing; the service is used only once RFCOMM has failed too, or for a box with nothing else (`src/gatt.c`, `probe`);
  - **the L2CAP channel starts first,** being the quicker, where it has won for this box before (the hosts file has its time) or, with no history, where the box is known over LE; RFCOMM first only where RFCOMM alone has won. Not simply the last winner: the one started first nearly always wins, so that would keep whichever happened to. The other starts after a head start, or at once when the first fails. The head start is half as long again as this box's time to connect over the first, smoothed, kept between 0.25 and 0.75 s; with no history 0.5 s. Both transports share one radio, which takes turns between a classic page and an LE connection attempt, so the head start lets a quick first finish alone; past 0.75 s the first is slow anyway, and the second is the quicker way in;
  - **the first open, encrypted stream wins,** and the loser is closed (its socket, its pending connection, `cancelPeripheralConnection` on macOS) before the wake-up CR goes to the winner. A loser that reached the server gets no session; the daemon drops a link nobody uses;
  - **the hosts file remembers** the winner and the times (`src/hosts.c`), one line per box with `classic=` and `le=` (on macOS the CoreBluetooth ID). Options for serial adapters mean LE only: nothing races.
  - **macOS with a classic link up** would reach the service over classic, where the L2CAP channel can't exist: it takes RFCOMM. **Windows** has no scan and no L2CAP channel in its desktop GATT functions: RFCOMM, and the service only with `--no-rfcomm` or without a classic address. No fallback: an LE link from a Windows PC paired over classic only is refused, and when it drops, bluetoothd on the box forgets the PC, classic key and all.
  
  On Linux it is one `poll()` loop over non-blocking connects (`race()` in `src/btconsole.c`); on macOS IOBluetooth and CoreBluetooth on one run loop.
- **The Linux client speaks ATT itself** on an L2CAP socket, not through bluetoothd's GATT client. bluetoothd picks the bearer for a dual-mode device by itself (and picks BR/EDR for a box it paired with that way), its write sockets give no backpressure, and a box without bluetoothd would have no client at all.
- **Under bluetoothd the server goes through it:** the kernel gives the ATT channel of an incoming LE connection to whoever listens on it, and that is bluetoothd, which also owns pairing and the GATT database every central expects. On the own backend the daemon listens there itself.
- **The Nordic UART Service** for the server, not a UUID of our own: every BLE terminal app knows it.
- **Writes arrive as method calls** under bluetoothd (`WriteValue`), not through a socket from `AcquireWrite`: a call says which device wrote, a socket doesn't.

## Link report and access list

**Link report:** each server works out how a link is protected when a session starts (`src/link.c`): whether it is encrypted, from the kernel (`HCIGETCONNINFO`); Secure Connections or legacy, and Just Works or authenticated, from the key type stored for the device (by bluetoothd or the own backend); and over LE the key size (`BT_SECURITY` on the socket). On a classic link the key type isn't enough, because a link with a P-256 key still gets E0 when one of the controllers has no Secure Connections over Classic. The kernel has no call that tells which cipher a link has, but the controller says it in its Encryption Change event, so the server keeps a raw HCI socket open on each adapter and remembers that by connection handle. The client opens one before it connects. A classic link counts as Secure Connections only when AES-CCM was seen, and as legacy when E0 was; for one that was encrypted before the server started, neither is claimed. A link whose key was given to both sides ([LINK-KEYS.md](LINK-KEYS.md)) gets `key=given`: the server makes the key from the secret again and compares it with the stored one. The server sends the report as `ESC ] btconsole;link link=… encryption=… keysize=… mitm=… cipher=… key=… BEL` before anything else, and appends the same fields to the pong. The clients take the sequence out of the output (`src/linkreport.c`, and a copy in each Swift client), add what their own system tells them, and print one line or a warning. A terminal that gets the sequence anyway ignores it.

**Access list:** `src/access.c` reads `/etc/btconsole/access` in the session process, at each connection, before the enrolment passkey. The whole file is parsed every time; a line that doesn't parse refuses everyone, so a mistake can't let anyone in. For a line with user names, the session process asks the name itself on the pty (canonical mode, so the line discipline does the editing), checks it, and execs `login -p NAME` (`login -p -f NAME` for `nopasswd`); a name that isn't allowed gets the same `Login incorrect` as a wrong password. The device's address is what it goes by: the sessions need an encrypted link, and a device using a bonded device's address can't encrypt it without that bond's key.

## Key logins

**Not ssh.** No ssh transport runs: the session's confidentiality and integrity are the Bluetooth link's, from pairing. What is borrowed from ssh is its public key authentication framework, so that nothing new needs to be set up: the user's `authorized_keys`, the user's keys and agent, and the SSHSIG signature format. [SECURITY.md](SECURITY.md#key-logins-ssh-keys-not-ssh) has what follows from that.

`src/auth.c` (the box), `src/clientauth.c` (the clients: Linux and Windows, and macOS through a Swift bridging header), `src/sshkey.c` (both). The exchange goes in-band on the console, as `ESC ] btconsole;auth MSG BEL`, and as `auth MSG` lines on the forwards' control channel:

```
client: auth user=NAME explicit=0|1 [key=BLOB]     (forwarding: want=L|R|LR first, and rev=2;
                                                    the console: forward=1 when forwards follow)
box:    link REPORT                                (forwarding, to rev=2: how the link is protected)
box:    auth challenge nonce=HEX addr=BOX          the key would log in: sign
        auth no                                    it wouldn't: the next key, if any
        auth off                                   keys aren't taken here
client: auth sig=SIG | key=BLOB | none
box:    token TOKEN                                (forwarding, to rev=2: for the client's console)
box:    auth ok                                    (forwarding: password, no wrong password, refused WHY)
client: auth via=TOKEN                             (the console, after none: its forwards logged in)
box:    auth ok via=forward
```

- **The client initiates;** the box announces nothing. The console's first bytes are the `auth` sequence, the kernel log's marker (`--dmesg`), a ^U, then the wake-up CR. The box reads them in the window in which it looks for a ping, and takes out everything up to the CR, as it always took out the CR. A client that sends no `auth` gets the session as before, with the same timing.
- **A box before 0.7** hands those bytes to its getty, as a typed user name: the ^U kills that line, so the CR gets a fresh `login:` prompt (and `login`'s password prompt flushes what was typed ahead). The tty echoes the message and erases it again; past a line's width, a line or two of it stays on the screen.
- **One challenge per key, only for one that would log in:** the access list allows the user from this device over this link, the key is in the user's `authorized_keys`, the account isn't locked. A challenge stands for 60 s (an agent's confirmation, a FIDO touch); the box waits 10 s for the next key. At most 6 keys.
- **What is signed:** ssh's SSHSIG over `string "btconsole-auth-v1", string purpose ("console" or "forward"), string nonce, string box address, string user`, in the `btconsole` namespace, by the key or by ssh-agent. Ed25519 with Monocypher, P-256 with micro-ecc (`src/vendor/`), both vendored: the static builds have no OpenSSL. FIDO keys' flags are checked as sshd checks them (`no-touch-required`, `verify-required`).
- **After a key:** the session execs `login -p -f NAME`. Without one, an explicit user gets `login -p NAME`, a `key` line is refused, `nopasswd` logs in, and an implicit user gets the name prompt as before.
- **The console and the forwards:** the box's forward login runs in the daemon's event loop; the console's session is a process of its own, forked before that login ends. The daemon keeps a note per control channel in `/run/btconsole/logins` (root's alone; `pending USER`, `in USER TOKEN` or `refused USER`). A console that would ask a password for the user a control channel of the same device is logging in as waits for it. When that channel is logged in, the box has given it a token (32 hex digits, `token …`, before `auth ok`); the client's console presents it (`auth via=TOKEN`), and the box goes by the channel's login (`auth ok via=forward`). The token is good once, and it is what says that the console belongs to the same client as the control channel: the device's address alone would let in every user of a computer. A client that says `forward=1` gets that wait even before its control channel is up (up to 10 s for its note to appear). A login the box refuses leaves a note that says so (`refused`), and the console goes on at once; the time for a first key at the prompt begins when the login phase ends; a console that presents no token within 5 s of the channel's login, or whose device has a logged-in channel without one, logs in on its own.
- **Since 0.7.2, for a client that says `rev=2`** in its first control-channel line: the `link` line (the report a console gets, [the link report](#link-report-and-access-list), before any answer to a key or a password, so that the client can say how the link is protected, or warn, first) and the token. A client from before sends no `rev=`, gets neither, and its console logs in by itself beside its forwards: its password is asked a second time. A box from before sends neither and logs the console in by the device, as it did.
- **The link report carries the box's address** (`addr=`), in the pong, at the start of a session and in the `link` line. macOS tells a program no address for a Bluetooth LE device, so its client compares this one with the address it has for the box (the hosts file's, or a paired device's): another address ends the connection before any login, and the same address is what a key login's challenge must name. A device that lies about its address isn't caught by this.
- **The clients:** one implementation in C (`src/clientauth.c`, `src/sshagent.c`, `src/sshkey.c`), built into all three; the Mac's Swift calls it through `macos/src/bridge.h`. The agent: `SSH_AUTH_SOCK` on Linux and macOS, the `\\.\pipe\openssh-ssh-agent` pipe on Windows. Key files: OpenSSH's `openssh-key-v1` (unencrypted) and PEM `EC PRIVATE KEY`; an encrypted file only through the agent. The forwarding password is read without echo: termios on Linux, `readpassphrase(3)` on macOS, `ReadConsoleW` with echo off on Windows (the console mode is restored on ^C).
- **The password for forwarding** is checked in a child: `unix_chkpwd USER nonull` with the password on stdin, as root (`src/passwd.c`), or, without it, `/etc/shadow` with `$6$`, `$5$` and `$1$` (`src/crypt.c`). The child waits 3 s before it says no.

## Hardware

**Servers:**

| Board | Bluetooth | OS / kernel | Pairing button |
|---|---|---|---|
| FriendlyELEC NanoPi R76S (RK3576) | on-board Realtek RTL8822CS, UART (`hci_uart_h5`) | Debian 13, vendor 6.1 | `gpio-keys` `BTN_1` |
| Banana Pi BPI-R4 (MT7988A) | RTL8851BU USB stick (`btusb`; needs `usb-modeswitch` to leave its "driver CD" mode) | Debian 13, 6.18 | WPS button (`gpio-keys` `KEY_RESTART`), LED `blue:wps` |
| x86 PC | Intel BE200; a CSR USB dongle | Ubuntu, 7.0, BlueZ 5.85 | none |

**Clients:** Linux (BlueZ 5.72 and later), macOS 26, Windows 11 in Windows Terminal.

[BLE.md](BLE.md#troubleshooting) lists the controllers with known problems over Low Energy.
