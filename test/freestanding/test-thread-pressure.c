/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Exercise sleeping Linux threads beyond HVF's per-VM vCPU limit.
 * Build without a cross libc, as for test-seqpacket.c.
 * SPDX-License-Identifier: Apache-2.0 */
typedef unsigned long u64;
typedef long i64;

enum { THREADS = 96, STACK_SIZE = 16384 };
static unsigned char stacks[THREADS][STACK_SIZE] __attribute__((aligned(16)));
static int tids[THREADS], ready, gate;
static u64 tls_values[THREADS];

static i64 call(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f) {
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    register i64 x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2),
                     "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}
#define PTR(p) ((i64)(p))
#define CHECK(c, text) do { if (!(c)) { \
    call(64, 2, PTR(text "\n"), sizeof(text "\n") - 1, 0, 0, 0); \
    call(94, 99, 0, 0, 0, 0, 0); __builtin_unreachable(); \
} } while (0)

i64 spawn_thread(void *stack, void *tls, int *tid, u64 index);
void pressure_worker(u64 index);
void _start(void);

__asm__(
    ".text\n"
    ".global spawn_thread\n"
    "spawn_thread:\n"
    "str x3, [x0, #-16]!\n"
    "mov x4, x2\n"
    "mov x3, x1\n"
    "mov x1, x0\n"
    "mov x2, xzr\n"
    "mov x0, #0x0f00\n"
    "movk x0, #0x129, lsl #16\n"
    "mov x8, #220\n"
    "svc #0\n"
    "cbnz x0, 1f\n"
    "ldr x0, [sp], #16\n"
    "bl pressure_worker\n"
    "mov x0, #0\n"
    "mov x8, #93\n"
    "svc #0\n"
    "brk #0\n"
    "1: ret\n"
);

/* Keep SIMD and floating-point control/status live across the syscall,
 * independently of the C compiler's register allocation. */
static void checked_wait(u64 pattern) {
    u64 lo, hi, fpcr, fpsr, tls;
    register i64 x8 __asm__("x8") = 98;
    register i64 x0 __asm__("x0") = PTR(&gate);
    register i64 x1 __asm__("x1") = 128;
    register i64 x2 __asm__("x2") = 0;
    register i64 x3 __asm__("x3") = 0;
    __asm__ volatile(
        "mov v31.d[0], %[pattern]\n"
        "mov v31.d[1], %[pattern]\n"
        "mov x9, #0x1000000\n"
        "msr fpcr, x9\n"
        "mov x9, #0x10\n"
        "msr fpsr, x9\n"
        "svc #0\n"
        "umov %[lo], v31.d[0]\n"
        "umov %[hi], v31.d[1]\n"
        "mrs %[fpcr], fpcr\n"
        "mrs %[fpsr], fpsr\n"
        "mrs %[tls], tpidr_el0\n"
        : "+r"(x0), [lo]"=r"(lo), [hi]"=r"(hi), [fpcr]"=r"(fpcr),
          [fpsr]"=r"(fpsr), [tls]"=r"(tls)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), [pattern]"r"(pattern)
        : "v31", "x9", "memory", "cc");
    CHECK(lo == pattern && hi == pattern, "SIMD state changed");
    CHECK(fpcr == 0x1000000 && fpsr == 0x10, "FP control/status changed");
    CHECK(tls == PTR(&tls_values[pattern - 1]), "TLS changed");
}

void pressure_worker(u64 index) {
    __atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
    call(98, PTR(&ready), 129, THREADS, 0, 0, 0);
    checked_wait(index + 1);
    for (int round = 0; round < 20; round++) checked_wait(index + 1);
}

void _start(void) {
    for (int batch = 0; batch < 3; batch++) {
        ready = gate = 0;
        for (int i = 0; i < THREADS; i++) {
            tids[i] = -1;
            CHECK(spawn_thread(stacks[i] + STACK_SIZE, &tls_values[i],
                               &tids[i], (u64)i) > 0, "clone failed");
        }
        while (__atomic_load_n(&ready, __ATOMIC_SEQ_CST) != THREADS) {
            int value = __atomic_load_n(&ready, __ATOMIC_SEQ_CST);
            if (value != THREADS) call(98, PTR(&ready), 128, value, 0, 0, 0);
        }
        unsigned char st[128] __attribute__((aligned(8)));
        CHECK(call(79, -100, PTR("/proc/self/task"), PTR(st), 0, 0, 0) == 0 &&
              *(unsigned int *)(st + 20) == THREADS + 3,
              "proc task count ignored live sleeping threads");
        if (batch == 2) break; /* exit_group must also wake suspended workers. */
        __atomic_store_n(&gate, 1, __ATOMIC_SEQ_CST);
        call(98, PTR(&gate), 129, THREADS, 0, 0, 0);
        for (int i = 0; i < THREADS; i++) {
            int tid;
            while ((tid = __atomic_load_n(&tids[i], __ATOMIC_SEQ_CST)) != 0)
                call(98, PTR(&tids[i]), 0, tid, 0, 0, 0);
        }
    }
    const char result[] = "96-thread state, reuse and exit_group passed\n";
    call(64, 1, PTR(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
