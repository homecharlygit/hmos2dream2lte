/* lse_test: checks the kernel's EL0 LSE atomic emulation (ARMv8.0 CPUs). Built with -march=armv8.1-a, so the
 * compiler inlines LDADD/SWP/CAS/LDSET/..., and with explicit asm for the byte/half/pair/LDAPR forms.
 * Several threads hammer shared counters; totals must be exact. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdatomic.h>

#define THREADS 6
#define ITERS 200000

static _Atomic uint64_t c64;
static _Atomic uint32_t c32;
static uint8_t c8;
static uint16_t c16;
static _Atomic uint64_t lockv;
static uint64_t plain;               /* protected by a CAS spinlock */
static __attribute__((aligned(16))) uint64_t pair[2];

static void *worker(void *arg)
{
    (void)arg;
    for (int i = 0; i < ITERS; i++) {
        atomic_fetch_add_explicit(&c64, 1, memory_order_relaxed);           /* ldadd x */
        atomic_fetch_add_explicit(&c32, 3, memory_order_acq_rel);           /* ldaddal w */
        uint32_t one = 1;
        asm volatile(".arch armv8.1-a\n ldaddb %w1, wzr, %0" : "+Q"(c8) : "r"(one) : "memory");
        asm volatile(".arch armv8.1-a\n ldaddh %w1, wzr, %0" : "+Q"(c16) : "r"(one) : "memory");
        /* CAS spinlock around a plain increment */
        uint64_t exp;
        do { exp = 0; } while (!atomic_compare_exchange_weak_explicit(&lockv, &exp, 1, memory_order_acquire, memory_order_relaxed));
        plain++;
        atomic_store_explicit(&lockv, 0, memory_order_release);
        /* CASP: 128-bit increment of both halves */
        for (;;) {
            register uint64_t o0 asm("x4") = pair[0], o1 asm("x5") = pair[1];
            register uint64_t n0 asm("x6") = o0 + 1, n1 asm("x7") = o1 + 2;
            uint64_t e0 = o0, e1 = o1;
            asm volatile(".arch armv8.1-a\n caspal x4, x5, x6, x7, [%2]" : "+r"(o0), "+r"(o1) : "r"(pair), "r"(n0), "r"(n1) : "memory");
            if (o0 == e0 && o1 == e1) break;
        }
    }
    return NULL;
}

int main(void)
{
    pthread_t t[THREADS];
    for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
    uint64_t n = (uint64_t)THREADS * ITERS;
    uint64_t old = atomic_exchange(&c64, 7);                               /* swpal */
    uint64_t v; asm volatile(".arch armv8.3-a\n ldapr %0, %1" : "=r"(v) : "Q"(c64));
    uint64_t s = 0x10; asm volatile(".arch armv8.1-a\n ldset %1, %0, %2" : "=&r"(s) : "r"(s), "Q"(c64) : "memory");
    int64_t mx = -5; asm volatile(".arch armv8.1-a\n ldsmax %1, %0, %2" : "=&r"(mx) : "r"(mx), "Q"(c64) : "memory");
    int ok = old == n && c32 == 3 * n && c8 == (uint8_t)n && c16 == (uint16_t)n && plain == n &&
             pair[0] == n && pair[1] == 2 * n && v == 7 && s == 7 && atomic_load(&c64) == 0x17;
    printf("ldadd %llu/%llu ldadd32 %u cas-lock %llu ldaddb %u ldaddh %u casp %llu,%llu swp/ldapr %llu ldset %llu final %llu -> %s\n",
           (unsigned long long)old, (unsigned long long)n, c32, (unsigned long long)plain, c8, c16,
           (unsigned long long)pair[0], (unsigned long long)pair[1], (unsigned long long)v,
           (unsigned long long)s, (unsigned long long)atomic_load(&c64), ok ? "PASS" : "FAIL");
    return !ok;
}
