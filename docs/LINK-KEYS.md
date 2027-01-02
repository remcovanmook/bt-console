# Link keys without pairing

**Status:** built, for boxes and clients that run Linux, over Bluetooth LE. [Service access](#service-access-to-devices-in-the-field) is built too. Keys for Classic Bluetooth are still a design. See [What was tested](#what-was-tested).

This page describes how a box and a client can be given the key for their Bluetooth link, instead of agreeing on one in a Bluetooth pairing. The key is made on the box or centrally, for one client or for anyone who has it.

## Why

Bluetooth's Secure Connections pairing agrees on a key with ECDH on the P-256 curve. The Bluetooth specification fixes that curve, and for Classic Bluetooth the controller's firmware does the work, so btconsole can't change it. On 30 December 2026 NIST [deprecated](https://csrc.nist.gov/projects/crypto-transitions) elliptic curves smaller than 384 bits, and it disallows them for new use after 31 December 2027.

P-256 is used only during pairing. Once both sides have a key, the link is encrypted with AES-128 in CCM mode, which NIST still accepts. So if the key comes from somewhere else, P-256 isn't used at all.

This solves three problems:

- **A recorded pairing.** Someone who recorded a pairing and can break P-256 has the link key, and can read every session that used it.
- **An attacker in the middle of the pairing.** A box can only do "just works" pairing, which doesn't say who is at the other end. A key that was given to both sides does.
- **Pairing by hand.** Someone has to open pairing mode on each box, with the client in range. A key can be put in place before the box is ever switched on.

The enrolment passkey solves none of them. It is typed over the link after the pairing, so whoever has the link key can read it.

## A key

A key is one line of text:

```
btconsole-key-v1 NAME SECRET [box=ADDRESS] [client=ADDRESS]
```

`SECRET` is 32 random bytes in base64. **The whole line is a secret,** as an ssh private key is. An address is written as `AA:BB:CC:00:22:AB`, with `/static` after it for a static random one. `NAME` has up to 32 letters, digits, `.`, `_` and `-`, and starts with a letter or a digit. A line with a field that btconsole doesn't know is refused, because that field may limit what the key is for.

The two addresses say what the key is for:

| `box=` | `client=` | The key is for |
|---|---|---|
| given | given | one box and one client |
| given | left out | **one box, and any client that has the key** |
| left out | given | one client, and any box that has the key |
| left out | left out | any box and any client that have the key |

The link key itself is never the secret, but is made from it for each pair of addresses:

```
HKDF-SHA-512(salt = "btconsole-key-v1", ikm = SECRET, info = "le" || box's address || client's address)        first 16 bytes
HKDF-SHA-512(salt = "btconsole-key-v1", ikm = SECRET, info = "classic" || box's address || client's address)   first 16 bytes
```

An address is 7 bytes here: its type (0 for public, 1 for static random), then the address in the order it is written in. Both sides can work this out by themselves, so nothing has to be sent back. Two clients with the same key have different link keys, and neither one's sessions can be read with only the other's link key. HKDF and SHA-512 are in the copy of Monocypher that btconsole already has.

## Using it

### From the box to the client, over ssh

```bash
ssh root@nanopi btconsole devices key new laptop --client AA:BB:CC:00:22:AB | sudo btconsole devices key install -
```

`new` on a box fills in `box=`, installs the key there and prints the line. `install` puts it in place on the client. Each side finds its own address in the line, and so knows which side it is.

### Made centrally

```bash
btconsole devices key new nanopi-7 --box AA:BB:CC:00:11:67 --client AA:BB:CC:00:22:AB > nanopi-7.key
```

With `--box`, or with `--no-install`, `new` only prints. It needs neither root nor Bluetooth then, so it runs on any machine. The line then goes to both sides, for `install`.

If the box's address isn't known yet, leave `--box` out and use a key of its own for each box. If the client isn't known either, leave out both.

### In a disk image or an Ansible role

The box reads its keys from `/etc/btconsole/keys.d/`, one file for each key. `install` writes there, and so can an image or Ansible:

```yaml
- name: The key for this box
  ansible.builtin.copy: { content: "{{ link_key }}", dest: /etc/btconsole/keys.d/office.key, owner: root, mode: "0600" }
  no_log: true
  notify: reload btconsole
```

- **Files that aren't root's,** or that others can read or write, are ignored, and the log says so.
- **Taking a file away** takes the key away at the next start or reload, and ends the links that used it.
- **An image with a key in it is a secret.** If the same image goes to many boxes, they all have the same key. It is better to add each box's own key when its card is written.
- **An image without a secret** is possible too. It holds `/etc/btconsole/clients`, with one client address on each line. The box makes a key for each at its first start, and `btconsole devices key show NAME` prints it, over ssh or a serial cable.

### Service access to devices in the field

A set-top box, an OLT or a home gateway can have a console for the technician who services it. The device stands at a customer's, who can open it and read its flash. So a key that all devices share would leak, and open all of them. Instead, each device has its own key, made from a master key:

```
the device's SECRET = HKDF-SHA-512(salt = "btconsole-key-v1", ikm = master, info = "device" || the device's address)   first 32 bytes
```

```bash
(umask 077; btconsole devices key master > master.key)
btconsole devices key new service --master master.key --box AA:BB:CC:00:11:67
```

The master key is a line of its own, `btconsole-master-key-v1 SECRET`, in a file that only its owner can read. `--master -` reads it from the standard input, for a server that keeps it elsewhere. None of this needs root or Bluetooth.

- **The device** gets this line in the factory or when it is provisioned: a key with `box=` and without `client=`. It never holds the master.
- **The master** stays on the server that makes the keys. The server needs no list of keys, since it can make each one again.
- **The technician** gets only the link key for this device and their own adapter. With `--client` and `--link-key`, `new` prints that instead of the secret, and the technician's machine takes it with `key install`:

```
btconsole-link-key-v1 NAME LINKKEY box=ADDRESS client=ADDRESS
```

This line works from no other address, and the device's secret can't be worked out from it. The server knows whom it gave which key. The device needs no contact with the server for any of this.

On the device, the access list decides what the key opens. `@service` with `command=` starts a service menu without a login, so that no password is shared by all devices:

```
@service   *   command=/usr/local/bin/service-menu
```

**A link key given out this way doesn't expire.** It works until the device gets another secret. A time limit needs a clock that is right, and a gateway without a network may not have one.

#### On the air only when asked for

At a customer's, the console shouldn't always be on the air. With `on-demand` in the device's `btconsole.conf` it isn't, until someone asks for it:

```
on-demand
on-demand-window 600
on-demand-boot
button /dev/input/by-path/platform-gpio-keys-event:KEY_RESTART
```

- **Holding the button** puts the console on the air for `on-demand-window` seconds, 600 by default. `btconsole on-demand --now` does the same, for a device that can be reached in another way, and `--stop` ends it early. The LED blinks meanwhile, if one is set.
- **The button no longer opens pairing mode.** Otherwise anyone who can press it could pair a phone with the device. `btconsole pairing --now` still can.
- **`on-demand-boot`** also opens it for that long after the device starts. Starting only the daemon again doesn't open it.
- **When the time is up,** sessions that are open go on, and nobody new gets in.

While the console is off the air, the box doesn't advertise it. It also refuses every new session and every new forward, whoever asks. That second rule is the one to rely on: another program on the same adapter may still advertise, and so let devices connect.

It works over LE only. RFCOMM and Classic forwarding are turned off, because a Classic adapter answers anyone who knows its address. The adapter itself may still answer over Classic if another program wants that, but btconsole offers nothing there. It doesn't work on the bluetoothd backend, and btconsole doesn't start there with `on-demand` set.

### The client's side

On the client a key without `box=` is only kept by `install`, because the client can't make a link key before it knows the box's address. This does it, for a box that the client has seen in a scan:

```bash
sudo btconsole devices key use NAME nanopi-7
```

A box that isn't the real one doesn't have the secret, so the connection to it fails.

## Any client that has the key

The kernel has no such thing as a key for any device. It looks a key up by the other side's address. But it does so only when the client asks to encrypt the link, and not when the link is made (`hci_le_ltk_request_evt()`, the same in Linux 6.1 and 7.0). So:

1. A client connects. The box's kernel tells btconsole its address, in the Device Connected event.
2. If btconsole has no key for that address, it makes one from the secret and gives it to the kernel.
3. Only then does either side ask for encryption.
4. If the link gets encrypted, the client had the secret. The box remembers the device. If it doesn't, btconsole takes the key out of the kernel again.

What follows from that:

- **The order has to hold.** If the client asks for encryption before the box has loaded the key, the link fails. So the client first asks the box something harmless (the packet size), and asks for encryption once the box has answered. If the encryption fails, it connects once more.
- **LE only.** We haven't looked at whether Classic leaves the same room.
- **One such key at a time.** The box has to choose the key before it knows which one the client has. So a box has at most one key without `client=`. Changing that would take a message from the client, in the clear, that names its key.
- **A device with a key of its own keeps it.** A key for one client, or a pairing, goes before a key for any client.
- **Not on the bluetoothd backend.** A program can only load all keys at once, which replaces bluetoothd's. The box must run the share or the own backend. Clients can run bluetoothd.
- **Strangers cost little.** A key is made for anyone who connects, but nothing is stored until the link is encrypted.

### Who is it, then?

With a key for any client, the box knows only that the client has the key. An address is easy to fake, and everyone who has the key can take the address of anyone else who does. So the access list doesn't go by address for these clients, but by the key's name:

```
@office   remco,ops   sc
```

`@NAME` covers every link whose key was made from the key `NAME`. Everyone still logs in as a user, with a key or a password, and that login is what tells people apart.

## What a stolen key gives away

The secret doesn't change by itself, and there is no fresh exchange for each session. Bluetooth itself has the same weakness once two devices are paired. Someone who has the secret can:

- connect to the boxes the key is for, up to the login;
- pose as one of those boxes;
- read recorded sessions between those addresses.

So how far a key reaches matters:

| Key | If one side is stolen |
|---|---|
| one box, one client | that pair |
| one box, any client | that box, and every client that uses the key with it |
| any box, any client | **all of them** |
| the master key | **all devices ever made from it** |

**Our advice is one key for each box,** made from a master where there are many. The key for any box is there for a test bench, or for the first contact with a new batch, after which each box gets a key of its own.

**The way there counts too.** The line has to travel over a channel that can't be read or changed:

- **ssh with a post-quantum key exchange,** and a host key that you know. OpenSSH uses one by default since 9.0, if both sides have it. Someone who records an ssh session without it could break it later, and have the key. To insist on it, give ssh `-o KexAlgorithms=mlkem768x25519-sha256,sntrup761x25519-sha512@openssh.com`.
- **A serial cable,** or the SD card itself.
- **Not** a mail, a ticket or a log. If a line ends up in one, make a new key.

## Not falling back to pairing

A given key is worth little if an attacker can make the client pair again. In the tests, that depended on the transport:

- **Over the LE channel it didn't happen.** When the box no longer had the key, the client's kernel ended the link and didn't pair, at `BT_SECURITY_MEDIUM` too, which is what the client asks for today.
- **Over Classic it did.** A client with only an LE key for the box connected over RFCOMM, and its kernel paired again without a word: a P-192 key, and E0 encryption. The real box then refused the session. An impostor would not have.

So for a box that the client has a given key for:

- **The client asks for `BT_SECURITY_HIGH`,** which needs an authenticated key. A "just works" pairing can't give one. In the tests it took the given key.
- **The client uses only the transports it has a key for.** With an LE key alone it doesn't try RFCOMM. This is the rule that closes the case above.
- **The client says what is wrong** when the box doesn't have the key, and doesn't offer to pair.

The client knows such a box by `/etc/btconsole/given`. `install` and `use` write that list, and it holds no secrets, so any user can read it. `key=NAME` in the hosts file says the same, and still counts when the key is gone from the machine. Both sides can check a link: they make the key from the secret again, and compare it with the one that is stored. A key that differs, because a pairing replaced it, doesn't count as given.

On the box:

- **The link report** gets a field, `key=given`. Clients that don't know it ignore it.
- **The access list** gets `@NAME`, above, and an option `given`, beside `sc` and `mitm`: this line holds only over a link with a given key. Without it, a paired device gets in as it does now.
- **The enrolment passkey isn't asked.** Having the key says more than knowing the passkey does.

## Storing the key

Both sides store the link key in bluetoothd's file format, which all three backends read:

- **LE:** `[PeripheralLongTermKey]`, and its older name `[SlaveLongTermKey]`, with `Authenticated=3` (an authenticated Secure Connections key), `EncSize=16`, `EDiv=0` and `Rand=0`. Such a key serves both roles.
- **Classic:** `[LinkKey]` with `Type=8` (also an authenticated Secure Connections key), later. It needs an adapter with Secure Connections over Classic on both sides. Without that, Classic encrypts with E0, and the kernel drops the link because this type of key asks for AES-CCM.

An adapter with LE privacy turned on uses changing addresses, and the other side would need its identity resolving key as well. The first version refuses such an adapter and says so.

| Backend | How the key gets there |
|---|---|
| **share** | btshare stores and loads it: a new call, below. |
| **own** | The running daemon stores it and loads the kernel's list again. |
| **bluez** | bluetoothd seems to read its files only when it registers an adapter, and we found no call to give it a key. So: stop bluetoothd, write the file, start it. This ends every Bluetooth connection of the machine, so the command does it only with `--restart-bluetoothd`. bluetoothd can also delete the key later: see [below](#bluetoothd-can-delete-the-key). |

Linux clients mostly run bluetoothd, so `install` and `use` usually need that option there. They take several keys at once, so that bluetoothd restarts once for a whole fleet.

**The call in btshare:**

```c
/*
 * Give a device keys that were agreed on outside Bluetooth, loaded as a pairing's are.
 * LE, CLASSIC: 16 bytes each, or NULL for none. Keys the device had are replaced. Needs root.
 * STORE 0: only for as long as this program runs; 1: in its file too.
 * 0, or -1 with errno and bts_why().
 */
BTS_API int bts_set_keys(struct bts *b, const struct bts_peer *peer, const unsigned char *le, const unsigned char *classic, int store);
```

The call must not go through btshare's helper, which serves programs without root: such a program could otherwise replace a device's key. Every program on btshare loads the whole list from the files. So a key that isn't stored yet disappears when another program does that, and btshare has to keep it somewhere all of them look.

**Replacing a key.** `new` and `install` refuse to replace a key that a device already has, unless told to with `--replace`. If the only way to the box is that same Bluetooth link, a mistake halfway shuts you out.

### bluetoothd can delete the key

In the tests, the client's bluetoothd removed the box, key and all, after connections that the box had refused. It is probably what [PAIRING.md](PAIRING.md#when-a-device-was-paired-over-classic-only) describes for a device paired over Classic only. With a pairing that is a nuisance. Here it means installing the key again, and until then a client that would pair again.

So the client's own record (`/etc/btconsole/keys.d`) has to be enough to know that this box must not be paired with, whatever bluetoothd still knows. The client also has the secret in `keys.d`, so it can put the key back.

## What it doesn't do

- **macOS, Windows and phones:** we know of no supported way to give their Bluetooth a key. They go on pairing, and need ssh over [a forward](FORWARDING.md) for a session that doesn't rest on P-256.
- **`btclient`:** it can use a key that is there, but doesn't install one in the first version.
- **Key logins:** Ed25519 and P-256 login keys are under the same NIST rule. Post-quantum login keys are separate work.
- **CNSA 2.0:** this isn't it. That asks for AES-256, and Bluetooth has only AES-128.

## What was tested

On 31 December 2026, with random keys written by hand into both sides' files: an Intel BE200 under bluetoothd (kernel 7.0, BlueZ 5.85) as the client, and a Realtek adapter on the share backend (kernel 6.1) as the box.

| Test | Result |
|---|---|
| LE, no key on either side | refused, as it should be |
| LE, the same key on both | **works:** encrypted with AES-CCM, and no pairing messages in the capture. The client says `Secure Connections, 16-byte key, authenticated pairing` |
| The same, at `BT_SECURITY_HIGH` and `BT_SECURITY_FIPS` | connects at both |
| LE, the box has lost its key and is in pairing mode | the link ends; no new pairing, at `HIGH` or `MEDIUM` |
| Classic, a key of type 8 on both | the key is taken, but the link gets E0 and is dropped: this Realtek adapter has no Secure Connections over Classic |
| Classic, a client with only an LE key, the box in pairing mode | **pairs again,** with P-192 and E0 |
| bluetoothd, a key file written while it was stopped | read at the start, and the device shows as paired; deleted later, after refused connections |

The first LE connection after a restart timed out both times it was tried right away, with and without a key. The cause is in the box's kernel: it can hear of the client's first packet before it hears of the connection, and then it drops the packet (`ACL packet for unknown connection handle` in its log). A client with a given key now waits 2 seconds for the first answer, and connects again.

**With the commands,** later that day: the same Intel adapter and the same Realtek adapter (a ROCK 5B+), each of them once as the box and once as the client.

| Test | Result |
|---|---|
| A key for one client, `new` over ssh and `install`, the client under bluetoothd | **works,** over the L2CAP channel and the GATT service, with no pairing messages in the capture |
| A key for any client, loaded after the client connected | **works:** in ten first contacts the key was accepted nine times at once. The other one lost its first packet, as above; the client didn't try again yet then. |
| Five restarts of the client's bluetoothd, each followed by a connection | five connections; two of them needed the second try |
| A console login with an ssh key, `given` in the access list | works; 300 kB of output arrived unchanged |
| A forward (`-L`), with the same login | works; a 1 MB download arrived unchanged |
| An ssh key the user doesn't have, a user the list doesn't name, a port it doesn't allow | all three refused |
| `use`, with the box found by name in a scan | works |
| The box has lost the key and is in pairing mode | the client says so, and nothing was paired |
| bluetoothd has forgotten the box | the client says how to put the key back, and doesn't connect |
| The own backend as the box, a client without bluetoothd | works |
| `/etc/btconsole/clients`, `keys.d` with the wrong permissions, a file taken away | as described above |
| An access list that lets `@NAME` in, and one that refuses it | as described above. `-` for an address has only been through the unit tests (`tests/access-test.c`). |

**Service access,** on 1 January 2027, with the same two machines. The ROCK was the box unless the table says otherwise.

| Test | Result |
|---|---|
| A device's key made from a master key, twice | the same key both times |
| The technician's link key, on the adapter it was made for | **works,** and starts the service menu without a login |
| A link key made for another address, with the address in its line changed | refused |
| Off the air | nothing was heard from the box in 5 seconds, and a login didn't connect |
| Opened by the command, and by holding a button (a key press sent to an input device; a short press did nothing) | a login works |
| A session longer than the window | goes on to its end |
| A new forward, over a link that was still up after the window closed | refused, and the client says why |
| `on-demand-boot`, with a start of the machine simulated by a time namespace | on the air for what was left of the window; not after a restart of the daemon alone |
| Pairing mode while the console is off the air | advertises while it is open, and is silent after |
| The own backend as the box | the same: no LE advertisement when closed, and a login works when open |

One thing in these tests didn't come from btconsole's settings. At first the ROCK could be heard, and connected to, while the console was off the air. Its controller was still sending an advertisement that the kernel no longer knew of, without btconsole's service in it. The daemon refused the login. We don't know what had left it there, and once it was switched off it didn't come back in any of these tests. Cutting the power to the adapter should clear it, but we haven't tried that.

**Not tested yet:**

- **A box on the bluetoothd backend.** `install` writes the same files there as on a client.
- **Classic with AES-CCM.** It needs two adapters that both do Secure Connections over Classic. Until it is tested, only LE keys are stored.
- **An LE adapter without Secure Connections.**
- **Many clients at once** with a key for any client.

## Order of work

1. Try a key that is loaded after the client connected. **Done.**
2. The key itself: the line, the link key made from it, with test vectors and a fuzzer for the parser. **Built.**
3. btshare: `bts_set_keys()`, with its tests. **Built.**
4. Keys for one box and one client: `new`, `install`, `show` and `/etc/btconsole/keys.d/`, on the share and own backends. **Built.**
5. The client's side of [not falling back](#not-falling-back-to-pairing), the link report and the access list. **Built.**
6. The client under bluetoothd. **Built.**
7. Keys for any client, `use`, and `@NAME` in the access list. **Built.**
8. Service access: `--master`, `--link-key`, and a console that is on the air only when asked for. **Built.**

## Why not a key exchange

An earlier version of this design had the client make a key pair (ML-KEM-768 and X25519), and the box answer it, so that neither file was secret. But the answer has to come back over ssh or a cable anyway, and those keep a secret as well. The client's key then added only its address. Leaving it out saves an algorithm, two file formats and a private file, and makes keys possible that are made centrally or that fit any client. What it costs is that the line must be kept secret on its way.

## Open questions

- **A new key after the first contact:** the two sides could replace a key for any box by a random one for the pair, over the encrypted link. A stolen key would then no longer open boxes that have been in use. Someone who recorded the first contact could still follow, though.
- **`given` by default:** should installing a key also write an access-list line that refuses the device over a paired link? It is safer, and changes a file that people edit by hand.
