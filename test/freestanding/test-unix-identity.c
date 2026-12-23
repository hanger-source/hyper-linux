/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Kernel-backed AF_UNIX credentials must agree with guest filesystem identity. */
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
static void peer(int fd, int pid) {
    struct { int pid; unsigned uid, gid; } credential = {-1, -1u, -1u};
    unsigned length = sizeof(credential);
    CHECK(call(209, fd, 1, 17, P(&credential), P(&length), 0) == 0,
          "SO_PEERCRED failed");
    CHECK(length == sizeof(credential) && credential.pid == pid &&
          credential.uid == (unsigned)call(174, 0, 0, 0, 0, 0, 0) &&
          credential.gid == (unsigned)call(176, 0, 0, 0, 0, 0, 0),
          "peer credentials disagree with guest process identity");
}
void _start(void);
void _start(void) {
    int sockets[2];
    CHECK(call(199, 1, 1, 0, P(sockets), 0, 0) == 0, "socketpair failed");
    int pid = (int)call(172, 0, 0, 0, 0, 0, 0);
    peer(sockets[0], pid);
    int copy = (int)call(25, sockets[0], 0, 0, 0, 0, 0);
    CHECK(copy >= 0, "duplicate failed");
    peer(copy, pid);
    unsigned char stat[256] __attribute__((aligned(8)));
    CHECK(call(79, -100, P("/test/test-unix-identity"), P(stat), 0, 0, 0) == 0,
          "stat owned file failed");
    CHECK(*(unsigned *)(stat + 24) == (unsigned)call(174, 0, 0, 0, 0, 0, 0) &&
          *(unsigned *)(stat + 28) == (unsigned)call(176, 0, 0, 0, 0, 0, 0),
          "stat ownership disagrees with process identity");
    CHECK(call(291, -100, P("/test/test-unix-identity"), 0, 0x7ff, P(stat), 0) == 0 &&
          *(unsigned *)(stat + 20) == (unsigned)call(174, 0, 0, 0, 0, 0, 0) &&
          *(unsigned *)(stat + 24) == (unsigned)call(176, 0, 0, 0, 0, 0, 0),
          "statx ownership disagrees with process identity");
    CHECK(call(79, -100, P("/root-owned"), P(stat), 0, 0, 0) == 0 &&
          *(unsigned *)(stat + 24) != (unsigned)call(174, 0, 0, 0, 0, 0, 0),
          "unmapped native owner aliases guest user");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork failed");
    if (!child) {
        peer(sockets[1], pid);
        CHECK(call(64, sockets[1], P("x"), 1, 0, 0, 0) == 1, "child write failed");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    char byte;
    CHECK(call(63, sockets[0], P(&byte), 1, 0, 0, 0) == 1 && byte == 'x',
          "parent receive failed");
    int status;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0,
          "child peer credential check failed");
    const char result[] = "Unix peer credentials, dup/fork and filesystem identity passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
