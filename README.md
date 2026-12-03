# bt-console

A login console over Bluetooth for small Linux boxes: single-board computers, routers and other headless ARM devices that have Bluetooth but no easy serial console. Pair your laptop once, for example by holding a button on the box; after that you get a `login:` prompt over Bluetooth, even when the network is down.

```
laptop$ btconsole nanopi
[btconsole] connected to AA:BB:CC:DD:EE:FF channel 22; ~. to quit

nanopi login:
```

**What's here:**
- **`btconsole serve`** (Linux, C): the server. It accepts RFCOMM connections from paired devices and runs a getty on a pseudo-terminal for each one.
- **`btconsole pairing`:** pairing mode for headless boxes, opened by holding a button on the box, or from a shell.
- **`btconsole devices`:** who has access to the box, by name; take away trust or access.
- **`btconsole NAME`** (Linux): a client. It finds the box by its paired name or in `~/.btconsole/hosts`.
  With several adapters it connects from the one paired with the box; `btconsole -i hci1 NAME` picks one.
- **`macos/`:** the same client for macOS, in Swift.
- **`windows/`:** the same client for Windows 10 and 11, in C.

**Read [Security](#security) before you use this.** A Bluetooth console is convenient, not strongly protected.

## Why not `rfcomm watch … getty`?

The usual recipe is BlueZ's `rfcomm watch hci0 1 getty rfcomm0 115200`. It has three problems:

1. **It burns a CPU core.** While a session is open, `rfcomm` waits for the getty in a `ppoll()` loop with a 200 ns timeout. On a NanoPi R76S that measured 31 % of a core and about 14,000 context switches a second, for as long as anyone is logged in.
2. **The connection drops as soon as you type a user name.** `login` calls `vhangup()` on its terminal, and on the kernel's RFCOMM tty a hangup closes the Bluetooth link.
3. **Unpaired devices can reach the login prompt.** Nothing checks that the other side is a device you paired. Asking for encryption doesn't help: without a pairing agent, the kernel accepts a "just works" pairing *without bonding* from any device that asks. That gives an encrypted link with a throwaway key.

`btconsole` doesn't use the RFCOMM tty at all. It accepts RFCOMM sockets itself, admits only peers with a stored link key (bonded devices), gives each session its own pty, and relays between the two in a blocking `poll()`. A session waiting at a prompt uses no CPU time and makes no context switches.

It also:
- runs several sessions at once (default 4)
- keeps the adapter connectable, which BlueZ doesn't
- publishes a Serial Port SDP record, which macOS needs
- doesn't need `CONFIG_BT_RFCOMM_TTY`

`rfcomm` is deprecated in BlueZ anyway. [DESIGN.md](DESIGN.md) has the details.

## Requirements

- **Kernel:** `CONFIG_BT`, `CONFIG_BT_BREDR`, `CONFIG_BT_RFCOMM`, and the driver for your controller (`CONFIG_BT_HCIBTUSB` for USB dongles, `CONFIG_BT_HCIUART_*` for on-board UART chips). Classic Bluetooth (BR/EDR) is required; BLE-only controllers can't do RFCOMM.
- **BlueZ** (`bluetoothd`) at runtime. No BlueZ library: btconsole talks to the kernel's Bluetooth sockets directly.
- **To build:**
  - a C compiler, nothing else for the core
  - for `btconsole pairing`: sd-bus, from libsystemd (`libsystemd-dev`, `systemd-devel`) or, on systems without systemd (OpenWrt, Alpine, Void, Gentoo with OpenRC), from [basu](https://git.sr.ht/~emersion/basu) with `make DBUS=basu`. It's also used by `btconsole devices` and for connecting by a paired device's name. `make DBUS=0` builds without it.
- **An init system** to run it: systemd, OpenWrt's procd, OpenRC, runit or sysvinit; `make install` picks the one it finds (or `make install INIT=runit`). `btconsole serve` itself needs none of them.
- **A getty or login** for the default session command, the first one installed of: `agetty` (util-linux; Debian, Ubuntu, Raspberry Pi OS, Armbian, Fedora), OpenWrt's `/usr/libexec/login.sh`, busybox `getty` (Alpine), `/bin/login`. On OpenWrt, login.sh does what the serial console does: a root shell without a password unless `uci set system.@system[0].ttylogin=1` (with a root password set). Any other command can be given after `--`.

## Server setup

### From a release

Each release has static binaries for x86_64, i386, aarch64, armv7, armv6, riscv64, mips, mipsel and ppc64le, in four forms:

- **`btconsole-install.ps1`**: one file for any machine. It's [hexec](https://github.com/remcovanmook/hexec): it picks this machine's installer from the release, checks it against the SHA-256 it carries, and only then runs it. It needs bash, and nothing else: no curl or wget. Check its own SHA-256 against `SHA256SUMS`, then `sudo bash btconsole-install.ps1`. Installer options go after `--`, e.g. `-- --no-start`. The same file installs the [clients](#from-a-release-1) on macOS and Windows.
- **`btconsole-VERSION-linux-ARCH.sh`**: the self-installer itself, a shell script with the files appended. It runs with nothing but busybox, so it's the one for OpenWrt and Alpine: `sha256sum -c SHA256SUMS --ignore-missing`, then `sh btconsole-VERSION-linux-ARCH.sh`. It installs `/usr/local/bin/btconsole` (`/usr` on OpenWrt) and the service files for the init system it finds (systemd, procd, OpenRC, runit or sysvinit), and starts the console. `--help` lists its options: `--no-start`, `--sdp`, `--prefix`, `--init`, `--uninstall`, `--extract DIR`. On an upgrade it doesn't restart a running console, as that would end open sessions.
- **Packages:** `apt install ./btconsole_VERSION_ARCH.deb` (Debian, Ubuntu, Raspberry Pi OS, Armbian, Devuan), `dnf install ./btconsole-VERSION.ARCH.rpm`, `apk add --allow-untrusted ./btconsole_VERSION_ARCH.apk` (Alpine). They install to `/usr/bin` and start the console; settings in `/etc/default/btconsole` (`/etc/conf.d/btconsole` on Alpine).
- **`btconsole-VERSION-linux-ARCH.tar.gz`**: the same files, to place yourself.

The binaries include basu (LGPL-2.1) and musl (MIT); the release carries their source along with btconsole's.

**Making a release:**
1. **On a Mac** (Xcode command line tools), at the commit to release: `tools/build-macos.sh` builds the universal macOS client into `dist/btconsole-VERSION-macos.tar.gz`. Copy that file to the build host.
2. **On a Linux build host** (zig, meson, ninja, gperf and [nfpm](https://nfpm.goreleaser.com)), at the same commit: `tools/release.sh --macos btconsole-VERSION-macos.tar.gz` builds the rest, the Windows client included, into `release/VERSION/`. Without `--macos` the release has no macOS client.
3. **Upload:** with `--draft` and a `vX.Y.Z` tag on HEAD, it uploads them as a draft GitHub release, to check and publish by hand.

### From source

On the box that should get a console, as root:

```bash
apt install build-essential pkg-config libsystemd-dev bluez
make
make install install-sdp
systemctl daemon-reload
systemctl restart bluetooth
systemctl enable --now btconsole
```

**What gets installed:**
- **`/usr/local/bin/btconsole`**
- **`btconsole.service`:** the console, started with `bluetooth.target`.
- **`btconsole-pairing.service`:** pairing mode on a button press; see below.
- **A `bluetooth.service` drop-in** that runs `bluetoothd --compat`, so `btconsole` can publish its SDP record. Skip `install-sdp` if you only use Linux clients. The drop-in assumes `bluetoothd` is in `/usr/libexec/bluetooth/`; on Arch it's `/usr/lib/bluetooth/`.

**Options** go in `/etc/default/btconsole`:
- `BTCONSOLE_OPTS` for the server, e.g. `"--channel 3 --adapter hci1"`
- `BTCONSOLE_PAIRING_OPTS` for pairing mode

See `btconsole --help` and `btconsole pairing --help`.

**Building elsewhere:** the binary links only libc and `libsystemd.so.0` (only libc with `DBUS=0`), so a build from one board runs on another with the same distribution and architecture.

**Static binaries:** `tools/cross-build.sh` builds static musl binaries with every feature for x86_64, i386, aarch64, armv7, armv6 (Raspberry Pi 1/Zero), riscv64, mips, mipsel and ppc64le, 290–440 KB each. They need nothing at runtime but the kernel's Bluetooth support and bluetoothd (with its D-Bus system bus), so one binary per architecture runs on Debian, Ubuntu, Raspberry Pi OS, Armbian, Alpine and OpenWrt alike, whatever their libc or init. It cross-compiles with zig (`pip install ziglang`, then `ZIG="python3 -m ziglang" tools/cross-build.sh`) and builds [basu](https://git.sr.ht/~emersion/basu) (sd-bus without systemd, LGPL-2.1, fetched at v0.2.1; needs meson, ninja and gperf) for each target to link in; `DBUS=0` leaves it out (no pairing mode, `devices` or name lookup, about 90–140 KB). The binaries land in `dist/`.

**OpenWrt** (procd), with a static binary from `dist/` copied to `/usr/bin/btconsole`, or `make install` (it installs to `/usr/bin` there):

```bash
opkg update && opkg install kmod-bluetooth bluez-daemon dbus
cp openwrt/btconsole.init /etc/init.d/btconsole
cp openwrt/btconsole.config /etc/config/btconsole    # options: uci set btconsole.main.opts='--adapter hci0'
/etc/init.d/btconsole enable && /etc/init.d/btconsole start
```

Sessions run OpenWrt's `/usr/libexec/login.sh`, as the serial console does: a root shell, unless `uci set system.@system[0].ttylogin=1` (with a root password set). Router buttons are usually handled by `gpio-button-hotplug` rather than being input devices: `openwrt/btconsole.button` opens pairing mode from `/etc/rc.button/` on a 3–10 s hold.

**Alpine and other OpenRC systems:** `make install` (or `make install-openrc`) installs `/etc/init.d/btconsole`, `btconsole-pairing` and `/etc/conf.d/btconsole`; then `rc-update add btconsole default && rc-service btconsole start`. Needs the `bluez` package (its `bluetooth` service) and `dbus`. Sessions run busybox `getty`.

**runit** (Void, Artix): `make install` (or `make install-runit`) installs `/etc/sv/btconsole` and `/etc/sv/btconsole-pairing`, each with its options in `conf` and a `log` service to syslog. Enable with `ln -s /etc/sv/btconsole /var/service/` (Artix: `/run/runit/service/`). The service waits for `bluetoothd`'s.

**sysvinit** (Devuan, Debian without systemd): `make install` (or `make install-sysvinit`) installs `/etc/init.d/btconsole` and `btconsole-pairing`, with the options in `/etc/default/btconsole` as for systemd; then `update-rc.d btconsole defaults && service btconsole start`. It uses `start-stop-daemon` and sends the output to syslog; unlike the others, nothing restarts it if it dies.

**Check it:** `journalctl -u btconsole` should show:

```
SDP: Serial Port record published for channel 22
btconsole: listening on RFCOMM channel 22
hci0: connectable
```

## Pairing

Only paired devices get a console. **Pairing mode** is when the box is discoverable and pairable, and accepts the first device that pairs. A box without a screen or keyboard can't show or confirm a passkey, so it accepts "just works" pairing; see [Security](#security) for what that means. Pairing mode closes again after that device, or after 2 minutes.

### By button

Physical access to the box is the proof that you may pair with it.

1. **Find a button** with `btconsole pairing --list-buttons`. It lists each input device and the keys it reports. A small board typically has a `gpio-keys` device for its buttons.

   Input devices that arrive over Bluetooth, such as remotes and keyboards, are refused as triggers.
2. **Configure it** in `/etc/default/btconsole`:

   ```
   BTCONSOLE_PAIRING_OPTS="--button /dev/input/by-path/platform-gpio-keys-event:KEY_WPS_BUTTON --led blue:wps"
   ```

   **Options:**
   - **`--hold`:** how long the button must be held, default 3 s, so a brush against it does nothing.
   - **`--led NAME`:** blinks `/sys/class/leds/NAME` while pairing mode is open; `ls /sys/class/leds` lists them.
   - **`--window`:** how long pairing mode stays open, default 120 s.
3. **Start it:** `systemctl enable --now btconsole-pairing`.

**`btconsole pairing` takes exclusive use of the button** (`EVIOCGRAB`), so nothing else sees it. This matters because systemd-logind acts on some keys: by default `KEY_POWER` powers the box off and `KEY_RESTART` reboots it. While `btconsole-pairing` runs, logind no longer sees that button. If you stop the service, the button gets its old meaning back. `--no-grab` shares the button instead; only use it for a key nothing else acts on.

**Make sure you have the right button.** Many boards also have a hardware reset button that Linux never sees. Pressing it resets the board at once. On the Banana Pi BPI-R4, frank-w's device tree maps the button labelled **WPS** to `KEY_RESTART`; the one labelled RESET is a hardware reset.

### From a shell

On the box, over ssh or a serial console:

```bash
btconsole pairing --now
```

This opens pairing mode once and exits when a device has paired or the window has closed.

### On the laptop

While pairing mode is open:
- **macOS:** System Settings → Bluetooth → the box's name under Nearby Devices → Connect.
- **Windows:** Settings → Bluetooth & devices → Add device → Bluetooth → the box's name.
- **Linux:** run `bluetoothctl`, then `scan on`, and `pair` with the address `scan` shows next to the box's name. That's the only time you need the address.

The box's log names every device that pairs: `journalctl -u btconsole-pairing`, or the output of `--now`.

### Who has access

On the box:

```
# btconsole devices
 #  name                 address            console  trusted  connected
 1  workstation          AA:BB:CC:00:00:01  yes      no       no
 2  Laptop               AA:BB:CC:00:00:02  yes      yes      yes
```

**The columns:**
- **console:** the device has a stored key, so `btconsole serve` lets it in. It shows `passkey` when an enrolment passkey is set and the device hasn't entered it yet.
- **trusted:** the device may use the box's other Bluetooth profiles without asking (see [Security](#security)). `btconsole` doesn't need trust.

**Commands:**
- **`btconsole devices untrust 2`:** takes trust away. `untrust --all` does it for every device.
- **`btconsole devices remove work`:** deletes the bond, so that device no longer gets a console until it pairs again. It asks first; `--yes` skips the question.

- **`btconsole devices enrol 2`:** enrols a device without it entering the passkey.

**Choosing a device:** use a number from the list, the name, a unique part of the name (at least 3 characters), or the address.

### Enrolment passkey

Pairing mode accepts anyone who pairs while it's open. An **enrolment passkey** adds a second gate: a newly paired device gets no `login:` prompt until it has entered the passkey once, on its first connection. After that it's enrolled and goes straight to login.

```
# btconsole passkey set           # asks twice; offers to enrol the devices already paired
# btconsole passkey status
# btconsole passkey clear         # turn it off: every paired device gets in again
```

The first connection of a newly paired device then looks like this:

```
This device isn't enrolled on this console yet.
btconsole passkey: ****************
Enrolled.

nanopi login:
```

**The prompt:** 3 tries per connection, with a 3 s delay after each wrong one. Each attempt is logged.

**Files:**
- **The passkey:** only a hash is stored, in `/etc/btconsole/passkey` (mode 0600): SHA-512-crypt (`$6$`, as in `/etc/shadow`) with 200,000 rounds. btconsole has its own implementation, so it needs no libcrypt.
- **Enrolled devices:** listed in `/var/lib/btconsole/enrolled`. `btconsole devices remove` drops a device's enrolment along with its bond.

**Why not a Bluetooth PIN?** Modern pairing (Secure Simple Pairing) generates the passkey randomly on the side that displays it, so a box can't have a fixed one. A fixed PIN needs legacy pairing, which means turning Secure Simple Pairing off: weaker crypto, a PIN that can be cracked offline from a recorded pairing, and existing bonds at risk.

## Clients

Connect by name; you shouldn't have to type an address:

```bash
btconsole nanopi           # "~." at the start of a line quits
btconsole --list           # known names: ~/.btconsole/hosts, and the devices paired with this machine
```

**How a name is found:**
1. **The hosts file:** `~/.btconsole/hosts`, with lines of `name address [channel]`. The default channel is 22.
2. **The paired devices:** otherwise, among this machine's paired Bluetooth devices, by name or a unique part of it (3 characters or more). A match is saved to the hosts file under the name you typed, so `btconsole nanopi` keeps working even if the box is renamed.

An address works too: `btconsole AA:BB:CC:DD:EE:FF`. A channel after the name overrides the hosts file's.

### From a release

`btconsole-install.ps1` from a release installs the client on macOS and Windows as well. It checks the SHA-256 of what it fetches, as on Linux:
- **macOS** (12 or later, Apple silicon or Intel): `bash btconsole-install.ps1`. It installs `/usr/local/bin/btconsole` and asks for your password only if that directory isn't writable; `-- --prefix ~/.local` avoids that. `-- --uninstall` removes it.
- **Windows** (10 or 11, x64 or arm64): `pwsh btconsole-install.ps1` in PowerShell 7. It installs `btconsole.exe` for your user only, into `%LOCALAPPDATA%\Programs\btconsole`, and adds that folder to your PATH. No administrator rights are needed. Without PowerShell 7, run the installer it fetches directly: `powershell -ExecutionPolicy Bypass -File btconsole-VERSION-windows-install.ps1`, which also takes `-Uninstall`.

The macOS and Windows binaries are also attached to the release as they are: `btconsole-VERSION-macos.tar.gz`, `btconsole-VERSION-windows-x64.exe` and `btconsole-VERSION-windows-arm64.exe`.

### Building and using each client

**Linux:** build it with `make`, or `make DBUS=0` for a client without the paired-device lookup. It runs as a normal user.
- **No output before the connection closes:** the server refused you, usually because this device isn't paired with it. The server's log says why.
- **Alternative:** `rfcomm connect hci0 <address> 22` with `screen /dev/rfcomm0` works too.

**macOS:** `/dev/cu.<name>` doesn't work on macOS 26: the port opens but no channel is ever set up. Use the native client:

```bash
cd macos && make
./btconsole nanopi            # the same names and ~/.btconsole/hosts as on Linux
./btconsole --probe nanopi    # print the prompt and exit
./btconsole --list
```

macOS asks once per terminal app for Bluetooth access. `BTCONSOLE_DEBUG=1` traces the SDP query and channel open.
- **First attempt times out** ("no RFCOMM connection within 30 s"): seen on the first connection after the box rebooted or restarted `bluetoothd`. The next attempt worked each time.

The header of [`macos/btconsole.swift`](macos/btconsole.swift) lists what macOS 26 needs for an RFCOMM open to work.

**Windows:** `btconsole.exe` uses Winsock's Bluetooth sockets, so it needs no COM port. It runs in Windows Terminal or the console window, both of which handle the escape sequences a Linux console sends (Windows 10 1809 or later).

```powershell
btconsole nanopi       # the same names as elsewhere; the hosts file is %USERPROFILE%\.btconsole\hosts
btconsole --list
```

To build it on any machine with zig: `tools/cross-build.sh win-x86_64 win-aarch64` writes `dist/btconsole-windows-*.exe`.

**Others:** anything that speaks the Serial Port Profile should work, such as Android serial-terminal apps. These are untested.

**Window size:** the server asks the client's terminal for its size when a session starts, and for resize reports after that, with escape sequences terminals already know (see [DESIGN.md](DESIGN.md#window-size)).
- **The btconsole clients** (Linux, macOS and Windows) answer for the terminal, so the size is right from the login prompt and follows the window live, in any terminal app.
- **Other clients** (`screen /dev/rfcomm0`, a serial app): most terminals still report their size at the start, and kitty, foot, ghostty and other terminals with "mode 2048" follow resizes too. Otherwise the session stays at 80×24: run `stty rows N cols M`, or `resize` from xterm.
- **A client that isn't a terminal** (a script reading the console) sees the queries as escape codes in its input. `btconsole serve --no-winsize` turns them off.

## Security

A Bluetooth console is a convenience for getting at a box when its network is down. **Don't rely on it as your only safeguard, and don't use it where you wouldn't put a login prompt on a serial port someone else could plug into.** What protects it:

1. **Bonding:** only devices with a stored link key get a session. `btconsole devices` lists them; `btconsole devices remove` revokes one.
2. **The enrolment passkey,** if you set one: a newly paired device must know it before it gets a login prompt.
3. **Link encryption,** with keys from that pairing.
4. **The login password.**

Here is what that does and doesn't protect against.

- **Pairing is unauthenticated ("just works").** The box can't show or confirm a passkey, so the pairing has no protection against an attacker in the middle.
  - **During pairing mode, anyone in range can pair:** first come, first served.
  - **An attacker present during the pairing** can intercept it and learn the link key. With the key, they can impersonate your laptop or decrypt the session later.
  - **So:** pair in a quiet place, keep the window short, and check the log or `btconsole devices` afterwards for who actually paired.
  - **Set an enrolment passkey:** a stranger who pairs during the window then gets a passkey prompt, not a login prompt. It doesn't help against someone who intercepted the pairing itself: they can read the passkey as you send it. Use a passphrase rather than a short code. Attempts are slow, but nothing stops an attacker from reconnecting and trying again.
- **Encryption strength depends on both controllers.** If both support Secure Connections (Bluetooth 4.1+ and enabled on both sides), the link uses P-256 and AES-CCM. Otherwise it falls back to P-192 and E0, which is weaker.
- **Known BR/EDR attacks:** KNOB (CVE-2019-9506, encryption key size forced down), BIAS (CVE-2020-10135, impersonating a paired device), BLURtooth (CVE-2020-15802) and BLUFFS (CVE-2023-24023, session-key reuse up to Bluetooth 5.4). Firmware fixes exist for some of them but not all; cheap USB dongles often never get firmware updates. **Keep the kernel and the controller firmware current.**
- **Range is further than you think.** A class 2 radio reaches about 10 m to a phone, but an attacker with a directional antenna can be much further away.
- **The password is the last line of defence.** A paired device, legitimate or not, gets a `login:` prompt. Login attempts are slow: PAM's default delay is about 3 s after a failure, across up to `--max-sessions` sessions. They aren't rate-limited beyond that.
  - **Use strong passwords.**
  - **Consider keeping `root` out:** for example `pam_access` in `/etc/pam.d/login`. That also covers a real serial console; ssh uses its own PAM service.
- **Don't mark devices trusted.** `btconsole` doesn't need it, and `btconsole pairing` doesn't do it. A trusted device may use the box's other Bluetooth profiles without asking: audio, or input devices that act as a keyboard on the box. `btconsole devices` shows which devices are trusted; `btconsole devices untrust` takes trust away. Turn off what you don't use with `bluetoothd --noplugin=input,hog,a2dp,avrcp,network` in the `bluetooth.service` drop-in.
- **`--insecure` admits any device, paired or not, and doesn't require encryption.** Don't use it outside a lab.
- **Sessions are visible in the journal** with the peer's address: `journalctl -u btconsole`. Consider stopping the service when you don't need it.

## Beyond a getty

`btconsole serve -- <command>` runs any command per session, with the pty as its terminal; `{pty}` becomes the pty's name. For example:

```bash
# a Bluetooth-to-UART bridge for another device's serial console
btconsole serve --channel 23 --no-sdp -- /usr/bin/picocom -b 115200 /dev/ttyUSB0
```

## Tested

**Servers:**

| Board | Bluetooth | OS / kernel | Pairing button |
|---|---|---|---|
| FriendlyELEC NanoPi R76S (RK3576) | on-board Realtek, UART (`hci_uart_h5`) | Debian 13, vendor 6.1 | `gpio-keys` `BTN_1` (not tested yet) |
| Banana Pi BPI-R4 (MT7988A) | RTL8851BU USB stick (`btusb`; needs `usb-modeswitch` to leave its "driver CD" mode) | Debian 13, 6.18 | WPS button (`gpio-keys` `KEY_RESTART`), LED `blue:wps` |

**Clients:**
- Ubuntu 24.04 (BlueZ 5.72, Intel controller)
- macOS 26.6
- Windows 11, in Windows Terminal: login, `~.` (against the BPI-R4). Smart App Control blocks the unsigned .exe; the releases aren't code-signed yet.

**Checks** on both servers, from both clients:
- the login prompt
- user name → `Password:` → `Login incorrect` → `login:`, with the link up throughout
- several sessions at once
- cleanup after a disconnect

**Pairing mode** (BPI-R4):
- **Pairing works:** opened by the button and by `--now`; the first device to pair is accepted and pairing mode closes.
- **Refusals:** an unpaired device that connects directly is refused, and logind no longer reboots on the grabbed button.
- **Connectable kept on:** when pairing mode's discoverable timeout ends, `bluetoothd` also turns connectable off. `btconsole serve` turns it back on.

## Licence

GPL-2.0-or-later, like BlueZ, whose `rfcomm.c` and `sdptool.c` the socket and SDP code follow. See [LICENSE](LICENSE).
