# btclient

btclient is a small console client for `btconsole serve`. It is meant for machines where the 600 KB `btconsole` binary is too large, such as a 32-bit RISC-V board with a few megabytes of free RAM, an initramfs or a rescue image. The static binary is about 90 KB.

btclient has its own releases, separate from btconsole's. It is not in the btconsole releases or packages.

## Download

Each btclient release has one static binary per architecture, and no installer. The releases are tagged `btclient-vX.Y.Z` and are listed on the [releases page](https://github.com/remcovanmook/bt-console/releases). Download the binary for your architecture and make it executable:

```bash
curl -fsSLO https://github.com/remcovanmook/bt-console/releases/download/btclient-v0.1.0/btclient-linux-riscv32
chmod +x btclient-linux-riscv32
```

The release notes list the available architectures. `SHA256SUMS` in each release has the checksums.

The `releases/latest` link always points to btconsole, so a btclient download URL must name the tag.

## Usage

```bash
sudo btclient -S                     # list the btconsole boxes in range
sudo btclient -P nanopi              # pair with the box of that name, then open the console
btclient AA:BB:CC:DD:EE:FF           # open the console
btclient -u root AA:BB:CC:DD:EE:FF   # log in as root with an ssh key
```

Type `~.` at the start of a line to quit, and `~~` to send a tilde.

| Option | Meaning |
|---|---|
| `ADDRESS` | The box's Bluetooth address. |
| `CHANNEL` | The box's RFCOMM channel, after the address. The default is 22. |
| `NAME` | With `-P` only: the box's name, or a part of it of at least three characters that only one box in range has. |
| `-P` | Pair with the box before connecting. The box must be in pairing mode. Needs root. |
| `-S` | Scan for five seconds and list the btconsole boxes found, with address, signal strength and name. Needs root. |
| `-c` | Use RFCOMM only. |
| `-l` | Use Bluetooth LE only. |
| `-r` | The address is an LE random address. Implies `-l`. |
| `-p PSM` | The PSM of the box's L2CAP channel, if it is not 0xc3. |
| `-i hciN` | Connect from this adapter. The default is the first one. |
| `-u USER` | Log in as this user with an ssh key. |
| `-I FILE` | Offer this key file first. |
| `-k` | Print the kernel log that the box has buffered. The box must run with `--kmsg`. |
| `-s DIR` | The directory that holds btclient's pairing keys. The default is `/var/lib/btclient`. |
| `-V` | Print the version. |

## Features

btclient supports the same console features as `btconsole ADDRESS`:

- It tries the box's L2CAP channel over Bluetooth LE first. It starts RFCOMM half a second later, or immediately if the L2CAP attempt fails, and uses whichever connects first.
- If neither connects, it uses the box's GATT service (the Nordic UART Service). If the service reports a PSM other than the one already tried, btclient opens the L2CAP channel on that PSM. Otherwise it runs the console over the service, which is slower.
- It logs in with an ssh key from ssh-agent, `~/.ssh/id_ed25519` or `~/.ssh/id_ecdsa`. The box checks the key against the user's `authorized_keys`. If no key is accepted, the box shows its normal login prompt.
- It reports the terminal size when the session starts and whenever the window is resized.
- It removes the box's link report from the output, and prints a warning unless the report says the link uses Secure Connections with a 16-byte key.

These `btconsole` features are not in btclient:

- connecting by name. btclient has no hosts file: `-P NAME` prints the box's address, and later connections use that address.
- BLE serial adapters
- port forwarding
- `ping`

## Pairing and keys

The kernel needs the key from a pairing before it can encrypt the link. How it gets that key depends on what else runs on the machine.

### bluetoothd or `btconsole serve` is running

btclient connects and changes nothing on the adapter. Scan and pair with the tools of the program that manages the adapter, for example `bluetoothctl`. `btclient -S` and `btclient -P` print an error in this case.

### Nothing else manages the adapter

btclient then uses [btshare](https://github.com/remcovanmook/btshare), a library that lets several programs use one Bluetooth adapter with no daemon in charge. Before it connects, btclient joins the adapter through btshare, which does the following:

1. It loads the keys from earlier pairings into the kernel.
2. It switches the adapter on.

`btclient -S` scans for boxes. It lists the devices that advertise the service of `btconsole serve`, so other Bluetooth devices are not shown.

`btclient -P ADDRESS` also pairs with the box and stores the new keys. `btclient -P NAME` scans first to find the address of the box with that name, and prints it. Put the box in pairing mode first, with `btconsole pairing --now` or its pairing button. Pairing uses "just works" and runs over LE, or over classic Bluetooth with `-c`. If both adapters support Secure Connections, an LE pairing also produces the key for RFCOMM.

A pairing normally takes one or two seconds. If it has not finished after five seconds, btshare cancels it and tries again, up to three times.

Other programs that use btshare can use the adapter at the same time, for example to advertise or to scan.

### Who may do this

Joining an adapter, scanning and pairing need root, because the kernel asks for a capability that covers the whole network.

btshare has a helper that lifts this for the members of one group. If `btshare-helper` is installed (see btshare's README), the members of its group can run `btclient -S` and `btclient -P` without `sudo`. The key files stay readable by root only.

Without root and without the helper, btclient can still connect if the keys are in the kernel already, because an earlier run with rights has loaded them. The adapter stays on and keeps its keys until it is unplugged. Running btclient with rights once after boot is therefore enough.

### Another program uses the adapter directly

Some programs take the adapter for themselves and bypass the kernel's Bluetooth support, for example `ble-ha` on the ESP32-S31 Linux image. While such a program runs, btclient cannot use that adapter. It prints an error that says so. Stop the other program first.

### How btclient decides

bluetoothd and `btconsole serve` both run an SDP server, which listens on L2CAP PSM 1. If that PSM is in use, and no program that uses btshare accounts for it, the adapter is managed by another program and btclient leaves it alone.

This check does not detect a bluetoothd that runs without an SDP server, which can be the case with `ControllerMode = le`. On such a machine, build btclient with `OWN=`.

### Where the keys are stored

The keys are in btshare's directory, `/var/lib/btshare/<adapter>/<device>/info`, in the same format that bluetoothd uses. Every program that uses btshare uses the same directory. Use `-s DIR` for another one, for example on a writable flash overlay; this needs root.

btshare also reads the keys in bluetoothd's directory, `/var/lib/bluetooth`. btclient never writes there. A pairing made with `bluetoothctl`, or with btclient 0.1, therefore still works when bluetoothd is not running. If a device has keys in both directories, the ones in btshare's directory are used.

The keys are kept out of bluetoothd's directory because some systems start bluetoothd when they find a pairing there. The ESP32-S31 Linux image does this at boot, and it then no longer starts its Home Assistant proxy.

The other side of this is that bluetoothd does not know the pairings that btclient made. While bluetoothd runs, a connection to a box that was paired with `btclient -P` fails. To share a pairing with bluetoothd, pair with `-s /var/lib/bluetooth`, or copy the device's directory there.

To remove a pairing, delete the device's directory.

### What btclient checks before it connects

- **Every link is encrypted.** btclient asks the kernel for an encrypted link on all three ways in: the L2CAP channel, RFCOMM and the GATT service. If the kernel refuses the request, btclient does not connect.
- **A stored key, where btclient has joined the adapter.** It connects only to a box that has a key in the key directory (btshare's, or bluetoothd's), and only over the kind of link that key is for (LE, classic, or both), and otherwise says to pair first. A member of btshare's group who can't read the key files isn't held to this: the kernel has the keys, and btclient can't see them. Without this check the kernel would pair silently with whatever device answers at the box's address. Where bluetoothd or `btconsole serve` manages the controller, or btclient does not run as root, it cannot see the keys and relies on the kernel.
- **The box's link report.** A box says how the link is protected before it sends anything else. btclient warns when that report says the link is weak, and also when output arrives with no report at all.

### Limitations

- Between runs of btclient, the machine does not respond to pairing requests from other devices.
- If the kernel replaces a key during a session, the new key is not stored.

## Building

```bash
make                 # static build with the system's C library
make GATT= KEYS=     # leave out the GATT service and ssh-key logins
make OWN=            # leave out joining, scanning and pairing (own.c and btshare)
make HARDEN=1        # position-independent, with the stack protector
ZIG="python3 -m ziglang" ./cross-build.sh riscv32 aarch64
```

The default build needs the sources of btshare. `btshare.sh` fetches them with git, at a fixed commit, into `btshare-src` the first time. To use a checkout of your own: `make BTSHARE=/path/to/btshare`. Only the parts of the library that btclient uses are compiled in. `HELPER` is the path where btshare's helper is installed, `/usr/libexec/btshare-helper` by default.

A build against musl is about 115 KB. A build against glibc is about 1 MB.

The release binaries are built without `HARDEN`: no stack protector and not position-independent, unlike btconsole's own releases. That is a choice for size and for machines without an MMU, where a static position-independent binary may not load. Where neither matters, build with `HARDEN=1` (`HARDEN=1 ./cross-build.sh aarch64`).

`cross-build.sh` uses zig to build static musl binaries into `dist/`. Without arguments it builds every architecture that `tools/cross-build.sh` builds `btconsole` for, and also riscv32. The riscv32 build targets RV32IMAC with the soft-float ABI. This matches the Buildroot musl userland of the ESP32-S31 Linux port.

### printf without floating point

The GATT client and the key login come from the btconsole sources (`src/gatt.c`, `src/clientauth.c` and the files they depend on). These sources use `printf`, and so does btshare. The C library's `printf` supports long doubles, and on a 32-bit machine without an FPU this links in 128-bit soft-float arithmetic. `sscanf` links in the matching parser.

To avoid this, btclient links its own `printf.c`, which supports strings and integers only. The three `sscanf` calls in the shared sources were replaced with hex parsers. Together this reduced the riscv32 binary by 40 KB and the x86_64 binary by 22 KB.

## Making a release

btclient is versioned separately from btconsole. Its tags are `btclient-vX.Y.Z`. btconsole's version ignores these tags, and btclient's version ignores btconsole's `vX.Y.Z` tags.

1. Tag the commit: `git tag -a btclient-vX.Y.Z` and push the tag.
2. On a Linux build host with zig, at the tag, run `btclient/release.sh`. It builds every target into `release/btclient-vX.Y.Z/`, with `SHA256SUMS` and `btclient-licenses.txt`, and writes the release notes to `release/btclient-vX.Y.Z.notes`. With `MINISIGN_KEY=FILE` it also signs `SHA256SUMS`.
3. Upload it as a draft: `btclient/release.sh --draft`, or `gh release create btclient-vX.Y.Z --draft --verify-tag --latest=false --title "btclient vX.Y.Z" --notes-file release/btclient-vX.Y.Z.notes release/btclient-vX.Y.Z/*`.
4. Publish it with `gh release edit btclient-vX.Y.Z --draft=false --latest=false`.

A btclient release must never be marked as the latest release. The btconsole installer is downloaded from `releases/latest/download/`, and that link follows the latest release. When publishing in the GitHub web interface, clear "Set as the latest release".

## Sizes

These are stripped static musl builds, made with zig 0.17.1 at `-Os`.

| Build | x86_64 | riscv32 |
|---|---|---|
| Default | 116 KB | 112 KB |
| `GATT= KEYS=` | 61 KB | 57 KB |
| `OWN=` | 81 KB | 79 KB |
| `GATT= KEYS= OWN=` | 14 KB | 13 KB |
| btconsole | 645 KB | 609 KB (riscv64) |

Joining, scanning and pairing through btshare take about 35 KB. That is 25 KB more than btclient's own code for it took, up to version 0.1. For that it follows btshare's rules, shares the adapter and the keys with other programs, and works without root where the helper is installed.

The default build also uses 34 KB of zero-initialised memory at run time. The allocator takes 16 KB, the GATT client's packet queue 8 KB and the key login's state 7 KB.

## Testing

Tested on aarch64 with kernel 6.1, without bluetoothd, on a USB adapter, against a `btconsole serve` on a second adapter:

- scanning with `-S`, which listed the four `btconsole serve` boxes in range
- pairing with `-P` by address and by name, with the box in pairing mode; the key file is in `/var/lib/btshare`
- pairing with a box that is not in pairing mode: refused, with a message, in about four seconds
- pairing again with a box that is paired already
- sessions over the L2CAP channel, over RFCOMM and with `-l`, as root and as a normal user, each up to the box's login prompt
- a connection with no key in the kernel: the join loads it from the key file
- scanning and connecting while another program that uses btshare advertises on the same adapter
- with btshare's helper installed: scanning and pairing as a normal user; the key file belongs to root

Tested on x86_64 with kernel 7.0 and bluetoothd running:

- `-S` and `-P` are refused, and nothing is created or changed

Not tested yet:

- a login that is completed with an ssh key
- riscv32 hardware. Under qemu the binary starts, parses its arguments and opens sockets.
