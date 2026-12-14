# btconsole for Nix, from the release's source tarballs (packaging/recipes/README.md):
#   nix-build -E 'with import <nixpkgs> {}; callPackage ./package.nix {}'
# Linked dynamically, as Nix packages are; the release binaries are static.
{
  lib,
  stdenv,
  fetchurl,
  meson,
  ninja,
  gperf,
  git,
  getent,
  python3,
}:

let
  basuVersion = "v0.2.1";
in
stdenv.mkDerivation (finalAttrs: {
  pname = "btconsole";
  version = "0.7.0";

  srcs = [
    (fetchurl {
      url = "https://github.com/remcovanmook/bt-console/releases/download/v${finalAttrs.version}/btconsole-v${finalAttrs.version}-src.tar.gz";
      hash = "sha256-vtygjLPzhdOlN/hKcEBA2fZJ6/OzKPfOkj3qZt/kE5g=";
    })
    (fetchurl {
      url = "https://github.com/remcovanmook/bt-console/releases/download/v${finalAttrs.version}/basu-${basuVersion}-src.tar.gz";
      hash = "sha256-uKooSdRiKsqsgStbZ7j8J/tw1XQC1JXLhhoXEnR1xKQ=";
    })
  ];
  sourceRoot = "btconsole-v${finalAttrs.version}";

  # meson and ninja build basu (sd-bus without systemd) through the Makefile, which links it in;
  # git: 0.7.0's tools/basu.sh asks for it; getent and python3: basu's build runs them
  nativeBuildInputs = [
    meson
    ninja
    gperf
    git
    getent
    python3
  ];
  dontUseMesonConfigure = true;
  dontUseNinjaBuild = true;
  dontUseNinjaInstall = true;
  dontUseNinjaCheck = true;

  makeFlags = [
    "VERSION=v${finalAttrs.version}"
    "BASU_SRC=../basu-${basuVersion}"
    "LDFLAGS="
    "PREFIX=${placeholder "out"}"
    "UNITDIR=${placeholder "out"}/lib/systemd/system"
  ];
  buildFlags = [ "btconsole" ];
  doCheck = true;
  checkTarget = "check";
  installTargets = [
    "install-systemd"
    "install-man"
  ];
  postInstall = ''
    install -Dm644 init/conf/btconsole.conf $out/share/btconsole/btconsole.conf
    install -Dm644 -t $out/share/doc/btconsole README.md docs/*.md
  '';

  meta = {
    description = "Login console over Bluetooth RFCOMM and Bluetooth Low Energy, server and client";
    homepage = "https://github.com/remcovanmook/bt-console";
    license = with lib.licenses; [
      gpl2Plus
      lgpl21Plus
      bsd2
    ];
    platforms = lib.platforms.linux;
    mainProgram = "btconsole";
  };
})
