# bleconsole: the console over Bluetooth Low Energy

`btconsole` uses RFCOMM, which needs Classic Bluetooth on both ends. `bleconsole` is its counterpart for Bluetooth Low Energy, and does two things:

- **A client for BLE serial adapters:** `bleconsole NAME` is a terminal on an Airconsole LE, an HM-10, an RN4870, anything with a Nordic UART Service. Linux, macOS and Windows.
- **A server:** `bleconsole serve` offers the box's login console as a Nordic UART Service, for clients that can't do RFCOMM (iPhones and iPads above all) and for boxes with a BLE-only controller. Linux.

The two fit each other: `bleconsole NAME` connects to a box running `bleconsole serve`, with terminal size, `~.` and `ping` as in btconsole.

## What is and isn't tested

Read this first. The radio tests were done on 2026-12-08.

- **Tested against a mock:** the Linux client and the server, end to end against a mock of bluetoothd and of three kinds of adapter (`tests/ble.sh`, 42 checks; those for the service also ran under ASan and UBSan, before the channel's were added). For the L2CAP channel a Unix socket stands in. The mock stands in for the radio: the ATT protocol, the D-Bus interfaces and the session are real, the L2CAP socket and bluetoothd are not.
- **Tested on a radio, server** (BlueZ 5.85 on Ubuntu with an Intel BE200, kernel 7.0):
  - registering the Nordic UART Service with bluetoothd and advertising it;
  - a device that isn't bonded is refused, and its client says so;
  - pairing with `btconsole pairing --now` from Linux (`bleconsole --encrypt`), macOS (the system's dialog) and Android;
  - sessions from all three: login prompt, user name, `Password:`, `Login incorrect`, the prompt again; the server notices the client leaving and ends the session;
  - session after session from the same bonded device: six pings and sessions in a row from a Mac, three sessions from a phone. This needed two fixes (below);
  - one session at a time: while a phone had the console, a Mac's scan didn't show the box and its `ping` found nothing to connect to.
- **Tested on a radio, the L2CAP channel** (same server; macOS 26 client): reading the PSM and opening the channel, `ping`, login sessions, two sessions at once on their own ptys (both from the one Mac), and the service still working next to it with `--no-channel`. An unpaired NanoPi was turned away by the kernel (`Connection refused - insufficient encryption`), and its attempt to pair outside pairing mode failed. Not tested: two different devices in sessions at once, and the Linux client on the channel other than against the mock.
- **Tested on a radio, Linux client:** `scan`, `scan -a`, connecting by address, `--encrypt`, a session, `ping` with a pong, and giving up after 20 s on a device that isn't there. Only a few connections in all: the adapter it ran on gave out (see below).
- **Tested on a radio, macOS client** (macOS 26, Apple silicon): it compiles as it is (`cd macos && make`); `scan`, finding a box by name, saving it in the hosts file, pairing, sessions, `ping`, and the server's refusal of an unpaired Mac (`closed without a pong`).
- **Tested on a radio, the link report** (2026-12-09): `ping` and sessions from the macOS client and the Linux client, over the channel and the service, against `bleconsole serve` under bluetoothd and against minigatt, report Secure Connections and a 16-byte key; from macOS an Airconsole, which sends no report, gets the warning. Not tested on a radio: the Windows clients, and a real short key or LE legacy pairing (the unit tests cover those verdicts).
- **Tested from a phone:** Android (OnePlus 11) with the app Serial Bluetooth Terminal. It shows `78` before the prompt: what is left of the terminal-size query. `bleconsole serve --no-winsize` is for that.
- **Airconsole:** the macOS client finds a real Airconsole in a scan, names it `airconsole`, connects and writes to it, 20 bytes a packet. Nothing came back, with nothing known to be on its serial port, so the Telnet framing is still unconfirmed (see [below](#airconsole)).
- **Not tested on a radio yet:** the idle timeout, the enrolment passkey, iOS, `bleconsole serve` on a box without Classic Bluetooth, and the other adapters in the table below. On BlueZ 5.82 (Debian 13) only registering, advertising and refusing were tested, before the two boards it ran on had trouble.
- **Windows client:** compiles and links for x64 and arm64; never run.

### What the radio tests found

- **Only the first session of a bonded device worked** (fixed). bluetoothd keeps a bonded device's subscription when it disconnects; when the device comes back and subscribes again, bluetoothd sees no change and doesn't ask the server for a notification socket, so no session started. `bleconsole serve` now registers its service anew after every session, which makes bluetoothd forget the subscriptions. The mock behaves like bluetoothd in this now.
- **The service's handles moved at each registration** (fixed), and macOS remembers a paired device's handles. After one connection that broke off, a Mac kept writing its subscription to where it used to be (`The handle is invalid`), even after looking the services up again, until the box was forgotten on the Mac and paired anew. The service now asks bluetoothd for the handles it had (its `Handle` property), and keeps the number in `/var/lib/btconsole/ble-handle`, so they also stay the same when the server or bluetoothd restarts. Restarting the server was tested; a restart of bluetoothd and a reboot weren't. If bluetoothd has given those handles to something else they move after all, and the macOS client then says what to do.
- **A Mac that is paired for btconsole** can't pair for bleconsole with the same adapter. macOS derives a Low Energy key from the classic pairing and uses it; the box has no such key, and macOS gives up with `Peer removed pairing information`. Forget the box in the Mac's Bluetooth settings, then connect during pairing mode.
- **Pairing again** with a device the box still knows is refused by bluetoothd (`JustWorksRepairing` is `never` by default): the client sees `Encryption is insufficient`. Remove it on the box first (`btconsole devices remove NAME`), then pair during pairing mode. Pairing mode now says so in its log.
- **One pairing for both:** a Mac paired through `bleconsole` also had the key for `btconsole` on that adapter (the box derives it), with no classic pairing of its own. The other way round doesn't work (next point).
- **`btconsole` after pairing through `bleconsole`** needs the adapter to be connectable, which `btconsole serve` sees to on the adapters it serves. Where it didn't (v0.1.0 on a second adapter), the box turned the Mac's classic connections away, and a plain "Connect" from the Mac's Bluetooth settings failed too.
- **Another pairing agent on the box** can lock paired clients out. After an interactive `bluetoothctl` had run on the box (it registers an agent with a keyboard and display), the box asked a paired Mac for protection against a man in the middle, which the key from pairing mode doesn't have; the Mac tried to pair again, was refused (`Encryption is insufficient`) and dropped its key. Running pairing mode once put the box back to asking for what it has; the Mac then had to be removed on the box and paired again. A desktop's Bluetooth settings may do the same; that wasn't tested.
- **A phone that isn't paired** and connects outside pairing mode is dropped; Android apps report that as GATT status 19.
- **`--encrypt` during pairing mode** paired, but that first connection then dropped (`the link dropped`); connecting again worked (fixed). The Linux client asked the kernel for an encrypted link and wrote at once, and until the link is encrypted or the pairing done, the socket takes no writes. It waits now. The same made a device that wasn't asked to encrypt first fail with `the link dropped when turning notifications on`.
- **The Linux client's connect** had no limit of its own and took up to 45 s to fail; it gives up after 20 s now, as the macOS client does.
- **A session through the service that starts within a moment of the last one ending** can be cut off (`closed without a pong`): the device is back before bluetoothd has taken the service's new registration, gets its session from the old one, and loses it when that goes. Seen right after pairing and with two pings in a row; the next one worked. The L2CAP channel has no such moment.
- **Connecting takes 2 to 5 s from a Mac**, and now and then one attempt fails with `Failed to encrypt the connection`; the next one works. Not looked into.
- **The advertised name** can be shorter than the box's: `NanoPi-R76S` was advertised as `NanoPi-R76`, since the 128-bit service UUID leaves little room in an advertisement. A unique part of the name is enough for `bleconsole NAME`.
- **A stale advertisement:** once, after the server was stopped while bluetoothd was busy, bluetoothd kept advertising the service with nothing behind it until it was restarted. Seen once, cause unknown.

### Controllers that had trouble

None of this is known to be bleconsole's fault, but it happened while it ran. Try it on a box you can reach another way first.

- **NanoPi R76S** (on-board Realtek on a UART, `hci_uart_h5`, vendor kernel 6.1.118): after one incoming connection that failed, the box was no longer seen in scans although bluetoothd still listed the advertisement as active. When the server stopped and bluetoothd turned the advertisement off (`LE Set Extended Advertising Enable`), the controller reset itself (`hci0: Peer device has reset`, `hardware error 0x00`). The kernel brought it back, and `btconsole serve` kept listening.
- **BPI-R4** (RTL8851BU USB stick, Wi-Fi and Bluetooth in one, kernel 6.18 with `rtw89_usb`): shortly after pairing mode opened and a Mac connected over LE, the kernel stalled and the watchdog rebooted the box. The saved console log shows `rtw89`'s Bluetooth coexistence code doing a USB transfer from inside `ieee80211_iterate_stations_atomic` (`_run_coex` → `rtw89_tx_time_iter` → `rtw89_usb_ops_read32` → `usb_control_msg`), then RCU stalls. That points at the Wi-Fi driver, with the stick's Wi-Fi side associated at the time, not at bleconsole; it has not been reproduced or confirmed.
- **A "CSR" USB dongle** (`0a12:0001`, a clone that reports Bluetooth 5.3): as a client it paired and ran a session, then its scanner got stuck and every later connect failed (`LE Set Scan Parameters`: `Command Disallowed`). As a server it can't advertise at all (`LE Set Scan Response Data`: `Command Disallowed`), and bluetoothd then takes 25 s to refuse the service. After bluetoothd was restarted, every connection from it was dropped at once by the other side's kernel (`LE Read Remote Used Features`: `Unsupported Remote Feature`) and the dongle fell off the USB bus and came back each time. Don't judge bleconsole by one of these.
- **A connect at -85 dBm** (BPI-R4 to NanoPi) failed with `Function not implemented`: that is how the kernel reports an HCI status it has no error number for, most likely the connection failing to establish.

## Adapters it knows

BLE has no serial port profile. Every vendor has a GATT service with one characteristic to write to and one that notifies. `bleconsole --profiles` lists the ones it knows; the table is `src/ble-profiles.inc`.

| Profile | Devices | Service | Write | Notify |
|---|---|---|---|---|
| `nus` | Nordic UART Service: `bleconsole serve`, nRF5x, Adafruit Bluefruit, most "BLE UART" firmware | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` | `6e400002-…` | `6e400003-…` |
| `airconsole` | Get Console Airconsole (LE, 2.0, Mini, TS) | `0f1e4b13-16d2-4396-bf25-000000000000` | `…0001` | `…0001` |
| `microchip` | Microchip/ISSC Transparent UART: RN4870/71, BM70/71 | `49535343-fe7d-4ae5-8fa9-9fafd205e455` | `49535343-8841-…` | `49535343-1e4d-…` |
| `hm10` | HM-10, CC254x, JDY-08 and clones (DSD TECH) | `ffe0` | `ffe1` | `ffe1` |
| `jdy33` | JDY-33 | `ffe0` | `ffe2` | `ffe1` |
| `feasycom` | Feasycom modules | `fff0` | `fff2` | `fff1` |
| `ublox` | u-blox Serial Port Service, without credits | `2456e1b9-26e2-8f83-e744-f34f01e9d701` | `…d703` | `…d703` |
| `laird` | Laird/Ezurio Virtual Serial Port | `569a1101-b87f-490c-92cb-11ba5ea5167c` | `569a2001-…` | `569a2000-…` |
| `ti` | TI Serial Port Service (UART-BLE bridge) | `f000c0e0-0451-4000-b000-000000000000` | `f000c0e1-…` | `f000c0e1-…` |
| `esp` | Espressif `ble_spp_server` example | `abf0` | `abf1` | `abf2` |

The first profile whose service and characteristics the device has is used; `-p NAME` picks one.

**Sources:** the vendors' published specifications (Nordic's NUS documentation, Microchip's RN4870/71 user guide, the HM-10 and JDY data sheets, u-blox's Serial Port Service specification, Laird's VSP application note, TI's SPS reference design, Espressif's example in ESP-IDF) and, for the Airconsole, its iOS SDK.

**An adapter that isn't in the table:** a vendor service with exactly one writable and one notifying characteristic is tried as it is. Otherwise name them: `bleconsole --service UUID --write UUID --notify UUID NAME`. `bleconsole` lists the services it found when it finds none it knows.

### Airconsole

The Airconsole doesn't send the serial line's bytes as they are: its BLE stream is Telnet with the Com Port Control Option (RFC 2217), as on its TCP port. So `0xff` is doubled, and the baud rate travels in the stream:

```bash
bleconsole -b 115200 airconsole-4f     # 115200 8N1; without -b the adapter's own setting stays
bleconsole --raw airconsole-4f         # plain bytes, if this is wrong for your firmware
```

It takes writes with a response, 20 bytes at a time, and needs no pairing.

This was worked out by disassembling the vendor's iOS SDK (version 1.51), not by watching a device. A real one has since been found, recognised and connected to, but without an answer from its serial line. If it misbehaves, `--raw` and a capture (`btmon`) will tell which part is wrong.

## The client

```bash
bleconsole scan                 # BLE serial adapters in range (-a: every LE device)
bleconsole nanopi               # by name, or a unique part of it
bleconsole AA:BB:CC:DD:EE:FF    # by address (-r: it is a random address)
bleconsole ping nanopi          # is a bleconsole server there? (a serial adapter doesn't answer)
```

`~.` at the start of a line quits. A name found in a scan is saved in `~/.bleconsole/hosts`.

| | Linux | macOS | Windows |
|---|---|---|---|
| How | its own GATT client on an L2CAP socket (`src/gatt.c`) | CoreBluetooth (`macos/bleconsole.swift`) | Windows' GATT functions for desktop programs (`windows/bleconsole.c`) |
| Finding devices | `bleconsole scan`, through bluetoothd | `bleconsole scan` | add the device in Settings first; `bleconsole --list` |
| A device is known by | address, `public` or `random` | a UUID macOS makes up, valid on that Mac only | address |
| Packet size | what the two agree on, up to 514 bytes | what macOS agreed on | 20 bytes |
| A `bleconsole serve` | its L2CAP channel | its L2CAP channel | its service |
| Hosts file | `name address public\|random [profile]` | `name ID [profile]` | `name address [profile]` |

**Linux.** The connection doesn't go through bluetoothd: `bleconsole` opens the ATT channel itself, as `gatttool` did. That needs no D-Bus for a session (a `DBUS=0` build still connects by address), always uses the LE side of a dual-mode box, and gives writes real backpressure. bluetoothd is only asked for scans and names. A device that wants an encrypted link gets one when it says so; `--encrypt` asks first. A random address that isn't in bluetoothd's cache needs `-r`. `--pace MS` slows pasted text down for adapters that drop it.

**macOS.** macOS asks once per terminal app for Bluetooth access, and shows its own pairing dialog where a device wants one.

**Windows.** The functions used only reach devices Windows has added (Settings → Bluetooth & devices → Add device), so there is no scan. They don't tell the packet size either, so writes are 20 bytes: fine for typing, slow for pasting. Windows doesn't say when a device disconnects; `bleconsole` asks every 2 seconds.

## The server

```bash
sudo systemctl enable --now bleconsole     # or: the installer with --ble
```

`bleconsole serve` registers a Nordic UART Service with bluetoothd and advertises it under the box's name. Under [minigatt](../README.md#without-bluez-minigatt) it asks minigatt to do the same, with the same options, for as long as it runs. A device that connects and turns notifications on gets the login prompt. It needs **BlueZ 5.62 or later** and an LE-capable controller; `btconsole serve` can run next to it.

**Pairing** is btconsole's: `sudo btconsole pairing --now` opens pairing mode, `btconsole devices` lists and removes devices, `btconsole passkey` sets the enrolment passkey. Both characteristics need an encrypted link, and a device that isn't bonded is refused. Pair from the client:

- **Linux:** `bleconsole --encrypt NAME` during pairing mode.
- **macOS, iOS:** connect during pairing mode; the system asks. A Mac that is already paired with the box for btconsole has to forget it first (System Settings → Bluetooth).
- **Windows:** add the box in Settings during pairing mode.

**How the link is protected:** once paired, every session starts with a line such as `[bleconsole] link encrypted: Secure Connections, 16-byte key, Just Works pairing`, from the server's report (and, on Linux, what the client's kernel says). LE legacy pairing, a short key or an unencrypted link get a red warning before the login prompt. A serial adapter sends no report; the Linux client then judges the link from its own kernel, and the macOS and Windows clients, which can't, warn that the link may not be encrypted. See [the README](../README.md#encryption).

**Its own name:** `bleconsole serve --name NAME` advertises NAME instead of the adapter's name, so that a list of devices shows the BLE console apart from the box's classic Bluetooth. The address stays the adapter's: a client that already knows the box by it may go on showing the old name.

**Its own address** isn't possible on the same adapter. The kernel can give an adapter's Low Energy side a static address of its own (`btmgmt static-addr` with `force_static_address` in debugfs), and a Mac then sees a new, unrelated device, but bluetoothd's GATT server listens on the public address only: the Mac connects and nothing answers. For an address of its own, give BLE its own adapter (`--adapter`).

**From a phone:** any BLE terminal app that knows the Nordic UART Service. Apps that show the terminal-size query as text: `bleconsole serve --no-winsize`.

**Options** go in `BLECONSOLE_OPTS` in `/etc/default/btconsole` (OpenRC: `/etc/conf.d/bleconsole`; OpenWrt: `option ble '1'` and `ble_opts` in `/etc/config/btconsole`). `bleconsole serve --help` lists them.

### The L2CAP channel: bleconsole's own clients

Next to the service, `bleconsole serve` listens on an L2CAP channel (LE credit-based flow control, PSM `0xc3`; `--psm N` picks another, `--psm 0` turns it off), as `btconsole serve` listens on an RFCOMM channel. It names the PSM in a third characteristic of its service, under the UUID Apple defined for that (`abdd3056-28fa-441d-a470-55a75a52553a`). `bleconsole` on Linux and macOS reads it and opens the channel instead of subscribing; a phone app or the Windows client doesn't know it and uses the service as before.

What the channel gives:

- **a session for each connection**, eight at most, where the service has one;
- **a stream with flow control** straight into the session: no packets to cut output into, no bridge process, nothing lost when output comes fast;
- **none of the service's state in bluetoothd:** no subscription that a bonded device's next session trips over, no handles a Mac can remember wrongly;
- **a quick start:** from a Mac that is paired, 150 to 500 ms to connect, against 2 to 5 s through the service.

The kernel only accepts the channel on an encrypted link, and `bleconsole serve` checks, as for the service, that the device is bonded. `bleconsole --no-channel NAME` uses the service all the same.

The two don't mix: while sessions are open on the channel a session through the service is refused, since it would take the advertisement away and disconnect the other devices; while the service has its session, the channel refuses.

### The service: one session, and no other central

This is about sessions through the GATT service: phone apps, the Windows client, `--no-channel`.


Before BlueZ 5.69, bluetoothd's GATT server has one notification stream per characteristic, not per device: every central that subscribed receives what a session prints. From 5.69 on each device gets its own, but a second session still can't be had (see below). `bleconsole serve` therefore:

- runs **one session at a time**;
- **withdraws the advertisement** while a session is open, so nobody new can connect;
- **disconnects any other central** connected to that adapter when a session starts;
- takes input **per write, checking which device wrote it**, so another device can't type into a session.

What remains: if something else on the box advertises (another GATT service, an LE audio role), a second central can connect during a session. It is disconnected only when the next session starts, and until then it could subscribe and read along, if it is bonded: the characteristic needs encryption. Don't run other connectable LE services on a box whose console matters. [SECURITY.md](SECURITY.md#bluetooth-low-energy) has the rest.

**Why not several sessions on BlueZ 5.69 and later:** a session can only start when bluetoothd asks for a notification socket, and for a bonded device that has been connected before it doesn't ask (it remembers the subscription). The way around that is to register the service anew after a session, which drops every subscription to it, so it can only be done when nobody else is in a session. Several sessions would need bluetoothd to ask again when a bonded device reconnects.

### How a session runs

```
bluetoothd ── datagram sockets ── bridge ── stream socket ── session (pty, getty)
```

`AcquireNotify` on the TX characteristic starts a session: bluetoothd hands over a socket and the MTU. A bridge process (`src/blebridge.c`) turns the session's byte stream into packets of at most MTU − 3 bytes, 8 ms apart (`--gap`), since bluetoothd drops notifications when its queue is full and doesn't say so. The session itself is btconsole's (`src/session.c`): pty, getty, terminal size, idle timeout, ping, enrolment passkey. When it ends, the device is disconnected, the service is registered anew with the handles it had, which it keeps in `/var/lib/btconsole/ble-handle` (bluetoothd would otherwise remember the device's subscription and not start its next session) and the advertisement returns.

Throughput through the service is a few kB/s at best: enough for a console, slow for `dmesg`. On the L2CAP channel a session is `btconsole`'s without anything in between; a Mac took 1 MB from it at 10.8 kB/s, held back by the few credits macOS hands out.

## Tests

```bash
pip install dbus-next      # and dbus-daemon
make && sh tests/ble.sh
```

`tests/mock-bluez.py` plays bluetoothd on a private D-Bus and the radio on a Unix socket (`BLECONSOLE_ATT_SOCKET`): as a box, it relays between the client's ATT connection and the server's registered GATT application; as a dongle, it is an HM-10, an Airconsole or an unknown adapter that echoes in upper case.
