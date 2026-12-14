/*
 * The __sync_* functions for ARMv5 Linux, which has no atomic instructions (ldrex/strex came with
 * ARMv6). GCC's libgcc has these, on the kernel's cmpxchg helper (linux-atomic.c); zig's
 * compiler_rt calls them for its __atomic_* functions and doesn't have them, so nothing links
 * without this. tools/cross-build.sh links it into the armv5 build only.
 *
 * The kernel's helper at 0xffff0fc0 (Documentation/arch/arm/kernel_user_helpers.rst) swaps a
 * word if it still holds the old value and returns 0, with whatever barriers the machine needs.
 * Bytes and halfwords go through the word that holds them (little-endian).
 */
#include <stdint.h>

typedef int (*kuser_cmpxchg_t)(int oldval, int newval, volatile int *ptr);
#define kuser_cmpxchg (*(kuser_cmpxchg_t)0xffff0fc0)

enum { ADD, SUB, OR, AND, XOR, NAND, UMAX, UMIN, SET };

static uint32_t apply(int op, uint32_t a, uint32_t b)
{
	switch (op) {
	case ADD: return a + b;
	case SUB: return a - b;
	case OR: return a | b;
	case AND: return a & b;
	case XOR: return a ^ b;
	case NAND: return ~(a & b);
	case UMAX: return a > b ? a : b;
	case UMIN: return a < b ? a : b;
	default: return b;
	}
}

/* The word that holds a SIZE-byte value at P, and where in it the value is. */
#define WORD(p, size)                                                              \
	volatile int *w = (volatile int *)((uintptr_t)(p) & ~(uintptr_t)3);        \
	unsigned shift = ((uintptr_t)(p) & 3) * 8;                                 \
	uint32_t ones = (size) == 4 ? 0xffffffffu : (1u << ((size) * 8)) - 1;      \
	uint32_t mask = ones << shift

/* Applies OP to the value at P with V; returns the value before. */
static uint32_t fetch_op(volatile void *p, int size, int op, uint32_t v)
{
	WORD(p, size);
	v &= ones;
	for (;;) {
		uint32_t old = (uint32_t)*w, cur = (old & mask) >> shift;
		uint32_t nv = (old & ~mask) | ((apply(op, cur, v) & ones) << shift);
		if (kuser_cmpxchg((int)old, (int)nv, w) == 0)
			return cur;
	}
}

/* Stores NEWV at P if it holds OLDV; returns the value it held. */
static uint32_t cas(volatile void *p, int size, uint32_t oldv, uint32_t newv)
{
	WORD(p, size);
	oldv &= ones;
	newv &= ones;
	for (;;) {
		uint32_t old = (uint32_t)*w, cur = (old & mask) >> shift;
		if (cur != oldv)
			return cur;
		if (kuser_cmpxchg((int)old, (int)((old & ~mask) | (newv << shift)), w) == 0)
			return oldv;
	}
}

/* clang knows the __sync_ names as builtins and won't let C define them: they are asm labels. */
#define FETCH(name, op, size, type)                                                         \
	type sync_##name##_##size(volatile void *p, type v) __asm__("__sync_" #name "_" #size); \
	type sync_##name##_##size(volatile void *p, type v) { return (type)fetch_op(p, size, op, v); }
#define SIZES(name, op) FETCH(name, op, 1, uint8_t) FETCH(name, op, 2, uint16_t) FETCH(name, op, 4, uint32_t)

SIZES(fetch_and_add, ADD)
SIZES(fetch_and_sub, SUB)
SIZES(fetch_and_or, OR)
SIZES(fetch_and_and, AND)
SIZES(fetch_and_xor, XOR)
SIZES(fetch_and_nand, NAND)
SIZES(fetch_and_umax, UMAX)
SIZES(fetch_and_umin, UMIN)
SIZES(lock_test_and_set, SET)

#define CAS(size, type)                                                                              \
	type sync_cas_##size(volatile void *p, type o, type n) __asm__("__sync_val_compare_and_swap_" #size); \
	type sync_cas_##size(volatile void *p, type o, type n) { return (type)cas(p, size, o, n); }
CAS(1, uint8_t)
CAS(2, uint16_t)
CAS(4, uint32_t)
