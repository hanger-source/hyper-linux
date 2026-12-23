/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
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
#define P(p) ((i64)(p))
#define CHECK(c, text) do { if (!(c)) { \
    call(64, 2, P(text "\n"), sizeof(text "\n") - 1, 0, 0, 0); \
    call(94, 99, 0, 0, 0, 0, 0); __builtin_unreachable(); \
} } while (0)
static int equal(volatile unsigned char *p, i64 length, unsigned char value) {
    for (i64 i = 0; i < length; i++) if (p[i] != value) return 0;
    return 1;
}

static i64 max_rss_kib(void) {
    i64 usage[18];
    CHECK(call(165, 0, P(usage), 0, 0, 0, 0) == 0, "getrusage failed");
    return usage[4]; /* ru_maxrss follows two timevals on Linux arm64 */
}

static void check_sparse_discard(void) {
    const i64 size = 64L << 20;
    i64 base = call(222, 0, size, 0, 0x22, -1, 0);
    CHECK(base > 0, "reserve sparse range");
    volatile unsigned char *data = (void *)base;
    const i64 offsets[] = {0, 4096, size / 2, size - 8192, size - 4096};
    for (int i = 0; i < 5; i++) {
        CHECK(call(226, base + offsets[i], 4096, 3, 0, 0, 0) == 0, "commit sparse page");
        data[offsets[i]] = 0x6b;
    }
    CHECK(call(226, base, size, 0, 0, 0, 0) == 0, "reprotect sparse range");
    i64 before = max_rss_kib();
    CHECK(call(233, base + 4096, size - 8192, 4, 0, 0, 0) == 0, "discard sparse range");
    CHECK(max_rss_kib() - before < size / 2048, "discard populated the reservation");
    for (int i = 0; i < 5; i++) {
        CHECK(call(226, base + offsets[i], 4096, 3, 0, 0, 0) == 0, "recommit sparse page");
        CHECK(data[offsets[i]] == (i == 0 || i == 4 ? 0x6b : 0),
              "discard corrupted boundary or retained dirty data");
    }
}
void _start(void);
void _start(void) {
    i64 mapping = call(222, 0, 12288, 3, 0x22, -1, 0);
    CHECK(mapping > 0, "private mmap failed");
    volatile unsigned char *bytes = (void *)mapping;
    for (int i = 0; i < 12288; i++) bytes[i] = 0x5a;
    CHECK(call(233, mapping, 4096, -1, 0, 0, 0) == -22 &&
          call(233, mapping, 0, -1, 0, 0, 0) == -22,
          "invalid advice accepted");
    CHECK(call(233, mapping + 1, 4096, 4, 0, 0, 0) == -22,
          "unaligned address accepted");
    CHECK(call(233, mapping + 4096, 1, 4, 0, 0, 0) == 0 &&
          equal(bytes, 4096, 0x5a) && equal(bytes + 4096, 4096, 0) &&
          equal(bytes + 8192, 4096, 0x5a),
          "DONTNEED did not discard only the rounded page");
    CHECK(call(226, mapping, 4096, 1, 0, 0, 0) == 0 &&
          call(233, mapping, 4096, 4, 0, 0, 0) == 0 && equal(bytes, 4096, 0),
          "read-only anonymous discard failed");
    CHECK(call(233, mapping, 12288, 4, 0, 0, 0) == 0 && equal(bytes, 12288, 0),
          "discard across protection splits failed");
    CHECK(call(226, mapping, 4096, 3, 0, 0, 0) == 0, "restore protection failed");
    bytes[4096] = 0x73;
    i64 shared = call(222, 0, 4096, 3, 0x21, -1, 0);
    CHECK(shared > 0, "shared mmap failed");
    *(volatile unsigned char *)shared = 0x7e;
    CHECK(call(233, shared, 4096, 4, 0, 0, 0) == 0 &&
          *(volatile unsigned char *)shared == 0x7e &&
          call(233, shared, 4096, 8, 0, 0, 0) == -22,
          "shared memory contents or FREE validation corrupted");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork failed");
    if (!child) {
        check_sparse_discard();
        CHECK(call(233, mapping + 4096, 4096, 4, 0, 0, 0) == 0 && bytes[4096] == 0,
              "child private discard failed");
        CHECK(call(233, shared, 4096, 4, 0, 0, 0) == 0 &&
              *(volatile unsigned char *)shared == 0x7e, "child shared discard corrupted bytes");
        *(volatile unsigned char *)shared = 0x42;
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int status;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0 &&
          bytes[4096] == 0x73 && *(volatile unsigned char *)shared == 0x42,
          "discard crossed fork or shared mapping boundaries");
    i64 high = call(222, 0x600000000000L, 8192, 3, 0x100022, -1, 0);
    CHECK(high == 0x600000000000L, "high VA mmap failed");
    *(volatile unsigned char *)high = 0xa5;
    CHECK(call(233, high, 8192, 4, 0, 0, 0) == 0 &&
          equal((void *)high, 8192, 0), "high VA discard failed");
    CHECK(call(215, mapping + 8192, 4096, 0, 0, 0, 0) == 0 &&
          call(233, mapping + 8192, 4096, 4, 0, 0, 0) == -12,
          "unmapped range accepted");
    CHECK(call(233, mapping, -1, 4, 0, 0, 0) == -22,
          "overflowing range accepted");
    const char result[] = "madvise private zeroing, bounds, protections, aliases and fork/shared ownership passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
