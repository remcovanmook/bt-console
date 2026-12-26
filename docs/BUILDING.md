# Building bt-console

**You don't need any of this to use bt-console.** The [installer](../README.md#install) puts a prebuilt binary on the box: a static Linux build with everything linked in, which needs no compiler, headers or `-dev` packages. This page is for changing the code, building for a system the releases don't cover, and making a release.

## What the box needs at runtime

- **Kernel:** `CONFIG_BT` (HCI, the management socket and L2CAP), `CONFIG_BT_LE`, and the driver for the controller (`CONFIG_BT_HCIBTUSB` for USB dongles, `CONFIG_BT_HCIUART_*` for on-board UART chips). The crypto that pairing uses must be there in every case: `CONFIG_CRYPTO_ECDH` (P-256), `CONFIG_CRYPTO_AES` and `CONFIG_CRYPTO_CMAC`; without them the kernel can't do Secure Connections. `CONFIG_BT_RFCOMM` is optional: it carries the console over RFCOMM and forwarding on channel 23. Without it, `btconsole serve` logs that RFCOMM is missing and offers the console over BLE only. `CONFIG_BT_BREDR` is needed for RFCOMM, SDP, classic forwarding, and the classic key a BLE pairing derives. `CONFIG_BT_RFCOMM_TTY`, BNEP and HIDP aren't needed.
- **BlueZ, optionally:** where `bluetoothd` runs, with the D-Bus system bus, btconsole works through it; where it doesn't, it uses the adapter itself through the kernel's management socket ([the share backend](../README.md#without-bluez)). Either way the console's channels are the kernel's Bluetooth sockets.
- **For the console over BLE:** a controller that does Low Energy, and with bluetoothd, BlueZ 5.62 or later.
- **A getty or login** for sessions: the first of `agetty`, OpenWrt's `/usr/libexec/login.sh`, busybox `getty`, `/bin/login`.

## Building on the box

```bash
apt install build-essential git meson ninja-build gperf
make
sudo make install
```

**Why meson, ninja and gperf:** the server's bluetoothd backend, `btconsole devices` and connecting by name talk to `bluetoothd` over D-Bus, through sd-bus. That comes from [basu](https://git.sr.ht/~emersion/basu), systemd's sd-bus on its own: the first `make` fetches it and builds it with meson (`tools/basu.sh`, into `build/native/`), and links it in statically. A box with no bluetoothd or no system bus runs the same binary: it finds that out at startup.

**Static:** `make` links everything statically, so the console keeps working on a box whose shared libraries or `ld.so` are broken, as long as the kernel runs and the filesystem can be read. Users and groups are read from `/etc/passwd` and `/etc/group` directly, not through NSS. With glibc the linker still warns about `getaddrinfo` and `getpwuid_r` in basu: those are on paths btconsole never takes (TCP buses, user names in basu's errors). The release binaries are built against musl, with zig (`tools/cross-build.sh`), which has no NSS at all.

`make` builds `btconsole`, the server and the client in one binary. `make check` runs the unit tests, and checks the man pages in `man/`: that they render without warnings (with `mandoc` or `groff`, where one is installed), and that every long option the binary takes is in them (`tools/check-man.sh`).

`make OWN=1` builds the own backend in as well (`--backend own`: the daemon owns the controller alone, with its own GATT and SDP servers). A normal build leaves it out.

`make fuzz` builds and runs four fuzzers of what reads bytes from the other end (`tests/fuzz.c`): the SDP and ATT servers, the Telnet decoder and the box's side of the forwarding control channel, 200,000 mutated inputs each. They find something only under the sanitizers: `make fuzz CC=gcc LDFLAGS= CFLAGS="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined"`, which is what CI runs.

**`make install`** puts the binaries in `/usr/local/bin` (`/usr/bin` on OpenWrt), `/etc/btconsole/btconsole.conf` if there is none yet, the man pages in `$(PREFIX)/share/man` (`make install-man`; `MANDIR=` puts them elsewhere), and one service, `btconsole serve`, for the init system it finds: systemd, procd (OpenWrt), OpenRC, runit or sysvinit. `make install INIT=runit` picks one. The service files are in `init/`:

| Init system | Installs | Then |
|---|---|---|
| systemd | `btconsole.service` | `systemctl enable --now btconsole` |
| OpenWrt (procd) | `/etc/init.d/btconsole`, `/etc/config/btconsole` | `/etc/init.d/btconsole enable && /etc/init.d/btconsole start` |
| OpenRC | `/etc/init.d/btconsole` | `rc-update add btconsole default && rc-service btconsole start` |
| runit | `/etc/sv/btconsole` (logs to syslog) | `ln -s /etc/sv/btconsole /var/service/` |
| sysvinit | `/etc/init.d/btconsole` (`start-stop-daemon`, logs to syslog) | `update-rc.d btconsole defaults && service btconsole start` |

The options are in `/etc/btconsole/btconsole.conf` on all of them.

**`make install-sdp`** (systemd) adds a `bluetooth.service` drop-in that runs `bluetoothd --compat`, so btconsole can publish its Serial Port record, for RFCOMM apps that look the channel up; btconsole's own clients connect by channel number. It assumes `bluetoothd` is in `/usr/libexec/bluetooth/` (Arch: `/usr/lib/bluetooth/`). Restart `bluetooth` after it.

**Check it:** `sudo btconsole status` names the backend; the log should show `listening on RFCOMM channel 22` and `hci0: connectable`.

## Static builds for every architecture

```bash
pip install ziglang==0.17.1          # the version CI builds with
ZIG="python3 -m ziglang" tools/cross-build.sh            # all of them, or name some: aarch64 mips
```

`tools/cross-build.sh` cross-compiles with zig into `dist/`: static musl binaries of `btconsole` for x86_64, i386 (i686), aarch64, armv7 (VFPv3-D16, no NEON), armv6, armv5 (soft-float), riscv64, mips, mipsel, mips64 and mips64el (MIPS64r2), ppc64le, powerpc (32-bit, soft-float) and loongarch64, each for the baseline of the distributions it is packaged for, and the Windows client for x86_64 and arm64. For each Linux target it builds basu and links it in; that needs meson, ninja and gperf.

## The clients

- **Linux:** the same binary as the server: `make`.
- **macOS:** `cd macos && make` (Xcode command line tools) builds `btconsole`. `make universal` builds for Apple silicon and Intel. The key login's C (`src/clientauth.c`, `sshagent.c`, `sshkey.c` and the vendored crypto) is compiled per architecture with clang and called from Swift through `macos/src/bridge.h`.
- **Windows:** `tools/cross-build.sh win-x86_64 win-aarch64`, on any machine with zig.
- **btclient:** the client without the server, the forwarding and D-Bus, about 110 KB static, for machines too small for `btconsole`, with or without bluetoothd; where there is none it uses [btshare](https://github.com/remcovanmook/btshare), whose sources its build fetches: [btclient/README.md](../btclient/README.md). It has its own releases, tagged `btclient-vX.Y.Z` and built by `btclient/release.sh`; it isn't in btconsole's releases or packages.

## Making a release

1. **Tag it:** `git tag -a vX.Y.Z` and push the tag.
2. **On a Mac,** at the tag: `tools/build-macos.sh` makes `dist/btconsole-vX.Y.Z-macos.tar.gz`. Copy it to the build host.
3. **On a Linux build host** (zig, meson, ninja, gperf, [nfpm](https://nfpm.goreleaser.com), fakeroot, and [apk-tools 3](https://gitlab.alpinelinux.org/alpine/apk-tools) for OpenWrt's packages: `APK=` if it isn't `apk` on the PATH), at the tag: `tools/release.sh --macos btconsole-vX.Y.Z-macos.tar.gz` builds everything into `release/vX.Y.Z/`. The header of `tools/release.sh` lists what a release holds.
4. **Upload:** `--draft` also uploads it as a draft GitHub release; gh needs write access to the repository. Otherwise: `gh release create vX.Y.Z --draft --verify-tag --notes-file release/vX.Y.Z.notes release/vX.Y.Z/*`. Check the draft and publish it.
5. **The recipes and the add-on:** update the version and the two source checksums in `packaging/recipes/` (its README says where), and the version in `packaging/homeassistant/btconsole/config.yaml` (Home Assistant builds the add-on from that release), once the release is out.

**Hardened:** the binaries `tools/cross-build.sh` makes are static position-independent executables, loaded at an address the kernel picks each time, and built with the stack protector (btconsole's own code; basu and the C library are built as zig and meson build them). That is 4 to 10% more bytes. `make` on the box itself builds a plain static binary.

**Pinned:** `tools/release.sh` refuses another zig or nfpm than the versions it names (`ZIG_VERSION`, `NFPM_VERSION`; set one to release with another on purpose), takes hexec at one commit, by its whole hash, and basu at a tag whose commit it checks on every run, with the source unchanged, as it does hexec's (`tools/basu.sh` checks the same for any build from a git checkout of basu).

**Signed:** with `MINISIGN_KEY=FILE` the release gets `SHA256SUMS.minisig`, a [minisign](https://jedisct1.github.io/minisign/) signature over the checksums and so over every file, checked against `packaging/minisign.pub` before the script ends; the release notes then say how to check it. Once, to make the key: `minisign -G -s FILE -p packaging/minisign.pub`, and commit the public key. Without `MINISIGN_KEY` the release is as before, and the script says it isn't signed.

**How the installer works:** `btconsole-install.ps1` is [hexec](https://github.com/remcovanmook/hexec) with its default filled in: a `uname` case that maps each platform to that release's installer and its SHA-256. `.../releases/latest/download/btconsole-install.ps1` always serves the newest release's copy, so that link never changes, while each copy installs only the files it was built with. On Linux and macOS it runs a self-installer (`packaging/install.sh` with the files appended, which needs only a POSIX shell); on Windows, `packaging/windows-install.ps1`.
