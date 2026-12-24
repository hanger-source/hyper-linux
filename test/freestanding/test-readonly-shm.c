/* Modified by hanger-source on 2026-12-24 for Linux App on HL. */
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
struct control { unsigned long len; int level, type, fd, second; };

static i64 create_shared(i64 size, i64 *writer) {
    i64 rw = call(56, -100, P("/data/shared-source"), 0xc2, 0600, 0, 0);
    CHECK(rw >= 0 && call(46, rw, size, 0, 0, 0, 0) == 0, "create failed");
    i64 ro = call(56, -100, P("/data/shared-source"), 0, 0, 0, 0);
    CHECK(ro >= 0, "readonly open failed");
    CHECK(call(24, ro, 100, 0, 0, 0, 0) == 100, "dup3 failed");
    call(57, ro, 0, 0, 0, 0, 0);
    CHECK(call(35, -100, P("/data/shared-source"), 0, 0, 0, 0) == 0,
          "unlink failed");
    i64 map = call(222, 0, size, 3, 1, rw, 0);
    CHECK(map > 0, "writer map failed");
    call(57, rw, 0, 0, 0, 0, 0);
    *(volatile int *)map = 41;
    *writer = map;
    return 100;
}

static void check_rights(int socket_type) {
    int pair[2];
    CHECK(call(199, 1, socket_type, 0, P(pair), 0, 0) == 0, "socketpair failed");
    /* Only the record receiver inherits the source file. */
    i64 size = socket_type == 1 ? 8 : 16384;
    i64 map = -1, ro = -1;
    if (socket_type == 5) ro = create_shared(size, &map);
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork failed");
    if (child == 0) {
        call(57, pair[0], 0, 0, 0, 0, 0);
        i64 inherited = -1;
        if (socket_type == 5) {
            inherited = call(222, 0, 16384, 1, 1, ro, 0);
            CHECK(inherited > 0 && *(volatile int *)inherited == 41,
                  "fork lost readonly backing");
            call(57, ro, 0, 0, 0, 0, 0);
        }
        char byte = 0;
        struct iov vec = {&byte, 1};
        struct control ctrl = {0};
        struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
        CHECK(call(212, pair[1], P(&msg), 0, 0, 0, 0) == 1 &&
              byte == 'f' && ctrl.len == 20 && ctrl.level == 1 &&
              ctrl.type == 1 && ctrl.fd >= 0 && !(msg.flags & 8),
              "receive descriptor failed");
        i64 alias = call(222, 0, 8, 1, 1, ctrl.fd, 0);
        CHECK(alias > 0 && *(volatile int *)alias == 41,
              "SCM_RIGHTS lost readonly backing");
        CHECK(call(226, alias, 4096, 3, 0, 0, 0) == -13 &&
              call(68, ctrl.fd, P("x"), 1, 0, 0, 0) == -9,
              "readonly handle gained write access");
        if (socket_type == 1) {
            CHECK(call(64, pair[1], P("r"), 1, 0, 0, 0) == 1 &&
                  call(63, pair[1], P(&byte), 1, 0, 0, 0) == 1 &&
                  byte == 'u', "update synchronization failed");
        } else {
            *(volatile int *)map = 73;
            CHECK(*(volatile int *)inherited == 73, "inherited view is a snapshot");
        }
        CHECK(*(volatile int *)alias == 73, "received view is a snapshot");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    call(57, pair[1], 0, 0, 0, 0, 0);
    if (socket_type == 1) ro = create_shared(size, &map);
    char byte = 'f';
    struct iov vec = {&byte, 1};
    struct control ctrl = {20, 1, 1, (int)ro, 0};
    struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
    CHECK(call(211, pair[0], P(&msg), 0, 0, 0, 0) == 1, "send descriptor failed");
    call(57, ro, 0, 0, 0, 0, 0);
    if (socket_type == 1) {
        CHECK(call(63, pair[0], P(&byte), 1, 0, 0, 0) == 1 && byte == 'r',
              "receiver did not map the file");
        *(volatile int *)map = 73;
        CHECK(call(64, pair[0], P("u"), 1, 0, 0, 0) == 1, "notify failed");
    }
    int status = -1;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0 &&
          *(volatile int *)map == 73, "child failed or writes not shared");
    call(57, pair[0], 0, 0, 0, 0, 0);
    call(215, map, size, 0, 0, 0, 0);
}

