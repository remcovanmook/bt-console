# Port forwarding

`btconsole -L` reaches ports on a box's localhost over Bluetooth, and nothing beyond it, with ssh's options but not ssh: the forwards go over the Bluetooth link, protected by its encryption alone ([SECURITY.md](SECURITY.md#key-logins-ssh-keys-not-ssh)). It's for when the box's network is down, or the box has none: a shell over ssh, a web UI, a file of a few megabytes. `btconsole -R` is the other way round: a port on the box's localhost that reaches one on the laptop's, for a package manager on the box to fetch through a proxy on the laptop.

```bash
# on the box, once: this laptop may reach ssh and the web UI
sudo btconsole devices allow "Kim's MacBook" --forward 22/tcp,443/tcp

# on the laptop
btconsole -L 2222:22 -L 8443:443 nanopi
ssh -p 2222 kim@localhost        # in another terminal
```

`btconsole -L` opens the console, as `btconsole nanopi` does, with the forwards beside it, over the same link; they end with it. Each `-L LOCAL:REMOTE` listens on 127.0.0.1 port LOCAL and carries every connection to port REMOTE on the box's localhost; `-L LOCAL:REMOTE/udp` does the same for UDP, for each program that sends to it; `-L 22` is `-L 22:22`. Before the console starts, each one is named on stderr:

```
[btconsole] 127.0.0.1:2222 -> nanopi port 22/tcp
```

- **`-L 0:22`** takes a free local port: the line above says which.
- **`-N`** (`--no-console`): the forwards only, until interrupted (`^C`). Once they're up, each `-L`'s local port goes to stdout, one a line, in order, for a script: `port=$(btconsole -N -L 0:22 nanopi | head -1)`.
- **If the forwards' control channel closes** (the box restarts, or turns forwarding off), the console goes on and says `forwarding stopped`.

## Logging in

Forwarding logs in as a user, as the console does, in all three clients: `btconsole kim@nanopi -L 2222:22`, `-l kim`, or your own user name.

- **With a key** from the user's `~/.ssh/authorized_keys` on the box ([README](../README.md#keys)): nothing is asked.
- **Else with the user's password,** which the client asks on its terminal, as ssh does: `kim@nanopi's password (for forwarding): `. The box checks it with PAM's `unix_chkpwd` where there is one (Debian, Ubuntu, Fedora, Alpine with linux-pam), else against `/etc/shadow` (`$6$`, `$5$` and `$1$`, as on OpenWrt). 3 tries, 3 seconds after each wrong one; a locked or expired account is refused. The rest of the system's PAM stack (2FA, LDAP) isn't run: a box that needs it can make the user's line `key`.
- **Beside a console,** the forwards log in first, before the console takes the terminal; the console then goes by that login and asks nothing more. While the password is asked, the client goes on answering the box, so taking your time is fine: the box gives a login 2 minutes.
- **`-N` from a script** needs a key: with no terminal to ask a password at, the client stops with `not logged in`.
- **Nothing to forward, nothing asked.** If the device's lines give no `forward=` and only `-L` is wanted, the box says `nothing to forward for this device` before any key or password.
- **Clients before 0.7 don't log in,** so a box from 0.7 on refuses their forwards (`not logged in`); their console works as before. A client from 0.7 on forwards to an older box the old way.
- **The link first.** Before it signs anything or asks the password, the client says how the link is protected, as a console does before its login, or warns that it isn't: with `-N` there was nothing to say so before 0.7.2.
- **A 0.7.0 or 0.7.1 client with a box from 0.7.2:** its forwards work as before, but its console doesn't go by their login any more (that takes the token a 0.7.2 client is given, [SECURITY.md](SECURITY.md)): it logs in by itself, so a password is asked a second time. With a key nothing changes.

## From the box: -R

```bash
# on the laptop: a proxy on 127.0.0.1:3128 (any HTTP or SOCKS5 proxy), and
btconsole -R 3128 nanopi

# in the console on the box
export http_proxy=http://127.0.0.1:3128 https_proxy=http://127.0.0.1:3128
apt-get install wpasupplicant     # or opkg, apk, dnf: anything that takes a proxy
```

Each `-R BOX:LOCAL` has the box listen on its localhost port BOX, 127.0.0.1 and ::1, and carries every connection there to port LOCAL on the client's localhost (127.0.0.1, or ::1 if nothing answers there); `-R 3128` is `-R 3128:3128`. Once the box listens the client says so:

```
[btconsole] nanopi port 3128/tcp -> 127.0.0.1:3128 here
```

- **TCP only, and ports 1024 and up on the box.** The client checks both before it connects.
- **A port that is taken on the box fails the client.** `btconsole` says `nanopi refused it: port 3128 is in use on the box` and exits with status 1, the console with it; nothing listens in its place. So does a box whose `btconsole serve` predates `-R`.
- **No `forward=` needed.** The box makes no connection of its own: it only listens on its localhost, and every connection goes to a port the client named on the client's own machine. Any user who [logs in](#logging-in) on the control channel may ask.
- **Anyone on the box can use the port** while it is up, as with `ssh -R`: every local user and program can connect to 127.0.0.1:3128 there. What it reaches is what LOCAL serves on the client: a proxy there gives the box the client's network.
- **The port closes with the control channel:** at `~.`, `^C`, or when the client goes out of range. `btconsole status` on the box lists it as `forward listen peer=... port=3128/tcp`.
- **Combined with `-L`** in one command, and with `-N` for the forwards only. Over the same channels as `-L`, LE included.

The proxy is the client side's business: btconsole carries bytes and has none of its own. Squid, tinyproxy, or `ssh -D 1080 somehost` (SOCKS5: `ALL_PROXY=socks5h://127.0.0.1:1080` for curl) all work.

## What may be forwarded

- **Localhost only.** The box connects to 127.0.0.1, and for TCP to ::1 if nothing answers there, never anywhere else: neither the request nor the access list has a field for a host. There is no `-D` (SOCKS): it would make the box a way into whatever network it sits on. (`-R` is outside this: see above.)
- **Only what the access list gives.** The line the user logs in by, in `/etc/btconsole/access`, carries the ports that user may reach from that device, as `forward=22/tcp,51820/udp`, next to its other options ([README](../README.md#access-list)). `btconsole devices allow WHO --users kim --forward PORTS` writes it; `--noconsole` gives forwards and no console. A `*` line may carry them too, for every device without a line of its own.
- **Before 0.7 the ports went with the device** (`DEV  -  forward=22/tcp`). Such a line gives nothing now; make it `DEV  kim  noconsole forward=22/tcp`.
- **Nothing without a line that says so.** Unlike the console, no access list means no forwarding, and a line without `forward=` grants none: a login and a port are different things to give a device.
- **The same rules as for sessions:** only bonded devices get as far as asking, over an encrypted link; `sc` and `mitm` on the device's line apply to forwards too; the file is read at each request, and a line that doesn't parse refuses everyone. The box logs each forward it opens or refuses, with the device and the port.
- **Confidentiality is the protocol's own.** ssh and https encrypt end to end. Plain HTTP to a web UI is protected only by the Bluetooth link's encryption, which is as strong as the pairing (legacy pairing and E0 are weak). Where that matters, forward WireGuard and run anything over it; `sc` on the device's line keeps out links paired without Secure Connections.

## WireGuard

`forward=51820/udp` on the device's line, `btconsole -L 51820:51820/udp nanopi` on the laptop, and `Endpoint = 127.0.0.1:51820` for the box's peer in the laptop's WireGuard configuration. That gives a full IP path to the box with WireGuard's own cryptography, whatever the pairing. Set WireGuard's MTU to 1420 or less.

## How it works

```
 laptop: ssh ── TCP 127.0.0.1:2222 ── btconsole -L ══ Bluetooth (BR/EDR or LE) ══ btconsole serve ── TCP 127.0.0.1:22 ── sshd
```

- **The forwards go over the console's link.** The console's race decides it ([BLE.md](BLE.md)): if its LE L2CAP channel won, the forwards' channels are LE credit-based channels on the same LE link; otherwise classic ones. Windows has no LE L2CAP channels, so its forwards are over RFCOMM whichever way its console went. With `-N` there is no race: the Linux and Mac clients go over LE where the box's LE channel has worked before (the hosts file's `last=l2cap`) or with `--no-rfcomm`, else over classic, and the Mac over classic whenever a classic link to the box is up already. If the control channel doesn't come up that way, they try the other once (not with `--no-rfcomm` or `--no-ble`). Windows goes over RFCOMM.
- **A control channel,** for as long as the client runs, which [logs in](#logging-in) first: the client's first line is `auth want=L|R|LR rev=2 user=NAME key=…`, and the same exchange as the console's ([DESIGN.md](DESIGN.md#key-logins)) follows as lines, with `password`, `password=BASE64` and `refused WHY` added. To `rev=2` the box first says how the link is protected (`link …`, which the client prints, or warns about, before it signs anything or asks a password), and with the login gives a `token …` that logs in the console of the same `btconsole`. Until it ends in `auth ok`, the box answers `open` and `listen` with `no ID not logged in`.
- **The channel itself:** classic L2CAP on PSM 0x1001 from Linux, RFCOMM on channel 23 from macOS and Windows, or LE on PSM 0xc5 from Linux and macOS when the console is over LE (`forward-psm`, `forward-channel` and `forward-le-psm` in the [settings](../README.md#settings); 0 turns any of them off; `btconsole --forward-psm` or `--forward-channel` on the client to match). When it closes, the box closes the client's data channels, and `btconsole -N` ends. The box sends `ping` on it every 15 seconds and the client answers `pong`; a control channel silent for 40 seconds is closed, as one whose client has gone without closing it.
- **Each forwarded connection on a data channel of its own.** The client asks `open ID tcp 22`; the box checks the access list, connects to the port, and answers `ok ID CH`, an L2CAP PSM (0x80 to 0xff over LE) or RFCOMM channel it listens on for that one channel, or `no ID` and why, which the client prints. A link carries many channels, each with its own flow control (ERTM for classic L2CAP, credits for RFCOMM and LE), so a slow copy doesn't hold up an interactive session.
- **Data channels are reused, not closed,** until the client ends: macOS takes the other channels to a device down when one of them closes. When a connection has finished, its channel waits for the next one: `open ID tcp 22 CH` asks for it by number, and the box answers `ok ID CH` at once. The pool grows to the most connections open at the same time. The Mac client opens new ones one at a time: IOBluetooth loses an RFCOMM open issued while another to the same device is pending.
- **The end of a connection is said on the control channel:** `end CH BYTES` from each side when it has sent its last byte, with how many it sent on that channel; the receiver passes on exactly that many, then the end (a TCP half-close). `reset CH` says that side's local connection failed: the other stops sending. A channel is free again once both ends have said `end`.
- **`-R` turns the asking round.** The client asks `listen ID tcp 3128`; the box answers `ok ID 0`, or `no ID` and why. For each connection to that port the box says `incoming CH 3128`, CH a new data channel it listens on or an idle one of the client's; the client connects to its own localhost and opens CH, or says `accepted CH` for an idle one, or `refuse CH` and why, which closes the connection on the box. `refuse CH channel CH is busy` doesn't: the box offers the connection again on a new channel. Nor does an `open` that names the idle channel the box has just offered (both asked for it at once): the `open` has it, and the box offers the `-R` connection on a new channel. The client opens every data channel, either way round.
- **A data channel carries the bytes:** TCP's as they are, and each UDP datagram behind its length (2 bytes, big endian), so that datagram boundaries don't depend on the transport.
- **On the box** it is part of `btconsole serve`'s main loop, on either backend: no session process, no pty. `btconsole status` lists the control channels and each data channel (device, channel, state, and for an open forward its port, the mode, queued bytes, datagrams dropped), and the device's line counts them as `forwards=N`. A client's classic channels keep the device's classic link up as a session does; once the last one closes, the link is dropped like any other unused one: after 30 seconds, or when the device connects over LE.
- **The session's end is said in its output.** When the session's program exits, the box sends `ESC ] btconsole;end BEL` as its last bytes (terminals ignore it). macOS doesn't report an RFCOMM channel closing while other channels to the device stay open, the forwards' among them: the Mac client ends on this instead.
- **The relays never block.** Each end reads its socket and queues toward the channel. For TCP the queue is bounded (256 KiB) and reading stops while it is full; TCP's own flow control does the rest. For UDP the oldest datagram that hasn't started going out is dropped, and the box logs how many when the forward closes. From the channel: with flow control (ERTM, RFCOMM) a full queue stops reading it and the sender is held back; in L2CAP basic mode (what a peer without ERTM gets) the kernel drops what a reader leaves, so the relay reads on and gives up the connection past 4 MiB.
- **A UDP forward ends** after 5 minutes without traffic.

## Throughput

Measured between two Linux adapters on one host, a CSR-clone USB dongle and an Intel controller, both EDR 2 Mbps, in ERTM with 4096-byte packets:

| | |
|---|---|
| 5 MB through TCP, checked with SHA-256 | 1.27 Mbit/s |
| `iperf3` through a TCP forward, each way | 1.25 / 1.26 Mbit/s |
| UDP, 1200-byte datagrams offered at 2.4 Mbit/s | 78% echoed back, none corrupt |

From a MacBook (macOS 26) over RFCOMM to the Intel controller, 5 MB through TCP, checked with SHA-256, took 75 to 82 seconds: about 0.5 Mbit/s. Toward the box, 3 MB from a MacBook over RFCOMM took 25 seconds, about 1 Mbit/s, and four copies at once shared about that (1.03 Mbit/s in all). With a Magic Mouse and Magic Keyboard connected to the MacBook as well, the same 3 MB took 43 seconds (0.56 Mbit/s): their links take the Mac's airtime. Over LE the same 3 MB took 47 seconds (0.51 Mbit/s), at the 15 ms the box asks for: a Mac sends at most five packets per connection event, about 1000 bytes on average ([BLE.md](BLE.md#the-connection-interval)), and four copies at once shared that, as do two clients to the same box, or two boxes, at about the same total. The shares aren't even: the copy that started first takes most of it. From a BPI-R4 to the i1340P's Intel controller over classic L2CAP, four 3 MB copies at once took 53 seconds, 1.8 Mbit/s in all. All of a device's RFCOMM channels share one link, so a datagram waits behind a running copy: 2 to 5 seconds during a download, against well under a second over L2CAP.

Over LE, 2 MB through TCP from the box, checked with SHA-256, at the connection interval the box asks for (15 ms, [BLE.md](BLE.md#the-connection-interval)): to a MacBook 0.39 Mbit/s (0.20 at macOS's own 30 ms), from a BPI-R4 (MediaTek) to an Intel controller 0.5 Mbit/s (0.15 at 45 ms). Toward the box, 1 MB from the Intel controller to the BPI-R4 went at 0.7 Mbit/s. LE data channels take 4096-byte SDUs, with 17 credits.

The radio sets the ceiling, about 1.2 Mbit/s over classic with this dongle; the forward adds nothing measurable. Throughput is shared with whatever else uses the radio: other forwards, a console session on the same link, other devices' links at either end, and on combo chips (Wi-Fi and Bluetooth in one) the Wi-Fi side's coexistence scheduling. An LE connection at a short interval costs the most: with another device connected to the box over LE at 15 ms, the MacBook's 3 MB over RFCOMM took 145 seconds instead of 43.

## Clients

`btconsole -L` and `-R` are in all three clients. Logging in on the control channel is in all three from 0.7. Over classic: Linux over L2CAP; macOS and Windows over RFCOMM, the only Bluetooth sockets Winsock has, and on macOS the one with flow control both ways (IOBluetooth opens L2CAP in basic mode only). Over LE: Linux and macOS (CoreBluetooth's L2CAP channels on the console's link). The box's side runs wherever `btconsole serve` does, and serves them all.
