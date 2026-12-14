# Recipes for other distributions

The releases' packages (`.deb`, `.rpm`, Alpine's and OpenWrt's) and self-installers cover most systems. These recipes are for the rest, and for building btconsole into firmware. Each builds a release from its two source tarballs, `btconsole-vX.Y.Z-src.tar.gz` and `basu-vX.Y.Z-src.tar.gz` (sd-bus without systemd, linked in), so the build needs no network. basu needs meson, ninja, gperf and python3 to build.

| Directory | For | Tested with 0.7.0 |
|---|---|---|
| `arch/PKGBUILD` | Arch Linux and derivatives; for the AUR | `makepkg` in an Arch container, tests included |
| `void/template` | Void Linux (`xbps-src`), glibc and musl | `xbps-src pkg` in a Void container; the build steps on musl too |
| `gentoo/btconsole-0.7.0.ebuild` | Gentoo, for an overlay | `emerge` in a Gentoo stage3 container, tests included |
| `nix/package.nix` | Nix and NixOS (`callPackage`) | `nix build` against nixos-25.05, tests included |
| `buildroot/` | Buildroot: copy to `package/btconsole/`, and source its `Config.in` from `package/Config.in` | `make btconsole` on Buildroot 2025.02 for aarch64 (Bootlin toolchain) |
| `yocto/btconsole_0.7.0.bb` | Yocto/OpenEmbedded (Styhead 5.1 and later), in a layer of yours | `bitbake -c install btconsole` on Poky walnascar for qemux86-64, sysvinit (packaging not run: pseudo fails on the test host) |

**A new release:** change the version and the two checksums (from the release's `SHA256SUMS`) in each, and rename the Gentoo and Yocto files.

**Static or not:** the release binaries are static, so the console keeps working when the box's userspace is in trouble. The Arch, Void and Gentoo recipes keep that (`-static`). Nix, Buildroot and Yocto link dynamically, as the rest of what they build does; a firmware image is built as a whole anyway.

**What 0.7.0's own build asks for:** its `tools/basu.sh` wants git even though it doesn't use it here, and its Makefile doesn't pass `CC` on to basu's meson; the recipes work around both, and the next release fixes them.
