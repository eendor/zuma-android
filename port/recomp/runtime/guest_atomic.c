#include "recomp_runtime.h"

#define ATOMIC_RMW(Type)                                                       \
    do {                                                                       \
        Type *p = recomp_ptr(address);                                         \
        Type arg = (Type)value;                                                \
        switch (op) {                                                          \
            case RECOMP_ATOMIC_ADD: return __atomic_fetch_add(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_SUB: return __atomic_fetch_sub(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_AND: return __atomic_fetch_and(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_OR: return __atomic_fetch_or(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_XOR: return __atomic_fetch_xor(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_EXCHANGE: return __atomic_exchange_n(p, arg, __ATOMIC_SEQ_CST); \
            case RECOMP_ATOMIC_COMPARE_EXCHANGE: {                              \
                Type old = (Type)expected;                                     \
                if (!__atomic_compare_exchange_n(p, &old, arg, false,           \
                                                 __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) \
                    __atomic_thread_fence(__ATOMIC_SEQ_CST);                    \
                return old;                                                    \
            }                                                                  \
        }                                                                      \
    } while (0)

uint32_t recomp_atomic_rmw(uint32_t address, unsigned width, RecompAtomicOp op,
                           uint32_t value, uint32_t expected) {
    // Win32 interlocked operands are naturally aligned. ARM exclusive accesses
    // require this alignment, so an unexpected x86 split lock is diagnosed.
    if (address & (width - 1u))
        recomp_unresolved(address, "unaligned locked memory operand");
    switch (width) {
        case 1: ATOMIC_RMW(uint8_t); break;
        case 2: ATOMIC_RMW(uint16_t); break;
        case 4: ATOMIC_RMW(uint32_t); break;
    }
    recomp_unresolved(address, "invalid locked memory operation");
}

int recomp_cmpxchg8b(uint32_t address, uint64_t *expected, uint64_t desired) {
    // Interlocked 64-bit operands (SLIST_HEADER, InterlockedCompareExchange64)
    // are 8-byte aligned by contract, which ARM exclusive pairs also require.
    if (address & 7u)
        recomp_unresolved(address, "unaligned cmpxchg8b operand");
    uint64_t *p = recomp_ptr(address);
    return __atomic_compare_exchange_n(p, expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}
