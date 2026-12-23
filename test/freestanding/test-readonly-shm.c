/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* An unlinked shared file must remain coherent through fork and SCM_RIGHTS. */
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
struct iov { void *base; unsigned long len; };
struct message {
    void *name; unsigned namelen, pad;
    struct iov *iov; unsigned long iovlen;
    void *control; unsigned long controllen;
    unsigned flags, pad2;
};
struct control { unsigned long len; int level, type, fd, pad; };
void _start(void);
void _start(void) {
    i64 rw = call(56, -100, P("/data/shared-source"), 0xc2, 0600, 0, 0);
    CHECK(rw >= 0 && call(46, rw, 16384, 0, 0, 0, 0) == 0, "create failed");
    i64 ro = call(56, -100, P("/data/shared-source"), 0, 0, 0, 0);
    CHECK(ro >= 0, "readonly open failed");
    CHECK(call(24, ro, 100, 0, 0, 0, 0) == 100, "dup3 failed");
    call(57, ro, 0, 0, 0, 0, 0);
    ro = 100;
    CHECK(call(35, -100, P("/data/shared-source"), 0, 0, 0, 0) == 0,
          "unlink failed");
    i64 map = call(222, 0, 16384, 3, 1, rw, 0);
    CHECK(map > 0, "writer map failed");
    *(volatile int *)map = 41;
    int pair[2];
    CHECK(call(199, 1, 5, 0, P(pair), 0, 0) == 0, "socketpair failed");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork failed");
    if (child == 0) {
        i64 inherited = call(222, 0, 16384, 1, 1, ro, 0);
        CHECK(inherited > 0 && *(volatile int *)inherited == 41,
              "fork lost readonly backing");
        call(57, ro, 0, 0, 0, 0, 0);
        call(57, rw, 0, 0, 0, 0, 0);
        char byte = 0;
        struct iov vec = {&byte, 1};
        struct control ctrl = {0};
        struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
        CHECK(call(212, pair[1], P(&msg), 0, 0, 0, 0) == 1 &&
              ctrl.level == 1 && ctrl.type == 1 && ctrl.fd >= 0,
              "receive descriptor failed");
        i64 alias = call(222, 0, 16384, 1, 1, ctrl.fd, 0);
        CHECK(alias > 0 && *(volatile int *)alias == 41,
              "SCM_RIGHTS lost readonly backing");
        CHECK(call(226, alias, 16384, 3, 0, 0, 0) == -13 &&
              call(68, ctrl.fd, P("x"), 1, 0, 0, 0) == -9,
              "readonly handle gained write access");
        *(volatile int *)map = 73;
        CHECK(*(volatile int *)inherited == 73 && *(volatile int *)alias == 73,
              "readonly views are snapshots");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    char byte = 'f';
    struct iov vec = {&byte, 1};
    struct control ctrl = {20, 1, 1, (int)ro, 0};
    struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
    CHECK(call(211, pair[0], P(&msg), 0, 0, 0, 0) == 1, "send descriptor failed");
    int status = -1;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0 &&
          *(volatile int *)map == 73, "child failed or writes not shared");
    const char result[] = "unlinked readonly shared backing, fork and SCM_RIGHTS passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
