btclient is a small console client for `btconsole serve`, for machines where the full `btconsole` is too large. See [btclient/README.md](https://github.com/@REPO@/blob/@TAG@/btclient/README.md) for the options and for pairing.

## Download

Each file is a static binary. Pick the one for your architecture, for example:

```bash
curl -fsSLO https://github.com/@REPO@/releases/download/@TAG@/btclient-linux-riscv32
chmod +x btclient-linux-riscv32
./btclient-linux-riscv32 -V
```

| File | For |
|---|---|
| `btclient-linux-x86_64` | 64-bit x86 |
| `btclient-linux-i386` | 32-bit x86 (i686) |
| `btclient-linux-aarch64` | 64-bit ARM |
| `btclient-linux-armv7` | ARMv7 with VFPv3 |
| `btclient-linux-armv6` | ARMv6 with VFP |
| `btclient-linux-armv5` | ARMv5, soft-float |
| `btclient-linux-riscv64` | 64-bit RISC-V |
| `btclient-linux-riscv32` | 32-bit RISC-V (RV32IMAC, soft-float), for example the ESP32-S31 |
| `btclient-linux-mips`, `-mipsel` | 32-bit MIPS (MIPS32r2, soft-float), big and little endian |
| `btclient-linux-mips64`, `-mips64el` | 64-bit MIPS (MIPS64r2), big and little endian |
| `btclient-linux-ppc64le` | 64-bit PowerPC, little endian |
| `btclient-linux-powerpc` | 32-bit PowerPC, soft-float |
| `btclient-linux-loongarch64` | LoongArch |

`SHA256SUMS` lists the checksum of every file. `btclient-licenses.txt` has the licences of btclient and of the code that is linked into the binaries.

```bash
sha256sum -c --ignore-missing SHA256SUMS
```