/* A stream endpoint can travel alongside an unrelated file. Forward the
 * received file back over that endpoint, reading the bytes in two parts. */
static void check_forward(void) {
    int outer[2], inner[2];
    CHECK(call(199, 1, 1, 0, P(outer), 0, 0) == 0 &&
          call(199, 1, 1, 0, P(inner), 0, 0) == 0, "create streams");
    i64 map;
    int ro = (int)create_shared(8, &map);
    char byte = 'a';
    struct iov vec = {&byte, 1};
    struct control ctrl = {24, 1, 1, inner[1], ro};
    struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
    CHECK(call(211, outer[0], P(&msg), 0, 0, 0, 0) == 1, "send mixed");
    call(57, inner[1], 0, 0, 0, 0, 0);
    call(57, ro, 0, 0, 0, 0, 0);
    ctrl = (struct control){0};
    CHECK(call(212, outer[1], P(&msg), 0, 0, 0, 0) == 1 &&
          ctrl.len == 24 && !msg.flags, "receive mixed");
    int sender = ctrl.fd;
    ctrl.fd = ctrl.second;
    ctrl.len = 20;
    vec = (struct iov){"bc", 2};
    CHECK(call(211, sender, P(&msg), 0, 0, 0, 0) == 2, "forward fd");
    call(57, ctrl.fd, 0, 0, 0, 0, 0);
    vec = (struct iov){&byte, 1};
    ctrl = (struct control){0};
    CHECK(call(212, inner[0], P(&msg), 0x40000000, 0, 0, 0) == 1 &&
          byte == 'b' && ctrl.len == 20 && !msg.flags &&
          call(25, ctrl.fd, 1, 0, 0, 0, 0) == 1 &&
          call(63, inner[0], P(&byte), 1, 0, 0, 0) == 1 && byte == 'c',
          "stream bytes, descriptor count or CLOEXEC changed");
    i64 alias = call(222, 0, 8, 1, 1, ctrl.fd, 0);
    *(volatile int *)map = 83;
    CHECK(alias > 0 && *(volatile int *)alias == 83, "forward lost backing");
}

/* A full Unix stream must not turn a one-byte descriptor transfer into
 * a permanent error. The receiver must get the right exactly once. */
static void check_backpressure(void) {
    int pair[2];
    CHECK(call(199, 1, 1 | 0x800, 0, P(pair), 0, 0) == 0, "create nonblocking pair");
    static char fill[8192];
    i64 queued = 0, n;
    while ((n = call(64, pair[0], P(fill), sizeof(fill), 0, 0, 0)) > 0)
        queued += n;
    CHECK(queued > 0 && n == -11, "fill stream");
    i64 map;
    int ro = (int)create_shared(8, &map);
    char byte = 'q';
    struct iov vec = {&byte, 1};
    struct control ctrl = {20, 1, 1, ro, 0};
    struct message msg = {0, 0, 0, &vec, 1, &ctrl, sizeof(ctrl), 0, 0};
    i64 result = call(211, pair[0], P(&msg), 0, 0, 0, 0);
    CHECK(result != -90, "stream pressure reported EMSGSIZE");
    CHECK(result == -11, "full stream did not report EAGAIN");
    while (queued > 0) {
        n = call(63, pair[1], P(fill), sizeof(fill), 0, 0, 0);
        CHECK(n > 0 && n <= queued, "drain stream");
        queued -= n;
    }
    CHECK(call(211, pair[0], P(&msg), 0, 0, 0, 0) == 1, "retry after drain");
    call(57, ro, 0, 0, 0, 0, 0);
    byte = 0;
    ctrl = (struct control){0};
    CHECK(call(212, pair[1], P(&msg), 0, 0, 0, 0) == 1 &&
          byte == 'q' && ctrl.len == 20 && !msg.flags, "missing stream right");
    i64 alias = call(222, 0, 8, 1, 1, ctrl.fd, 0);
    *(volatile int *)map = 67;
    CHECK(alias > 0 && *(volatile int *)alias == 67 &&
          call(63, pair[1], P(&byte), 1, 0, 0, 0) == -11,
          "retry changed or duplicated stream data");
}

void _start(void);
void _start(void) {
    check_rights(5); /* SOCK_SEQPACKET */
    check_rights(1); /* SOCK_STREAM */
    check_forward();
    check_backpressure();
    const char result[] = "unlinked readonly shared backing, fork and SCM_RIGHTS passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
