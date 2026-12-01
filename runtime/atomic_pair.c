#include "cpu.h"

// Only the current CPU's most recent reservation can be used on this host thread.
static __thread Cpu *pair_owner;
static __thread uint64_t pair_high;

#if defined(__x86_64__)
#define PAIR_ATOMIC __attribute__((target("cx16")))
#else
#define PAIR_ATOMIC
#endif

PAIR_ATOMIC __uint128_t rt_load_exclusive_pair(Cpu *c, uint64_t addr) {
    __uint128_t value = __atomic_load_n((__uint128_t *)(uintptr_t)addr, __ATOMIC_ACQUIRE);
    c->excl_addr = addr;
    c->excl_val = (uint64_t)value;
    pair_high = (uint64_t)(value >> 64);
    pair_owner = c;
    return value;
}

PAIR_ATOMIC uint32_t rt_store_exclusive_pair(Cpu *c, uint64_t addr, uint64_t low, uint64_t high) {
    const int reserved = pair_owner == c && c->excl_addr == addr;
    c->excl_addr = ~0ull;
    if (!reserved) return 1;
    pair_owner = NULL;
    __uint128_t expected = ((__uint128_t)pair_high << 64) | c->excl_val;
    __uint128_t value = ((__uint128_t)high << 64) | low;
    return !__atomic_compare_exchange_n((__uint128_t *)(uintptr_t)addr, &expected, value,
                                        0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
