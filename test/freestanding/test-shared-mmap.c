/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
/* Exercise real shared backing across aliases, fork, exec and 4KB holes. */
typedef long i64;
static volatile int private_marker = 7;
static char child_stack[32768] __attribute__((aligned(16)));
static volatile char *vfork_alias;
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

void test_main(i64 *sp);
void vfork_child(void);
i64 spawn_child(void *sp);
void _start(void);
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nbl test_main\nbrk #0\n"
        ".global spawn_child\nspawn_child:\nmov x1, x0\nmov x0, #0x4111\n"
        "mov x2, xzr\nmov x3, xzr\nmov x4, xzr\nmov x8, #220\nsvc #0\n"
        "cbnz x0, 1f\nbl vfork_child\nbrk #0\n1: ret\n");

void vfork_child(void) {
    vfork_alias[8192] = 66;
    char *const args[] = {"/test/test-shared-mmap", "after-exec", 0};
    call(221, PTR(args[0]), PTR(args), 0, 0, 0, 0);
    call(94, 98, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

/* Each tile has a distinct backing. A lost or reordered descriptor in
 * any fork batch changes the child's pixels. */
static void check_tiles(void) {
    enum { count = 320, size = 256 * 1024 };
    i64 views[count];
    i64 spare = -1;
    for (int i = 0; i < count; i++) {
        i64 fd = call(279, PTR("tile"), 0, 0, 0, 0, 0);
        CHECK(fd >= 0 && call(46, fd, size, 0, 0, 0, 0) == 0,
              "tile backing failed");
        views[i] = call(222, 0, size, 3, 1, fd, 0);
        CHECK(views[i] > 0, "could not map compositor tiles");
        *(volatile int *)views[i] = i + 1;
        if (i == 1) spare = fd;
        else call(57, fd, 0, 0, 0, 0, 0);
    }
    CHECK(call(215, views[1], size, 0, 0, 0, 0) == 0, "tile unmap failed");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "tile fork failed");
    if (child == 0) {
        views[1] = call(222, 0, size, 3, 1, spare, 0);
        CHECK(views[1] > 0, "tile remap failed");
        for (int i = 0; i < count; i++)
            CHECK(*(volatile int *)views[i] == i + 1, "fork lost a tile");
        *(volatile int *)views[count - 1] = 71;
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int status = 0;
    CHECK(call(260, child, PTR(&status), 0, 0, 0, 0) == child && status == 0 &&
          *(volatile int *)views[count - 1] == 71, "child lost tile sharing");
    call(57, spare, 0, 0, 0, 0, 0);
    for (int i = 0; i < count; i++)
        if (i != 1)
            CHECK(call(215, views[i], size, 0, 0, 0, 0) == 0, "tile cleanup failed");
}

void test_main(i64 *sp) {
    if (sp[0] > 1) {
        CHECK(private_marker == 7, "exec kept old private memory");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    check_tiles();
    i64 fd = call(279, PTR("shared-test"), 0, 0, 0, 0, 0);
    CHECK(fd >= 0, "memfd failed");
    CHECK(call(46, fd, 32768, 0, 0, 0, 0) == 0, "truncate failed");
    i64 first = call(222, 0, 16384, 3, 1, fd, 0);
    i64 second = call(222, 0, 12288, 3, 1, fd, 4096);
    CHECK(first > 0 && second > 0, "shared mmap failed");
    volatile char *a = (volatile char *)first;
    volatile char *b = (volatile char *)second;
    a[4096] = 31;
    CHECK(b[0] == 31, "aliases do not share writes");
    b[8192] = 43;
    CHECK(a[12288] == 43, "offset alias wrong");
    char value = 0;
    CHECK(call(67, fd, PTR(&value), 1, 4096, 0, 0) == 1 && value == 31,
          "shared write not visible to pread");
    CHECK(call(68, fd, PTR("x"), 1, 8192, 0, 0) == 1 && a[8192] == 'x',
          "pwrite not visible in mapping");
    CHECK(call(226, first, 16384, 0, 0, 0, 0) == 0, "PROT_NONE failed");
    CHECK(call(226, first, 16384, 3, 0, 0, 0) == 0 && a[4096] == 31,
          "mprotect lost shared IPA");
    CHECK(call(215, first + 4096, 4096, 0, 0, 0, 0) == 0,
          "partial munmap failed");
    CHECK(call(222, first + 4096, 4096, 3, 0x32, -1, 0) == first + 4096,
          "private hole overlay failed");
    a[4096] = 77;
    CHECK(b[0] == 31, "private hole changed shared file");
    a[12288] = 44;
    CHECK(b[8192] == 44, "partial unmap broke remaining alias");
    CHECK(call(227, second, 12288, 4, 0, 0, 0) == 0, "msync failed");
    CHECK(call(227, second, 12288, 5, 0, 0, 0) == -22,
          "msync accepted conflicting flags");
    i64 ro = call(56, -100, PTR("/test/test-shared-mmap"), 0, 0, 0, 0);
    CHECK(ro >= 0, "readonly open failed");
    i64 read_map = call(222, 0, 4096, 1, 1, ro, 0);
    CHECK(read_map > 0 && *(volatile unsigned char *)read_map == 0x7f,
          "readonly shared mmap failed");
    CHECK(call(226, read_map, 4096, 3, 0, 0, 0) == -13,
          "mprotect escalated readonly backing");
    CHECK(call(222, 0, 4096, 3, 1, ro, 0) == -13,
          "writable mmap accepted readonly backing");
    CHECK(call(215, read_map, 4096, 0, 0, 0, 0) == 0, "readonly munmap failed");
    call(57, ro, 0, 0, 0, 0, 0);

    i64 anon = call(222, 0, 4096, 3, 0x21, -1, 0);
    CHECK(anon > 0, "anonymous shared mmap failed");
    *(volatile int *)anon = 19;
    CHECK(call(57, fd, 0, 0, 0, 0, 0) == 0, "close backing fd failed");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork with shared maps failed");
    if (child == 0) {
        CHECK(a[4096] == 77 && b[0] == 31 && b[8192] == 44,
              "fork lost shared views or hole");
        b[8192] = 55;
        *(volatile int *)anon = 29;
        private_marker = 9;
        char *const args[] = {"/test/test-shared-mmap", "after-exec", 0};
        call(221, PTR(args[0]), PTR(args), 0, 0, 0, 0);
        call(94, 98, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int status = 0;
    CHECK(call(260, child, PTR(&status), 0, 0, 0, 0) == child && status == 0,
          "shared fork/exec child failed");
    CHECK(a[12288] == 55 && b[8192] == 55 &&
          *(volatile int *)anon == 29, "child writes not shared");
    CHECK(private_marker == 7 && a[4096] == 77, "fork leaked private writes");
    vfork_alias = b;
    i64 shared_child = spawn_child(child_stack + sizeof(child_stack));
    CHECK(shared_child > 0 && b[8192] == 66, "vfork lost shared mapping");
    CHECK(call(260, shared_child, PTR(&status), 0, 0, 0, 0) == shared_child &&
          status == 0 && a[12288] == 66, "vfork exec damaged parent mapping");
    CHECK(call(215, first, 16384, 0, 0, 0, 0) == 0 &&
          call(215, second, 12288, 0, 0, 0, 0) == 0 &&
          call(215, anon, 4096, 0, 0, 0, 0) == 0, "shared cleanup failed");
    const char result[] = "shared mmap aliases, offsets, holes, fork and exec passed\n";
    call(64, 1, PTR(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
