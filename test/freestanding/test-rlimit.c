/* Linux arm64 rlimit buffers, including the read-only page probe used by
 * Chromium renderers. Run directly under hl, without a libc syscall wrapper. */
typedef long i64;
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
#define CHECK(c, text) do { if (!(c)) { \
    call(64, 2, (i64)(text "\n"), sizeof(text "\n") - 1, 0, 0, 0); \
    call(94, 1, 0, 0, 0, 0, 0); __builtin_unreachable(); \
} } while (0)
#define getlimit(addr) call(163, 6, (addr), 0, 0, 0, 0)
#define prlimit(in, out) call(261, 0, 6, (in), (out), 0, 0)

void _start(void) {
    i64 limits[2];
    CHECK(getlimit((i64)limits) == 0, "getrlimit on stack");
    i64 base = call(222, 0, 8192, 3, 0x22, -1, 0);
    CHECK(base > 0, "mmap");
    i64 page = base + 4096;
    volatile i64 *p = (void *)page;
    p[0] = 123456;
    CHECK(call(226, page, 4096, 1, 0, 0, 0) == 0, "protect read-only");
    CHECK(prlimit(0, page) == -14 && p[0] == 123456,
          "prlimit64 must reject a read-only destination without writing");
    CHECK(getlimit(page) == -14 && p[0] == 123456, "getrlimit read-only");
    CHECK(getlimit(page - 8) == -14 && p[0] == 123456, "cross-page output");
    CHECK(call(226, page, 4096, 0, 0, 0, 0) == 0, "protect none");
    CHECK(prlimit(page, 0) == -14 && getlimit(page) == -14, "PROT_NONE");
    CHECK(call(226, page, 4096, 3, 0, 0, 0) == 0, "restore writable");
    CHECK(prlimit(0, page - 8) == 0 && p[-1] == limits[0] && p[0] == limits[1],
          "writable cross-page output");
    CHECK(call(215, page, 4096, 0, 0, 0, 0) == 0 && getlimit(page) == -14,
          "unmapped output");
    CHECK(getlimit(0) == -14 && call(164, 6, 0, 0, 0, 0, 0) == -14 &&
          prlimit(0, 0) == 0, "only prlimit64 takes optional pointers");
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
