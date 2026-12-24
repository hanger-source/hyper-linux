/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* A new anonymous VMA reads as zero even when it starts PROT_NONE.
 *
 * Build and run like the other freestanding tests:
 *   clang --target=aarch64-linux-gnu -ffreestanding -fno-stack-protector -O2 \
 *     -c test/freestanding/test-mmap-replace.c -o test-mmap-replace.o
 *   ld.lld -static -T test/simple.ld -o test-mmap-replace test-mmap-replace.o
 *   hl ./test-mmap-replace
 */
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

#define PAGE 4096
#define PROT_RW 3
#define MAP_PRIVATE_ANON 0x22
#define MAP_FIXED 0x10

static int equal(volatile unsigned char *p, i64 length, unsigned char value) {
    for (i64 i = 0; i < length; i++) if (p[i] != value) return 0;
    return 1;
}

/* mmap(MAP_FIXED) installs a new VMA even when it is PROT_NONE. Making it
 * accessible later must not bring the replaced bytes back. */
static void check_fixed_replacement(void) {
    i64 base = call(222, 0, 3 * PAGE, PROT_RW, MAP_PRIVATE_ANON, -1, 0);
    CHECK(base > 0, "reserve failed");
    volatile unsigned char *bytes = (void *)base;
    for (i64 i = 0; i < 3 * PAGE; i++) bytes[i] = 37;
    i64 mid = base + PAGE;
    /* mprotect alone keeps the contents: it is still the same VMA. */
    CHECK(call(226, mid, PAGE, 0, 0, 0, 0) == 0 &&
          call(226, mid, PAGE, PROT_RW, 0, 0, 0) == 0 &&
          equal(bytes, 3 * PAGE, 37),
          "mprotect alone lost contents");
    CHECK(call(222, mid, PAGE, 0, MAP_PRIVATE_ANON | MAP_FIXED, -1, 0) == mid,
          "replace failed");
    CHECK(call(226, mid, PAGE, PROT_RW, 0, 0, 0) == 0, "recommit failed");
    CHECK(equal(bytes, PAGE, 37) && equal(bytes + 2 * PAGE, PAGE, 37),
          "neighbouring pages changed");
    CHECK(equal(bytes + PAGE, PAGE, 0),
          "replaced page kept the old contents");
    /* An accessible replacement is zeroed as well. */
    bytes[PAGE] = 41;
    CHECK(call(222, mid, PAGE, PROT_RW, MAP_PRIVATE_ANON | MAP_FIXED, -1, 0) == mid &&
          equal(bytes + PAGE, PAGE, 0),
          "accessible replacement kept the old contents");
    CHECK(call(215, base, 3 * PAGE, 0, 0, 0, 0) == 0, "unmap failed");
}

/* A range freed while PROT_NONE is not cleared by munmap, so a later
 * reservation can land on its bytes. Every reservation must read as zero
 * once it is made accessible. The loop does not assume address reuse:
 * Linux returns a fresh zero page wherever the reservation lands. */
static void check_reservation_reuse(void) {
    for (int round = 0; round < 16; round++) {
        i64 base = call(222, 0, 4 * PAGE, PROT_RW, MAP_PRIVATE_ANON, -1, 0);
        CHECK(base > 0, "reserve failed");
        volatile unsigned char *bytes = (void *)base;
        for (i64 i = 0; i < 4 * PAGE; i++) bytes[i] = 0x5a;
        CHECK(call(226, base, 4 * PAGE, 0, 0, 0, 0) == 0, "protect failed");
        CHECK(call(215, base, 4 * PAGE, 0, 0, 0, 0) == 0, "unmap failed");
        i64 reserved = call(222, 0, 4 * PAGE, 0, MAP_PRIVATE_ANON, -1, 0);
        CHECK(reserved > 0, "reservation failed");
        CHECK(call(226, reserved, 4 * PAGE, PROT_RW, 0, 0, 0) == 0,
              "commit failed");
        CHECK(equal((void *)reserved, 4 * PAGE, 0),
              "reservation reused old contents");
        CHECK(call(215, reserved, 4 * PAGE, 0, 0, 0, 0) == 0, "unmap failed");
    }
}

/* Keep both edges inside a host page. Recommit the same hot buffer as
 * well as a sparse one, and check the complete range after each replace. */
static void check_large_replacement(void) {
    const i64 size = 5 * 1024 * 1024;
    const i64 span = size + 2 * PAGE;
    i64 base = call(222, 0, span, PROT_RW, MAP_PRIVATE_ANON, -1, 0);
    CHECK(base > 0, "large mapping failed");
    volatile unsigned char *p = (void *)(base + PAGE);
    p[-1] = 19;
    p[size] = 43;
    for (int pass = 0; pass < 3; ++pass) {
        i64 step = pass ? 1 : 128 * PAGE;
        for (i64 i = 0; i < size; i += step) p[i] = 61;
        if (pass == 2) {
            CHECK(call(226, P(p), 2 * PAGE, 0, 0, 0, 0) == 0 &&
                  call(226, P(p + 3 * PAGE), PAGE, 0, 0, 0, 0) == 0 &&
                  call(226, P(p + size - PAGE), PAGE, 0, 0, 0, 0) == 0,
                  "guard pages failed");
        }
        CHECK(call(222, P(p), size, 0, MAP_PRIVATE_ANON | MAP_FIXED, -1, 0) == P(p),
              "large replacement failed");
        CHECK(call(226, P(p), size, PROT_RW, 0, 0, 0) == 0,
              "large recommit failed");
        CHECK(p[-1] == 19 && p[size] == 43, "large replacement damaged neighbours");
        CHECK(equal(p, size, 0), "large replacement retained old bytes");
    }
    CHECK(call(215, base, span, 0, 0, 0, 0) == 0, "large unmap failed");
}

/* A live payload followed by an untouched reservation. The Linux mapping
 * starts and ends inside Darwin pages. Both edges share a page with an
 * unrelated writable mapping, and the tail itself has old contents. */
static void check_partial_replacement(void) {
    const i64 size = 8 * 1024 * 1024;
    const i64 span = size + 6 * PAGE;
    const i64 used = 5 * 1024 * 1024 + PAGE;
    i64 base = call(222, 0, span, 0, MAP_PRIVATE_ANON, -1, 0);
    CHECK(base > 0, "partial mapping failed");
    i64 addr = ((base + 4 * PAGE - 1) & -(4 * PAGE)) + PAGE;
    volatile unsigned char *p = (void *)addr;
    CHECK(call(226, addr - PAGE, used + PAGE, PROT_RW, 0, 0, 0) == 0 &&
          call(226, addr + size - PAGE, 2 * PAGE, PROT_RW, 0, 0, 0) == 0,
          "partial commit failed");
    p[-1] = 29;
    p[size] = 71;
    for (i64 i = 0; i < used; i++) p[i] = 37;
    p[size - 1] = 43;
    CHECK(call(222, addr, size, 0, MAP_PRIVATE_ANON | MAP_FIXED, -1, 0) == addr,
          "partial replacement failed");
    CHECK(call(226, addr, size, PROT_RW, 0, 0, 0) == 0, "partial recommit failed");
    CHECK(p[-1] == 29 && p[size] == 71, "partial replacement damaged neighbours");
    CHECK(equal(p, size, 0), "partial replacement retained old bytes");
    CHECK(call(215, base, span, 0, 0, 0, 0) == 0, "partial unmap failed");
}

void _start(void);
void _start(void) {
    check_fixed_replacement();
    check_reservation_reuse();
    check_large_replacement();
    check_partial_replacement();
    const char result[] = "anonymous replacement and reservation start from zero pages\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
