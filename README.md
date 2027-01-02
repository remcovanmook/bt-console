# bt-console

A Bluetooth console for headless Linux boxes, in one static binary with no dependencies: a `login:` prompt, the kernel log and port forwarding, from a laptop paired with the box once. It works when the network doesn't: a router that lost its configuration, a single-board computer without a serial header, a box whose userspace is in trouble.

```
laptop$ btconsole nanopi
[btconsole] connected to AA:BB:CC:DD:EE:FF channel 22; ~. to quit

nanopi login:
```

- **It brings the Bluetooth stack it needs.** With BlueZ running, it works through `bluetoothd`. Without it, with no bluetoothd and no D-Bus, it [uses the adapter itself](#without-bluez) through the kernel: pairing, SDP and GATT, shared with any other program that follows the same rules. The kernel's Bluetooth support is all the box needs.
- **Console, kernel log, ports.** A login session on a pty; [the kernel log](#connect) as a serial console with `console=ttyS0` shows it, before anyone logs in; and [forwards](#port-forwarding) to ports on the box's localhost, `ssh -L` style, for ssh, a web UI or WireGuard, and from it, `ssh -R` style, for a package manager to fetch through a proxy on the laptop.
- **Logs in with your ssh keys.** A key in the user's `~/.ssh/authorized_keys` on the box, from your agent or `~/.ssh`, logs you in without a password, on the console and for the forwards; an [access list](#access-list) can make a user key-only. It's ssh's keys, not ssh: the Bluetooth link's encryption protects the session ([Keys](#keys)).
- **Classic and Low Energy.** Over RFCOMM and [BLE](#bluetooth-low-energy); the client takes whichever answers first.
- **Most shapes and sizes.** 650 KB to 1 MB, statically linked with musl, for x86_64, i386, aarch64, armv7, armv6, armv5, riscv64, mips, mipsel, mips64, mips64el, ppc64le, 32-bit PowerPC and LoongArch. It sets itself up for systemd, OpenWrt's procd, OpenRC, runit or sysvinit, and comes as `.deb`, `.rpm`, Alpine and OpenWrt packages too.
- **Clients** for Linux (the same binary), macOS and Windows. The client is also a terminal for BLE serial adapters on a switch's or router's console port.

Only devices you've paired get a prompt, and the link is encrypted. The client tells you how well, and warns you loudly when it isn't. [Security](#security) says what that covers and what it doesn't.

## Quick start

**1. On the box,** as root: install and start the server.

```bash
curl -fsSLO https://github.com/remcovanmook/bt-console/releases/latest/download/btconsole-install.ps1
sudo bash btconsole-install.ps1
```

**2. On your computer:** the same two lines, with `bash btconsole-install.ps1` on macOS, or `sudo bash btconsole-install.ps1 -- --client` on Linux. Windows: see [Install](#install).

**3. Pair,** once: open pairing mode on the box, then, within 2 minutes, pair from your computer (see [Pair](#pair)).

```bash
sudo btconsole pairing --now
```

**4. Connect:**

```bash
btconsole nanopi           # over Classic Bluetooth or Low Energy, whichever answers first
```

`~.` at the start of a line quits. Settings go in `/etc/btconsole/btconsole.conf`. The rest of this page is the detail.

## Install

One installer for every machine. It works out which build this machine needs, downloads it, checks it against the SHA-256 it carries, and installs it.

**On the box**, the server, as root:

```bash
curl -fsSLO https://github.com/remcovanmook/bt-console/releases/latest/download/btconsole-install.ps1
sudo bash btconsole-install.ps1
```

It installs `btconsole`, sets it up as one service for the box's init system (systemd, OpenWrt, OpenRC, runit or sysvinit) and starts it. The box needs a Bluetooth controller. If BlueZ (`bluetoothd`) runs, btconsole works through it; if not, it [owns the controller itself](#without-bluez), with no BlueZ or D-Bus to install.

**On your computer**, the client:

| | |
|---|---|
| **macOS** | the same two lines, with `bash btconsole-install.ps1` (no sudo needed) |
| **Linux** | the same two lines, with `sudo bash btconsole-install.ps1 -- --client` |
| **Windows** (PowerShell) | `iwr https://github.com/remcovanmook/bt-console/releases/latest/download/btconsole-install.ps1 -OutFile btconsole-install.ps1`<br>`powershell -ExecutionPolicy Bypass -File btconsole-install.ps1` |

**Notes:**
- **The installer needs bash and openssl.** On OpenWrt: `opkg install bash openssl-util`; on Alpine: `apk add bash openssl`. Without `curl`, use `wget` for the first line.
- **Windows** installs for your user only, no administrator needed. The client isn't code-signed, so Smart App Control blocks it.
- **Packages:** if you'd rather use the package manager, each [release](https://github.com/remcovanmook/bt-console/releases) has one for most systems, all with the same static binary, the service files and the man pages:

  | | Architectures | Install with |
  |---|---|---|
  | Debian, Ubuntu, Raspberry Pi OS: `.deb` | amd64, i386, arm64, armhf, armel, riscv64, ppc64el, mips and mipsel (EdgeOS), and for Debian ports powerpc, loong64 and mips64el | `sudo apt install ./btconsole_*_arm64.deb` |
  | Fedora, RHEL, openSUSE: `.rpm` | x86_64, i386, aarch64, armv7hl, riscv64, ppc64le, loongarch64 | `sudo dnf install ./btconsole-*.aarch64.rpm` |
  | Alpine: `.apk` | x86_64, x86, aarch64, armv7, armhf, riscv64, ppc64le, loongarch64 | `apk add --allow-untrusted ./btconsole_*_aarch64.apk` |
  | OpenWrt: `.ipk` and `.apk` | most targets: x86_64, i386_pentium4, aarch64 (generic, cortex-a53, -a72, -a76), ARM with and without an FPU, mips_24kc, mipsel_24kc, mips64_octeonplus, powerpc, loongarch64, riscv64 | below |
  | Any Linux: `btconsole-linux-ARCH.sh` | x86_64, i386, aarch64, armv7, armv6, armv5, riscv64, mips, mipsel, mips64, mips64el, ppc64le, powerpc, loongarch64 | `sudo sh btconsole-linux-aarch64.sh` (what the installer runs) |
  | Arch, Void, Gentoo, Nix, Buildroot, Yocto | built from source | the recipes in [packaging/recipes](packaging/recipes/README.md) |
  | macOS: `btconsole-macos.sh`; Windows: `btconsole-windows-x64.exe`, `-arm64.exe` | Apple silicon and Intel; x64 and arm64 | the installer, or run them as they are |

  The release also has the source (`btconsole-vX.Y.Z-src.tar.gz`, and basu's, which the Linux builds link in) and `SHA256SUMS` for all of it. A first install enables and starts the service; an upgrade leaves the running one alone, since a restart would end open console sessions, and says so: restart it when no one is on the console.
- **OpenWrt** has packages for most targets, which need neither bash nor openssl: MediaTek Filogic and other Cortex-A53 routers (`aarch64_cortex-a53`), Raspberry Pis, IPQ40xx and mvebu, x86, the MIPS ones (ath79, lantiq, ramips: `mips_24kc`, `mipsel_24kc`) and Octeon (EdgeRouters: `mips64_octeonplus`). They bring `kmod-bluetooth` with them, and enable and start the service. Download the one for the router's architecture from the release, then:
  - OpenWrt 25.12 and later: `apk update && apk add --allow-untrusted ./btconsole_*_aarch64_cortex-a53.apk` (it isn't signed with OpenWrt's key). `cat /etc/apk/arch` shows the architecture.
  - OpenWrt 24.10 and earlier: `opkg update && opkg install ./btconsole_*_aarch64_cortex-a53.ipk`. `opkg print-architecture` shows the architecture.
- **UniFi:** the consoles on UniFi OS (Dream Machines, Cloud Gateways, the Dream Router, UniFi Express, Cloud Key Gen2) are Debian on arm64: `dpkg -i btconsole_*_arm64.deb` as root. A firmware update replaces the system and takes it away; install it again after one. The USG and the EdgeRouters on EdgeOS take the `mips` deb (Octeon) or the `mipsel` one (ER-X), if their kernel has Bluetooth for a USB dongle.
- **Home Assistant OS** (Green, Yellow, a Raspberry Pi, an x86 box) installs nothing on the host, so btconsole is an add-on there. It runs through the host's Bluetooth beside Home Assistant's own, and its console has the `ha` command: a way in when the network is gone.
  1. **Add the repository:** Settings > Add-ons > Add-on Store, the ⋮ menu > Repositories, and add `https://github.com/remcovanmook/bt-console`.
  2. **Install btconsole** from the store. The box builds the add-on itself: it fetches its own architecture's `btconsole-linux-ARCH.sh` from the release and checks it against `SHA256SUMS`.
  3. **Configuration tab:** put your public key in **Authorized keys** (`ssh-ed25519 ...` or `ecdsa-sha2-nistp256 ...`), or set a **Password**. You log in as root.
  4. **Start it.** With **Pairing mode when it starts** on (the default) and no device paired yet, the box can be paired for 2 minutes: pair your computer with it now ([Pair](#pair)).
  5. **Connect:** `btconsole` on your computer finds the box and logs in with your key.
  6. **Another device later:** turn **Pairing mode every time it starts** on, restart the add-on, pair, and turn it off again.

  The pairings are the host's; btconsole's own settings and access list are in the add-on's data and survive updates. [Its documentation](packaging/homeassistant/btconsole/DOCS.md) has the rest: port forwarding to Home Assistant's web interface, and what it can't do.
- **Uninstall:** run the installer again with `-- --uninstall`. Your settings are kept.

## Pair

Only paired devices get a console. Open **pairing mode** on the box. It stays open for 2 minutes and accepts the first device that pairs. The box shows up over Bluetooth LE only: your computer pairs over LE and gets the classic key from the same pairing, so both RFCOMM and LE work afterwards.

```bash
sudo btconsole pairing --now
```

Then pair from your computer:
- **macOS:** `btconsole NAME`; macOS pairs as it connects. System Settings doesn't list a box that is discoverable over LE only.
- **Windows:** Settings → Bluetooth & devices → Add device → Bluetooth → **Show all devices** → the box's name. Without "Show all devices", Windows doesn't list an LE device it can't tell the kind of.
- **Linux:** `bluetoothctl`, then `scan on`, and `pair` with the address shown next to the box's name.

A device without Bluetooth LE (an old laptop, a classic-only serial app) can't see the box this way: `sudo btconsole pairing --now --classic` makes it discoverable over classic too. A box without a shell at hand can open pairing mode by [a button](#pairing-by-button).

**Pair over LE, as above.** A computer that pairs over classic gets no LE key, and when an LE link from it drops, bluetoothd on the box forgets it, classic key and all. [docs/PAIRING.md](docs/PAIRING.md) explains, and has the fixes.

### Keys without pairing

A box and a client that both run Linux can be given the key for their link, instead of making one in a Bluetooth pairing. This avoids the P-256 curve that pairing rests on, and it can be done before the box is ever switched on. Run this on the client, with the address of its Bluetooth adapter:

```bash
ssh root@BOX btconsole devices key new laptop --client AA:BB:CC:DD:EE:FF | sudo btconsole devices key install --restart-bluetoothd -
```

`key new` makes a key on the box, puts it in place there and prints it. `key install` puts it in place on the client. `--restart-bluetoothd` is needed where bluetoothd runs, because it reads its keys only as it starts. It ends every Bluetooth connection of that machine.

- **The key is a secret,** like an ssh private key. Whoever has it can connect to the box, up to the login.
- **A key for any client:** leave out `--client`. This needs a box without bluetoothd.
- **Images and Ansible:** put the key in `/etc/btconsole/keys.d/NAME.key` on the box, owned by root and with mode 0600.
- **The client doesn't pair with such a box any more.** If the box has lost the key, the connection fails and btconsole says so.
- **Devices at customers:** each one can have its own key made from a master key, for a technician, and a console that is on the air only after a button is held (`on-demand`). See [service access](docs/LINK-KEYS.md#service-access-to-devices-in-the-field).
- **Bluetooth LE only.** macOS, Windows and phones can't be given a key, and go on pairing.

[docs/LINK-KEYS.md](docs/LINK-KEYS.md) has the details, and what a stolen key gives away.

## Connect

```bash
btconsole nanopi           # by the box's Bluetooth name, or a unique part of it
btconsole --list           # the names btconsole knows
btconsole scan             # paired devices, and what an LE scan finds
btconsole ping nanopi      # is the console there? -c 5 repeats, --all tries each transport
```

Type `~.` at the start of a line to quit. A name is looked up in `~/.btconsole/hosts` (`%USERPROFILE%\.btconsole\hosts` on Windows), among the computer's paired devices, and in an LE scan; one found that way is saved in the hosts file, so it keeps working if the box is renamed.

When what you typed hasn't been answered after 0.3 s, typically while the Bluetooth link wakes up after a pause, the cursor turns into a blinking block (an underline if the box set a block). It turns back as soon as anything arrives; while you type a password, which nothing echoes, it stays a block until the box answers.

**Which transport:** the client tries RFCOMM (Classic Bluetooth) and the box's L2CAP channel (Bluetooth LE) at once, Bluetooth LE first where it has worked before and RFCOMM after a head start of at most 0.75 s, and keeps whichever opens first; the other is closed before anything is sent. The box's GATT service is used only when neither opens. Windows uses RFCOMM, and the service only with `--no-rfcomm` or when it knows no classic address. `--no-rfcomm` and `--no-ble` take one of them out. Without options the client prints only the session and what went wrong; `-v` says what it connected to and over what, `-vv` which attempt started when and why one lost. The hosts file remembers the winner and how long it took, a line per box:

```
nanopi   classic=AA:BB:CC:DD:EE:FF channel=22 le=AA:BB:CC:DD:EE:FF/public last=l2cap l2cap_ms=310 rfcomm_ms=1150
```

`name address [channel]` lines work too, and `~/.bleconsole/hosts` (`name address [public|random] [profile]`) is read where it exists.

**`btconsole ping`** asks the console for a one-line answer without starting a login, and times it:

```
connected to nanopi (AA:BB:CC:DD:EE:FF) channel 22 in 125 ms
  pong in 61 ms: host nanopi, btconsole 0.2.3, up 3d 4h, 0 sessions open
  link: encrypted: Secure Connections, Just Works pairing
```

If the console doesn't answer, an SDP query says whether the box itself is there ("the box answers, but channel 22 doesn't"). Exit status 0 means a pong came back.

**`btconsole --dmesg nanopi`** (or `-k`) starts with the kernel log the box has buffered, then carries on with the login prompt and new messages, when the box runs `btconsole serve --kmsg` (see [Settings](#settings)). It is meant for a box whose userspace is in trouble: login fails, the disk is full, the OOM killer is busy. Once you're logged in, `dmesg -w` does the same. A box without `--kmsg` ignores it.

**Nothing appears before the connection closes:** the box refused you, usually because this computer isn't paired with it. The box's log says why: `journalctl -u btconsole`, or `logread` on OpenWrt.

## Keys

The box takes your ssh keys, as sshd does: a key in the user's `~/.ssh/authorized_keys` on the box logs that user in without a password. This works in all three clients (Linux, macOS and Windows) from 0.7.

**This is not ssh over Bluetooth.** No ssh protocol runs: no sshd, no key exchange, no host keys. The session is protected by the Bluetooth link's encryption, from pairing, and by nothing else. btconsole borrows only ssh's public key authentication framework (your keys, your agent, `authorized_keys`, ssh's signature format) to sign a challenge instead of typing a password. [SECURITY.md](docs/SECURITY.md#key-logins-ssh-keys-not-ssh) says what that does and doesn't protect.

```bash
btconsole kim@nanopi              # as kim; or -l kim
btconsole nanopi                  # as your own user name, as ssh does
btconsole -I ~/.ssh/lab_ed25519 nanopi   # offer this key first
```

- **Which keys:** `-I FILE` (or the hosts file's `identity=` for that user) first, then ssh-agent's, then `~/.ssh/id_ed25519` and `~/.ssh/id_ecdsa`. Ed25519 and ECDSA P-256, and their FIDO (`sk-`) forms through the agent; RSA keys aren't offered. An encrypted key file works through the agent (`ssh-add` it); without one the client says so if no other key works.
- **No key works:** a user you named (`kim@`, `-l`, `user=`) gets the box's password prompt for that user; with no user named, the box asks the name as before. A user whose access-list line says `key` is refused instead ([Access list](#access-list)).
- **The hosts file** keeps a box's user and key: `nanopi classic=... user=kim identity=~/.ssh/lab_ed25519`. `identity=USER:FILE` is that user's key, and a line can have several: with `identity=root:~/.ssh/root_sk` beside it, `btconsole root@nanopi` offers that key first.
- **The client asks, the box answers.** The client's first bytes name the user and a key; the box answers with a challenge only for a key that would log in, so a FIDO key or a confirming agent is asked only for a signature that counts. The signature covers the box's address, the purpose and a fresh nonce, and is an ssh signature in its own namespace (`btconsole`), so it can't be replayed elsewhere, nor an ssh login's here. A box before 0.7 hands it to its getty, and the client then erases that line: you get the usual `login:` prompt.
- **The agent:** on Linux and macOS the one at `SSH_AUTH_SOCK` (on macOS the system's, which also holds keys whose passphrase is in the Keychain: `ssh-add --apple-use-keychain`); on Windows OpenSSH's `ssh-agent` service. On Windows `~` is your profile folder: `%USERPROFILE%\.ssh\id_ed25519`.
- **The client goes by the box's report** to tell a btconsole box from a serial adapter, which must not be sent anything: over the box's LE channel it knows; over RFCOMM or GATT, once the box has sent its link report on an earlier connection (`box=btconsole` in the hosts file), or when you named a user.
- **On the box:** sshd's rules for `authorized_keys`: the file, `~/.ssh` and the home directory must belong to the user (or root) and not be writable by others; lines with `command=`, `from=`, `principals=`, `cert-authority`, `expiry-time=`, `no-pty` or an option btconsole doesn't know are skipped, since it can't honour them (`restrict` and the other `no-` options are fine); a locked or expired account is refused. For root on OpenWrt, `/etc/dropbear/authorized_keys` counts too. `btconsole serve --no-pubkey` turns keys off.
- **The box's log names the key:** `logged in as kim with ED25519 key SHA256:... (/home/kim/.ssh/authorized_keys:3; access list line 2)`; `-v` on the client says which key it used.

## Bluetooth Low Energy

The box offers the same console over BLE, for clients without RFCOMM such as iPhones, and `btconsole` prefers it where it has worked before (see [Connect](#connect)). `btconsole` is also a terminal on BLE serial adapters (Airconsole LE, HM-10, anything with a Nordic UART Service).

**A BLE serial adapter** on a switch's or router's console port:

```bash
btconsole scan                     # adapters in range (Windows: add the device in Settings instead)
btconsole airconsole-4f            # by name, or a unique part of it; ~. quits
btconsole -b 115200 airconsole-4f  # Airconsole: set the serial line's speed
btconsole --profiles               # the adapters it knows
```

**The box's console over BLE** is on by default, next to RFCOMM (with BlueZ, 5.62 or later; `no-ble` in the [settings](#settings) turns it off):

```bash
sudo btconsole pairing --now                 # the same pairing, devices and passkey (see Pair)
laptop$ btconsole --no-rfcomm nanopi         # over BLE only
```

A phone connects with any BLE terminal app that knows the Nordic UART Service, one session at a time. `btconsole` itself, on Linux and macOS, uses an L2CAP channel the server offers next to it: quicker to connect, and several sessions at once. [docs/BLE.md](docs/BLE.md) has the adapters, the differences between the three clients, how the server works, and troubleshooting.

## Port forwarding

`btconsole -L` reaches ports on the box's localhost over the same Bluetooth link as the console, ssh style: ssh, a web UI, or WireGuard for a full IP path, when the box's network is down. The box allows it per device and per port, and nothing by default:

```bash
sudo btconsole devices allow "Kim's MacBook" --forward 22/tcp      # on the box
laptop$ btconsole -L 2222:22 nanopi                               # the console, and the forward beside it
laptop$ ssh -p 2222 kim@localhost                                 # in another terminal
```

The forwards end with the console (`~.`, or logging out). `-N` gives the forwards without a console, until `^C`. `-L 0:22` takes a free local port, and says which.

**Forwarding logs in,** as the console does: with a [key](#keys), or else the user's password, which the client asks for (`kim@nanopi's password (for forwarding):`) before the console starts. The console then goes by that login and asks nothing more. The ports are per user: `forward=` on the line the user logs in by.

`btconsole -R 3128 nanopi` is the other way round: port 3128 on the box's localhost reaches port 3128 on the laptop's, so that a package manager on a box without a network can fetch through a proxy on the laptop (`http_proxy=http://127.0.0.1:3128`). TCP only, ports 1024 and up, and if the port is in use on the box, `btconsole` says so and exits.

About 1.2 Mbit/s over Classic Bluetooth from Linux, 0.5 from a Mac. [docs/FORWARDING.md](docs/FORWARDING.md) has the rules, WireGuard, and how it works.

## Settings

Options for the server go in `/etc/btconsole/btconsole.conf`, on every init system: one a line, by its long name without the dashes (`idle-timeout 15m`, `kmsg warn`, `command picocom -b 115200 /dev/ttyUSB0`). The installed file lists the common ones, commented out. Options on `btconsole serve`'s command line win over the file. `btconsole serve --help` lists them all. The ones you're most likely to want:

| Option | Default | What it does |
|---|---|---|
| `--adapter hciN` or `--adapter ADDRESS` | every adapter | Only this Bluetooth adapter. By address (`AA:BB:CC:DD:EE:FF`), it follows a USB dongle whatever `hciN` it gets, and the console listens on that adapter only. Without it, every adapter is used, including ones plugged in later. |
| `--idle-timeout T` | off | Log a session out after `T` with no key pressed (`90`, `15m`, `1h`), with a warning a minute before. Output doesn't count, so a forgotten `top` doesn't keep a session open. |
| `--first-input-timeout T` | `30s` | Drop a connection that sends no key at all within `T` of connecting, without a warning. `0` turns it off. |
| `--kmsg` or `--kmsg=LEVEL` | off | Put the kernel log on the console, as a serial console with `console=ttyS0` would: at the login prompt, in a session, whoever is logged in. `LEVEL` and more urgent are shown: `emerg`, `alert`, `crit`, `err`, `warn`, `notice`, `info` (the default) or `debug`. A client gets new messages only; `btconsole --dmesg` asks for the buffered log first. **Any paired device sees the kernel log without logging in:** see [Security](#security). It is on every transport, BLE too. To watch without typing, set `--first-input-timeout 0` too, or press a key. |
| `--channel N` | 22 | RFCOMM channel. |
| `--max-sessions N` | 8 | Sessions open at once, on every transport together. One device gets all but one of them at most: the last is another device's to take. |
| `--no-ble`, `--psm`, `--name` | on, `0xc3`, the adapter's | The console over BLE: off, the L2CAP channel's PSM, the advertised name. |
| `--le-interval MIN-MAX` | `15-15` | The LE connection interval, in ms, the box asks of a device that connects with another one ([BLE.md](docs/BLE.md#the-connection-interval)). `0` leaves the adapter's alone. |
| `--on-demand`, `--on-demand-window S`, `--on-demand-boot` | off, `600` | Keep the console off the air until the button is held or `btconsole on-demand --now` asks for it, then for `S` seconds. `--on-demand-boot` opens it for that long after the box starts, too. The button doesn't open pairing mode then. Over BLE only, and not with bluetoothd. |
| `--forward-psm PSM`, `--forward-channel N`, `--forward-le-psm PSM` | `0x1001`, `23`, `0xc5` | For [port forwarding](#port-forwarding): the classic L2CAP PSM (Linux clients), the RFCOMM channel (macOS and Windows clients) and the LE PSM (Linux and macOS clients whose console is over LE); `0` turns any of them off. Which device may reach which port is the access list's. |

**Changing them while it runs:** `sudo btconsole reload` (or `systemctl reload btconsole`, or `SIGHUP`) reads the file again and says what changed. New sessions get the new settings; open ones keep theirs. `--adapter`, `--storage` and the control socket need a restart, and the answer says so. A line the server doesn't know rejects the whole reload, and nothing changes.

**Asking the running server:** `sudo btconsole status` says which backend it runs on, and lists each connected device with its links and sessions; `sudo btconsole drop NAME` ends a device's sessions and links. These go through the server's control socket, `/run/btconsole/control` (`/var/run/btconsole/control` where there is no `/run`), which only root can use. `--control-group GROUP` lets that group ask for the status, the paired devices and a scan too.

Sessions run the system's usual login: `agetty`, busybox `getty`, or OpenWrt's `login.sh`, which gives a root shell unless `uci set system.@system[0].ttylogin=1`. Any other command can be given after `--`, for example a serial bridge: `btconsole serve --channel 24 -- picocom -b 115200 /dev/ttyUSB0` (not 23: that is `--forward-channel`'s).

### Pairing by button

Physical access to the box then proves you may pair.

1. **Find the button:** `btconsole pairing --list-buttons` lists the input devices and their keys.
2. **Configure it,** in `/etc/btconsole/btconsole.conf`:

   ```
   button /dev/input/by-path/platform-gpio-keys-event:KEY_WPS_BUTTON
   led blue:wps
   ```

   Hold the button 3 s (`hold`); the LED (`ls /sys/class/leds`) blinks while pairing mode is open, which is 2 minutes (`pairing-window`). With `pairing-classic`, the button makes the box discoverable over classic too.
3. **Load it:** `sudo btconsole reload`.

**Check which button it is.** The server takes the button for itself, so nothing else acts on it, but many boards also have a reset button that Linux never sees and that resets the board at once. On the Banana Pi BPI-R4 the button labelled WPS is the right one. OpenWrt routers usually report buttons through `/etc/rc.button/` instead: `init/openwrt/btconsole.button` handles that.

### Who has access

```
$ sudo btconsole devices
 #  name                 address            console  trusted  connected
 1  workstation          AA:BB:CC:00:00:01  yes      no       no
 2  Laptop               AA:BB:CC:00:00:02  yes      yes      yes
```

- **`btconsole devices remove 1`:** that device no longer gets a console, until it pairs again.
- **`btconsole devices untrust 2`:** takes away "trusted", which btconsole doesn't need (see [Security](#security)).
- **Which device may log in as whom:** the [access list](#access-list).

## Security

Compare it with a serial console: a serial port gives a login prompt to anyone who can plug into it. btconsole gives one only to devices you've paired, over an encrypted link.

- **Closed by default:** outside pairing mode the box doesn't show up in scans and accepts no new pairings. A device needs a bond made while pairing mode was open, which takes an administrator or someone pressing the box's button.
- **Encrypted:** the keys come from the pairing. With Secure Connections, recording the pairing or the session gives a listener nothing; see [Encryption](#encryption) for when that isn't so, and how you can tell.
- **Then a key or the password:** every session logs in, with an ssh [key](#keys) from the user's `authorized_keys` or at the system's own `login:`. That is ssh's keys, not ssh: the session's protection is the Bluetooth link's encryption, and nothing on top ([SECURITY.md](docs/SECURITY.md#key-logins-ssh-keys-not-ssh)). An optional [enrolment passkey](#enrolment-passkey) adds a gate before it, and an optional [access list](#access-list) says which device may log in as whom, and who must use a key.
- **The weak moment is pairing:** the box has no screen to confirm a code on, so the pairing itself isn't authenticated. An attacker in radio range who actively interferes during the 2 minutes you open could get in the middle. Open pairing mode when you mean to pair, and check `btconsole devices` afterwards.
- **A forgotten session stays logged in** until the link drops. Set `--idle-timeout` to log it out after a while without input.
- **`--kmsg` shows the kernel log before login.** With it on, every paired (and, with a passkey, enrolled) device sees the kernel log without a password, as anyone at a serial console with `console=ttyS0` does. The log can name devices, addresses, users of failed logins and processes. Off by default; turn it on for a box whose kernel log you would show anyone who can pair.
- **Bluetooth is code that radio can reach:** keep the kernel and the controller's firmware current.

### Encryption

Bluetooth comes in two kinds, and a box usually speaks both:

- **Classic** (BR/EDR): RFCOMM. Every laptop has it; phones don't let apps use it.
- **Low Energy** (BLE): the L2CAP channel and the GATT service. Phones and BLE serial adapters only speak this.

Each pairs and encrypts in its own way, and how strong the result is depends on how the two devices paired:

| Pairing | Classic | Low Energy | What a listener can do |
|---|---|---|---|
| **Secure Connections** (P-256) | Bluetooth 4.1+ on both sides; AES-CCM | Bluetooth 4.2+ on both sides; AES-CCM | Nothing, even if they recorded the pairing. |
| **Legacy** | P-192 Secure Simple Pairing, E0 encryption | LE legacy pairing | Classic: E0 is weak. LE: someone who recorded the pairing can work out the key and **decrypt everything**, later too. |
| **None** | `--insecure` | a BLE serial adapter that doesn't pair | Read it all, passwords included. |

Two more things matter:
- **Key size:** 16 bytes is normal. A shorter key can be forced on a link by someone in range (the KNOB attack) and broken.
- **Just Works:** the box has no screen to confirm a code on, so its pairing is never authenticated. That protects against listeners, but not against an attacker who interferes actively *while you pair* (see above). Pairing mode keeps that window short.

**Classic needs an adapter that can do it, on both sides.** Many adapters have Secure Connections over Low Energy only, USB dongles among them. A classic link with such an adapter is encrypted with E0, also when the devices paired with Secure Connections over Low Energy. The report then says that the link has only E0, and pairing again doesn't help: use Low Energy (`--no-rfcomm`).

btconsole and bluetoothd turn Secure Connections on. A device that paired the legacy way stays that way until it pairs again: remove it on both sides (`btconsole devices remove NAME`, and "Forget" on the other device), open pairing mode and pair once more.

**The client tells you.** The server knows how each device paired, from the keys it stored, and which cipher a classic link got, from its adapter. It reports that at the start of each session and in `ping`. The client adds what it can see itself. With `-v`, a good link gets one line:

```
[btconsole] link encrypted: Secure Connections, 16-byte key, Just Works pairing
```

A link that isn't encrypted, or only weakly, gets a warning in red that is hard to miss, before the login prompt, `-v` or not:

```
!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
!!  WARNING: THIS CONNECTION IS ONLY WEAKLY ENCRYPTED                       !!
!!                                                                          !!
!!  The devices paired with LE legacy pairing: anyone who recorded that     !!
!!  pairing over the air can decrypt this connection, passwords included.   !!
!!  Remove the pairing on both sides and pair again; it takes Secure        !!
!!  Connections on both.                                                    !!
!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!
```

What each client can check for itself:
- **Linux:** whether the link is encrypted, and over LE the key size, from the kernel.
- **macOS:** over classic, whether the link is encrypted; over BLE, nothing (CoreBluetooth doesn't say).
- **Windows:** nothing.

So where the far end doesn't report it, a BLE serial adapter for instance, the Mac and Windows clients warn that the connection **may not be encrypted**, and Linux says what the kernel sees. Assume a serial adapter isn't encrypted unless you paired with it.

The report is an escape sequence before the login prompt, which terminals ignore. For a client that isn't a terminal, `--no-winsize` turns it off along with the size question.

### Enrolment passkey

Pairing mode lets in whoever pairs while it's open. An enrolment passkey closes that gap: a newly paired device gets no `login:` prompt until it has entered the passkey once, on its first connection. After that it's enrolled and goes straight to login.

```
$ sudo btconsole passkey set       # asks twice; offers to enrol the devices already paired
$ sudo btconsole passkey status
$ sudo btconsole passkey clear     # turn it off again
```

A new device's first connection then looks like this:

```
This device isn't enrolled on this console yet.
btconsole passkey: ****************
Enrolled.

nanopi login:
```

- **Wrong passkeys are slow:** 3 tries per connection, 3 s apart, and each attempt is logged.
- **Only a hash is stored:** SHA-512-crypt in `/etc/btconsole/passkey`. The enrolled devices are in `/var/lib/btconsole/enrolled`.
- **Enrol a device without the passkey:** `btconsole devices enrol NAME`. `btconsole devices remove` drops an enrolment along with the pairing.
- **What it's for:** a stranger who pairs during the window. A stranger can keep reconnecting and guessing, so use a passphrase rather than a short code. (An attacker who got into the middle of the pairing itself already has the link, passkey or not.)

### Access list

Without one, every paired device gets the same `login:` prompt. The access list, `/etc/btconsole/access`, decides per device: which users it may log in as, whether it must have paired with Secure Connections, or that it gets a command instead of a login. A device's address is a sound thing to go by here: without the key from its pairing, no one else can use it.

```
$ sudo btconsole devices allow "Kim's MacBook" --users kim,ops    # only these; root isn't one
$ sudo btconsole devices allow 11:22:33:44:55:66 --users remco --sc  # remco, no name prompt; Secure Connections only
$ sudo btconsole devices allow my-phone --users remco --nopasswd --sc  # remco, no password either
$ sudo btconsole devices allow laptop --users remco --key --sc   # remco, with a key and never a password
$ sudo btconsole devices allow laptop --users ops                # and ops on the same device, with a password
$ sudo btconsole devices allow laptop --users backup --noconsole --forward 22/tcp  # forwards only
$ sudo btconsole devices allow lab-tablet --command "/usr/bin/picocom -b 115200 /dev/ttyUSB0"
$ sudo btconsole devices deny old-laptop
$ sudo btconsole devices allow "*" --users "*,!root"   # every other device: anyone but root
$ btconsole devices                                    # the access column shows each device's line
```

It's a plain file. A device may have several lines, one per set of users. The first line that matches the device, by its address or `*`, says which lines count: the device's own, or the `*` lines (so put the `*` lines last). Among those, the first line that allows the user is that user's line:

```
# device            users        options
AB:CD:EF:01:23:45   kim,ops
11:22:33:44:55:66   remco        key sc forward=22/tcp
11:22:33:44:55:66   ops          sc
22:33:44:55:66:77   *            command=/usr/bin/picocom -b 115200 /dev/ttyUSB0
33:44:55:66:77:88   backup       noconsole forward=22/tcp,51820/udp
*                   *,!root
```

- **users:**
  - `*`: anyone, with the system's usual login, as without the list;
  - names: btconsole asks the user name and the password itself, and starts `login` for a user who is logged in (`login` would ask for another name after a wrong password). A name that isn't allowed is asked a password too and gets `Login incorrect`, as a wrong password does; the log says which it was. The password is the account's own, checked against the system's password file: an account that logs in only through a PAM module (a directory service) uses a key here;
  - one name: that user, with no name prompt;
  - `*,!root`: anyone but those;
  - `-`: nothing for this device, wherever its line stands: beside other lines for it, or after a `*` line. (For the device `*` it is a line like any other: the first `*` line that allows a user does.)
- **device:** an address, `@NAME` for every device that has the [given key](#keys-without-pairing) `NAME`, or `*`.
- **options:**
  - `sc`: only over a link with Secure Connections: paired that way, and over Classic also encrypted with AES-CCM rather than E0. A classic link that was already up when btconsole started is refused until it has reconnected, because the adapter says only once which cipher a link has;
  - `mitm`: only over a link whose pairing was authenticated (a passkey or a comparison, not Just Works). Both count for the users of their own line, also where the device has other lines and the name is typed at the prompt;
  - `given`: only over a link with a [given key](#keys-without-pairing), not one that comes from a pairing;
  - `key`: these users log in with a [key](#keys) only, never a password, on the console and for forwarding. Not with `*` or `nopasswd`;
  - `nopasswd`: no password: the device is logged in as its one user straight away (`login -f`, as a getty's autologin). Only with a single user name. The device is then the only key, so keep it to devices you'd trust with that account unlocked, and consider `sc` with it;
  - `noconsole`: no console for these users, only their forwards;
  - `forward=22/tcp,51820/udp`: the ports on the box's localhost these users may reach with `btconsole -L` once logged in ([Port forwarding](#port-forwarding)); `sc` and `mitm` apply to them too. Without it, none;
  - `command=`: this device's sessions run that command instead, the rest of the line, split at spaces. Its users field is `*`: the command decides who gets in. It goes last.
- **No file:** every paired device gets in.
- **A file, but no line for the device** (and no `*` line): refused. Pairing mode on its own then gives a new device nothing; an administrator has to allow it.
- **A line that doesn't parse, or a file that can't be read:** everyone is refused, and the log says which line, until it's fixed. A typo mustn't let anyone in.
- **Changes count from the next connection;** nothing needs restarting. `btconsole devices remove` takes a device's line out with its pairing; `btconsole devices unlist` takes out only the line.
- **The same list** counts on every transport: RFCOMM, the L2CAP channel and the BLE service.
- **Forwards are only what `forward=` gives:** no file, no line for the device, or a line without it means none.
- **Before 0.7, `forward=` went with the device,** on a line such as `33:44:55:66:77:88  -  forward=22/tcp`. Forwarding logs in now, so such a line gives nothing; make it `33:44:55:66:77:88  kim  noconsole forward=22/tcp`, for the user who forwards. `btconsole devices` and the box's log point out the old form.
- **User names need a login.** Lines with names need sessions that run the system's login (no command after `--` on `btconsole serve`), and `login` installed; otherwise the device is refused, and the log says why. On OpenWrt that means busybox's `login`, not the root shell `login.sh` gives.
- **Order of the gates:** the access list first, then the [enrolment passkey](#enrolment-passkey), then the key or the password.

[docs/SECURITY.md](docs/SECURITY.md) covers the details: known Bluetooth attacks, range, and what "trusted" means.

## Without BlueZ

On a box that is only a console, BlueZ's `bluetoothd` and the D-Bus it needs are most of the Bluetooth stack's size. `btconsole serve` doesn't need them: where nothing owns `org.bluez` on the system bus (no bluetoothd, or no D-Bus at all), it uses the adapter through the kernel, together with any other program that follows the same rules. That is its **share backend**, built on [btshare](https://github.com/remcovanmook/btshare); `btconsole status` says which backend runs.

- **Pairing:** the kernel pairs, while pairing mode is open. New keys are kept in `/var/lib/btshare`, in bluetoothd's format; the keys in `/var/lib/bluetooth` are still used.
- **SDP and GATT:** the console's Serial Port record and its GATT service are served together with those of other programs on the adapter.
- **Only its own pairings count.** Another program on the adapter can pair a device too. The console lets in only the devices that its own pairing mode let in.
- **The same commands:** `btconsole pairing`, `btconsole devices` and the passkey work on every backend.

It uses one adapter: `hci0`, unless `adapter` says otherwise. It offers no audio, keyboards or networking: a box that needs those needs bluetoothd. The packages suggest `bluez` but don't depend on it.

**The client on such a box:** `btconsole scan`, and connecting to another box by its name, work without bluetoothd too. The scan goes through the running `btconsole serve`, or straight to the adapter where none runs. Either needs root, because the kernel lets only root scan. To do it as a normal user, name one of your groups as `control-group` in the [settings](#settings) and restart btconsole. To pair such a box with another one, use `sudo btclient -P NAME` ([docs/PAIRING.md](docs/PAIRING.md#linux)).

When bluetoothd starts or stops while btconsole runs, btconsole stops, and the init system starts it again on the other backend. A box that changes over keeps the pairings that were made under bluetoothd. Two things do not carry over:

- A device that was paired without bluetoothd is not known to bluetoothd: pair it again there.
- A Mac that knew the box while bluetoothd ran it has to pair again, as described below.

### Upgrading a box that ran without bluetoothd

Up to version 0.7 a box without bluetoothd ran the own backend. After the upgrade it runs the share backend, and its stored pairings are still there. A Linux client connects as before.

**A Mac has to pair again.** macOS remembers where it found the console's service on the box, and the share backend has it in another place. The Mac then fails over Bluetooth LE with "The handle is invalid", and does not connect over RFCOMM either. The same goes for a Mac that knew the box while bluetoothd ran it. To [start over](docs/PAIRING.md#starting-over):

1. On the box: `sudo btconsole devices remove NAME`.
2. On the Mac: System Settings → Bluetooth → ⓘ → Forget This Device.
3. On the box: `sudo btconsole pairing --now`, and on the Mac: `btconsole NAME`.

### The own backend

The own backend is the daemon's earlier way without bluetoothd: it owns the controller alone, lays out its GATT server as bluetoothd does, and can take over from bluetoothd and back without any re-pairing. It is still in the source, but a normal build and the released binaries leave it out. A box that should stay on it needs a build with `make OWN=1`, and `backend own` in `/etc/btconsole/btconsole.conf`. A build without it refuses `backend own` and says so.

## More

- **[docs/PAIRING.md](docs/PAIRING.md):** pairing so that RFCOMM and LE both work, each platform's quirks, and what to do when a device lost its pairing.
- **[docs/BLE.md](docs/BLE.md):** the console over BLE: the adapters the client knows, the client on each platform, and the server.
- **[docs/FORWARDING.md](docs/FORWARDING.md):** port forwarding, `btconsole -L` and `-R`.
- **[docs/DESIGN.md](docs/DESIGN.md):** how it works, why not BlueZ's `rfcomm`, and the hardware it runs on.
- **The man pages,** in [`man/`](man) and installed with btconsole: `btconsole(1)`, `btconsole-serve(8)`, `btconsole-devices(8)`, `btconsole.conf(5)`, `btconsole-access(5)` and `btconsole-hosts(5)`, every option and every file.
- **[docs/BUILDING.md](docs/BUILDING.md):** building from source, and making a release.

## Licence

GPL-2.0-or-later, like BlueZ, whose `rfcomm.c` and `sdptool.c` the socket and SDP code follow. See [LICENSE](LICENSE).
