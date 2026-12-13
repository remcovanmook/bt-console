# Port forwarding

`btconsole -L` reaches ports on a box's localhost over Bluetooth, and nothing beyond it, ssh style. It's for when the box's network is down, or the box has none: a shell over ssh, a web UI, a file of a few megabytes.

```bash
# on the box, once: this laptop may reach ssh and the web UI
sudo btconsole devices allow "Kim's MacBook" --forward 22/tcp,443/tcp

# on the laptop (Linux)
btconsole -L 2222:22 -L 8443:443 nanopi
ssh -p 2222 kim@localhost        # in another terminal
```

`btconsole -L` runs until interrupted (`^C`). Each `-L LOCAL:REMOTE` listens on 127.0.0.1 port LOCAL and carries every connection to port REMOTE on the box's localhost; `-L LOCAL:REMOTE/udp` does the same for UDP, for each program that sends to it; `-L 22` is `-L 22:22`. A console session can run next to it, `btconsole nanopi` in another terminal, over the same link.

## What may be forwarded

- **Localhost only.** The box connects to 127.0.0.1, and for TCP to ::1 if nothing answers there, never anywhere else: neither the request nor the access list has a field for a host. There is no `-D` (SOCKS) and no `-R`: either would make the box a way into whatever network it sits on.
- **Only what the access list gives.** A device's line in `/etc/btconsole/access` carries the ports it may reach, as `forward=22/tcp,51820/udp`, next to its other options ([README](../README.md#access-list)). `btconsole devices allow WHO --forward PORTS` writes it; `--users -` gives forwards and no login. A `*` line may carry them too, for every device without a line of its own.
- **Nothing without a line that says so.** Unlike the console, no access list means no forwarding, and a line without `forward=` grants none: a login and a port are different things to give a device.
- **The same rules as for sessions:** only bonded devices get as far as asking, over an encrypted link; `sc` and `mitm` on the device's line apply to forwards too; the file is read at each request, and a line that doesn't parse refuses everyone. The box logs each forward it opens or refuses, with the device and the port.
- **Confidentiality is the protocol's own.** ssh and https encrypt end to end. Plain HTTP to a web UI is protected only by the Bluetooth link's encryption, which is as strong as the pairing (legacy pairing and E0 are weak). Where that matters, forward WireGuard and run anything over it; `sc` on the device's line keeps out links paired without Secure Connections.

## WireGuard

`forward=51820/udp` on the device's line, `btconsole -L 51820:51820/udp nanopi` on the laptop, and `Endpoint = 127.0.0.1:51820` for the box's peer in the laptop's WireGuard configuration. That gives a full IP path to the box with WireGuard's own cryptography, whatever the pairing. Set WireGuard's MTU to 1420 or less.

## How it works

```
 laptop: ssh ── TCP 127.0.0.1:2222 ── btconsole -L ══ Bluetooth (BR/EDR) ══ btconsole serve ── TCP 127.0.0.1:22 ── sshd
```

- **A control channel,** for as long as `btconsole -L` runs: L2CAP on PSM 0x1001 from Linux, RFCOMM on channel 23 from macOS and Windows (`forward-psm` and `forward-channel` in the [settings](../README.md#settings); 0 turns either off; `btconsole --forward-psm` or `--forward-channel` on the client to match). When it closes, the client ends, and the box closes the client's data channels. The box sends `ping` on it every 15 seconds and the client answers `pong`; a control channel silent for 40 seconds is closed, as one whose client has gone without closing it.
- **Each forwarded connection on a data channel of its own.** The client asks `open ID tcp 22`; the box checks the access list, connects to the port, and answers `ok ID CH`, an L2CAP PSM or RFCOMM channel it listens on for that one channel, or `no ID` and why, which the client prints. A classic link carries many channels, each with its own flow control (ERTM for L2CAP, credits for RFCOMM), so a slow copy doesn't hold up an interactive session.
- **Data channels are reused, not closed,** until the client ends: macOS takes the other channels to a device down when one of them closes. When a connection has finished, its channel waits for the next one: `open ID tcp 22 CH` asks for it by number, and the box answers `ok ID CH` at once. The pool grows to the most connections open at the same time. The Mac client opens new ones one at a time: IOBluetooth loses an RFCOMM open issued while another to the same device is pending.
- **The end of a connection is said on the control channel:** `end CH BYTES` from each side when it has sent its last byte, with how many it sent on that channel; the receiver passes on exactly that many, then the end (a TCP half-close). `reset CH` says that side's local connection failed: the other stops sending. A channel is free again once both ends have said `end`.
- **A data channel carries the bytes:** TCP's as they are, and each UDP datagram behind its length (2 bytes, big endian), so that datagram boundaries don't depend on the transport.
- **On the box** it is part of `btconsole serve`'s main loop, on either backend: no session process, no pty. `btconsole status` lists the control channels and each data channel (device, channel, state, and for an open forward its port, the mode, queued bytes, datagrams dropped), and the device's line counts them as `forwards=N`. A client's channels keep the device's classic link up as a session does; once the last one closes, the link is dropped like any other unused one: after 30 seconds, or when the device connects over LE.
- **The relays never block.** Each end reads its socket and queues toward the channel. For TCP the queue is bounded (256 KiB) and reading stops while it is full; TCP's own flow control does the rest. For UDP the oldest datagram that hasn't started going out is dropped, and the box logs how many when the forward closes. From the channel: with flow control (ERTM, RFCOMM) a full queue stops reading it and the sender is held back; in L2CAP basic mode (what a peer without ERTM gets) the kernel drops what a reader leaves, so the relay reads on and gives up the connection past 4 MiB.
- **A UDP forward ends** after 5 minutes without traffic.

## Throughput

Measured between two Linux adapters on one host, a CSR-clone USB dongle and an Intel controller, both EDR 2 Mbps, in ERTM with 4096-byte packets:

| | |
|---|---|
| 5 MB through TCP, checked with SHA-256 | 1.27 Mbit/s |
| `iperf3` through a TCP forward, each way | 1.25 / 1.26 Mbit/s |
| UDP, 1200-byte datagrams offered at 2.4 Mbit/s | 78% echoed back, none corrupt |

From a MacBook (macOS 26) over RFCOMM to the Intel controller, 5 MB through TCP, checked with SHA-256, took 75 to 82 seconds: about 0.5 Mbit/s. All of a device's RFCOMM channels share one link, so a datagram waits behind a running copy: 2 to 5 seconds during a download, against well under a second over L2CAP.

The radio sets the ceiling, about 1.2 Mbit/s with this dongle; the forward adds nothing measurable. Throughput is shared with whatever else uses the radio: other forwards, a console session on the same link, and on combo chips (Wi-Fi and Bluetooth in one) the Wi-Fi side's coexistence scheduling.

## Clients

`btconsole -L` is in all three clients: Linux over L2CAP; macOS and Windows over RFCOMM, the only Bluetooth sockets Winsock has, and on macOS the one with flow control both ways (IOBluetooth opens L2CAP in basic mode only). The box's side runs wherever `btconsole serve` does, and serves both.
