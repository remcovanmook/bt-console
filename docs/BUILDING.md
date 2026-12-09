# Building bt-console

**You don't need any of this to use bt-console.** The [installer](../README.md#install) puts a prebuilt binary on the box: a static Linux build with everything linked in, which needs no compiler, headers or `-dev` packages. This page is for changing the code, building for a system the releases don't cover, and making a release.

## What the box needs at runtime

- **Kernel:** `CONFIG_BT`, `CONFIG_BT_BREDR`, `CONFIG_BT_RFCOMM`, and the driver for the controller (`CONFIG_BT_HCIBTUSB` for USB dongles, `CONFIG_BT_HCIUART_*` for on-board UART chips). Classic Bluetooth (BR/EDR) is required; BLE-only controllers can't do RFCOMM. `CONFIG_BT_RFCOMM_TTY` isn't needed.
- **BlueZ, or minigatt:** `bluetoothd`, with the D-Bus system bus, or [minigatt](../README.md#without-bluez-minigatt) in its place (built here, no D-Bus). btconsole uses the kernel's Bluetooth sockets directly, and D-Bus only to talk to `bluetoothd` for pairing mode, `btconsole devices` and names; under minigatt it uses minigatt's control socket and bluetoothd's files instead.
- **For `bleconsole serve`:** `CONFIG_BT_LE`, a controller that does Low Energy, and BlueZ 5.62 or later. It doesn't need Classic Bluetooth.
- **A getty or login** for sessions: the first of `agetty`, OpenWrt's `/usr/libexec/login.sh`, busybox `getty`, `/bin/login`.

## Building on the box

```bash
apt install build-essential pkg-config libsystemd-dev bluez
make
sudo make install
```

**Why `libsystemd-dev`:** pairing mode, `btconsole devices` and connecting by name talk to `bluetoothd` over D-Bus, through sd-bus. The header and library come from libsystemd (`libsystemd-dev`, `systemd-devel`). Without it:
- **`make DBUS=basu`:** uses [basu](https://git.sr.ht/~emersion/basu), sd-bus without systemd, for OpenWrt, Alpine, Void and other systems without systemd.
- **`make DBUS=0`:** builds without D-Bus, for a box that runs minigatt: pairing mode, `devices` and `bleconsole serve` work through minigatt, but not with bluetoothd.

A build like this links `libsystemd.so.0`, so it runs on boxes with the same distribution and architecture. The static builds below run anywhere.

`make` builds `btconsole`, `bleconsole` and `minigatt`. `sh tests/ble.sh` tests bleconsole against a mock of bluetoothd (it needs `dbus-daemon` and python3 with `dbus-next`); `sh tests/minigatt.sh` tests minigatt without a radio.

**`make install`** puts the binaries in `/usr/local/bin` (`/usr/bin` on OpenWrt) and the service files for the init system it finds: systemd, procd (OpenWrt), OpenRC, runit or sysvinit. `make install INIT=runit` picks one. The service files are in `init/`:

| Init system | Installs | Then |
|---|---|---|
| systemd | `btconsole.service`, `btconsole-pairing.service`, `bleconsole.service` | `systemctl enable --now btconsole` |
| OpenWrt (procd) | `/etc/init.d/btconsole`, `/etc/config/btconsole` | `/etc/init.d/btconsole enable && /etc/init.d/btconsole start` |
| OpenRC | `/etc/init.d/btconsole`, `btconsole-pairing`, `/etc/conf.d/btconsole` | `rc-update add btconsole default && rc-service btconsole start` |
| runit | `/etc/sv/btconsole`, `btconsole-pairing` (options in `conf`, logs to syslog) | `ln -s /etc/sv/btconsole /var/service/` |
| sysvinit | `/etc/init.d/btconsole`, `btconsole-pairing` (`start-stop-daemon`, logs to syslog) | `update-rc.d btconsole defaults && service btconsole start` |

Each also gets a `bleconsole` service (on OpenWrt: `option ble '1'` in `/etc/config/btconsole`), which is installed but not enabled.

Each also gets a `minigatt` service, which starts only where there is no `bluetoothd`; enable it on such a box (`make install` says how; on OpenWrt the `btconsole` service starts it itself). The installer and the packages enable it for you.

**`make install-sdp`** (systemd) adds a `bluetooth.service` drop-in that runs `bluetoothd --compat`, so btconsole can publish its Serial Port record, which macOS clients need. It assumes `bluetoothd` is in `/usr/libexec/bluetooth/` (Arch: `/usr/lib/bluetooth/`). Restart `bluetooth` after it.

**Check it:** the log should show `listening on RFCOMM channel 22` and `hci0: connectable`.

## Static builds for every architecture

```bash
pip install ziglang
ZIG="python3 -m ziglang" tools/cross-build.sh            # all of them, or name some: aarch64 mips
```

`tools/cross-build.sh` cross-compiles with zig into `dist/`: static musl binaries of `btconsole`, `bleconsole` and `minigatt` for x86_64, i386, aarch64, armv7, armv6, riscv64, mips, mipsel and ppc64le (`btconsole` and `bleconsole` 330–540 KB each, `minigatt` 120–200 KB; mips is the largest), and the Windows clients for x86_64 and arm64. For each Linux target it builds basu and links it in; that needs meson, ninja and gperf. `DBUS=0` leaves basu out.

## The clients

- **Linux:** the same binaries as the servers: `make`.
- **macOS:** `cd macos && make` (Xcode command line tools) builds `btconsole` and `bleconsole`. `make universal` builds for Apple silicon and Intel.
- **Windows:** `tools/cross-build.sh win-x86_64 win-aarch64`, on any machine with zig.

## Making a release

1. **Tag it:** `git tag -a vX.Y.Z` and push the tag.
2. **On a Mac,** at the tag: `tools/build-macos.sh` makes `dist/btconsole-vX.Y.Z-macos.tar.gz`. Copy it to the build host.
3. **On a Linux build host** (zig, meson, ninja, gperf and [nfpm](https://nfpm.goreleaser.com)), at the tag: `tools/release.sh --macos btconsole-vX.Y.Z-macos.tar.gz` builds everything into `release/vX.Y.Z/`. The header of `tools/release.sh` lists what a release holds.
4. **Upload:** `--draft` also uploads it as a draft GitHub release; gh needs write access to the repository. Otherwise: `gh release create vX.Y.Z --draft --verify-tag --notes-file release/vX.Y.Z.notes release/vX.Y.Z/*`. Check the draft and publish it.

**How the installer works:** `btconsole-install.ps1` is [hexec](https://github.com/remcovanmook/hexec) with its default filled in: a `uname` case that maps each platform to that release's installer and its SHA-256. `.../releases/latest/download/btconsole-install.ps1` always serves the newest release's copy, so that link never changes, while each copy installs only the files it was built with. On Linux and macOS it runs a self-installer (`packaging/install.sh` with the files appended, which needs only a POSIX shell); on Windows, `packaging/windows-install.ps1`.
