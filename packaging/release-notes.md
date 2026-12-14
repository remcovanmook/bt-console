## Install

**On the box** (the server), as root:

```bash
curl -fsSLO https://github.com/@REPO@/releases/latest/download/btconsole-install.ps1
sudo bash btconsole-install.ps1
```

**On your computer** (the client): the same two lines, with `bash btconsole-install.ps1` on macOS, or `sudo bash btconsole-install.ps1 -- --client` on Linux. On Windows, in PowerShell:

```powershell
iwr https://github.com/@REPO@/releases/latest/download/btconsole-install.ps1 -OutFile btconsole-install.ps1
powershell -ExecutionPolicy Bypass -File btconsole-install.ps1
```

The installer picks this machine's build from the release and checks it against the SHA-256 it carries before installing it. It needs bash and openssl; on OpenWrt `opkg install bash openssl-util`, on Alpine `apk add bash openssl`. The [README](https://github.com/@REPO@#readme) covers pairing and connecting.

The other files are what the installer fetches, packages (`.deb`, `.rpm`, Alpine `.apk`, and OpenWrt's `.ipk` and `.apk` for most of its targets), and the source. Each installs `btconsole`. The Linux binaries are static (musl, with basu linked in). The Windows client isn't code-signed yet, so Smart App Control blocks it.
