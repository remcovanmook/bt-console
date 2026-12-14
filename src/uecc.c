// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * micro-ecc v1.1 (src/vendor/uecc, BSD 2-clause), built for P-256 only and in portable C: no
 * inline assembly, so every target the static builds cover compiles the same code. sshkey.c uses
 * it to check ECDSA P-256 signatures, and the clients to make them.
 */
#define uECC_PLATFORM		0	/* uECC_arch_other */
#define uECC_SUPPORTS_secp160r1	0
#define uECC_SUPPORTS_secp192r1	0
#define uECC_SUPPORTS_secp224r1	0
#define uECC_SUPPORTS_secp256k1	0
/* its Windows random source asks MSVC's linker for advapi32 with a #pragma comment; mingw links it anyway */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunknown-pragmas"
#include "vendor/uecc/uECC.c"
#pragma GCC diagnostic pop
