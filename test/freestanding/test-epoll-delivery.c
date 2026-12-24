/* Modified by hanger-source on 2026-12-24 for Linux App on HL.
 * SPDX-License-Identifier: Apache-2.0
 * Build as for test-mmap-replace.c. Exercise actual arm64 guest descriptors.
 */
typedef long i64;
typedef unsigned u32;
typedef struct { u32 events, pad; i64 data; } event_t;
enum { IN = 1, OUT = 4, ADD = 1, MOD = 3, ONESHOT = 1u << 30 };
#define EDGE (1u << 31)
#define PTR(p) ((i64)(p))

static i64 call(i64 nr, i64 a, i64 b, i64 c, i64 d, i64 e) {
    register i64 x8 __asm__("x8") = nr;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    __asm__ volatile("svc #0" : "+r"(x0), "+r"(x8) : "r"(x1), "r"(x2),
                     "r"(x3), "r"(x4) : "memory", "cc");
    return x0;
}

#define CHECK(c, text) do { if (!(c)) { \
    call(64, 2, PTR(text "\n"), sizeof(text "\n") - 1, 0, 0); \
    call(94, 99, 0, 0, 0, 0); __builtin_unreachable(); \
} } while (0)

static void close_fd(i64 fd) { CHECK(call(57, fd, 0, 0, 0, 0) == 0, "close"); }
static i64 queue(void) {
    i64 q = call(20, 0, 0, 0, 0, 0);
    CHECK(q >= 0, "epoll_create1");
    return q;
}
static void send_byte(int fd) {
    CHECK(call(64, fd, PTR("x"), 1, 0, 0) == 1, "write");
}
static void watch(i64 q, int op, int fd, u32 events, i64 data) {
    event_t ev = {events, 0, data};
    CHECK(call(21, q, op, fd, PTR(&ev), 0) == 0, "epoll_ctl on live descriptor");
}
static i64 next(i64 q, event_t *out) {
    return call(22, q, PTR(out), 1, 20, 0);
}

/* All the edges precede the first wait. No later write can rescue an
 * event consumed by kqueue but omitted from a full guest result array. */
static void burst(u32 mode) {
    enum { N = 12 };
    int p[N][2];
    i64 q = queue();
    for (int i = 0; i < N; i++) {
        CHECK(call(59, PTR(p[i]), 0, 0, 0, 0) == 0, "pipe2");
        watch(q, ADD, p[i][0], IN | mode, i);
        send_byte(p[i][1]);
    }
    u32 seen = 0;
    for (int i = 0; i < N; i++) {
        event_t ev;
        CHECK(next(q, &ev) == 1, "missing notification in burst");
        CHECK(ev.events == IN && ev.data >= 0 && ev.data < N, "wrong ready pipe");
        CHECK(!(seen & (1u << ev.data)), "duplicate notification");
        seen |= 1u << ev.data;
    }
    close_fd(q);
    for (int i = 0; i < N; i++) {
        close_fd(p[i][0]);
        close_fd(p[i][1]);
    }
}

/* A stale registration must not follow its old number into a new pipe
 * or appear in the child's reconstructed interest list. */
static void reuse(void) {
    i64 q = queue();
    int p[2];
    CHECK(call(59, PTR(p), 0, 0, 0, 0) == 0, "pipe2");
    int old = p[0];
    watch(q, ADD, old, IN, 88);
    send_byte(p[1]);
    close_fd(old);
    close_fd(p[1]);
    CHECK(call(59, PTR(p), 0, 0, 0, 0) == 0 && p[0] == old, "fd reuse");
    send_byte(p[1]);
    i64 pid = call(220, 17, 0, 0, 0, 0);
    CHECK(pid >= 0, "fork");
    event_t out;
    if (pid == 0) {
        CHECK(next(q, &out) == 0, "fork resurrected closed watch");
        call(94, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int status = -1;
    CHECK(call(260, pid, PTR(&status), 0, 0, 0) == pid && !status, "child failed");
    watch(q, ADD, p[0], IN, 89);
    CHECK(next(q, &out) == 1 && out.data == 89, "replacement lost");
    close_fd(q);
    close_fd(p[0]);
    close_fd(p[1]);
}

static void duplex(void) {
    int pair[2];
    i64 q = queue();
    CHECK(call(199, 1, 1, 0, PTR(pair), 0) == 0, "socketpair");
    watch(q, ADD, pair[0], IN | OUT | ONESHOT, 700);
    send_byte(pair[1]);
    event_t out;
    CHECK(next(q, &out) == 1 && out.events == (IN | OUT) && out.data == 700,
          "only half of a duplex notification");
    CHECK(next(q, &out) == 0, "oneshot fired twice");
    watch(q, MOD, pair[0], IN | ONESHOT, 701);
    CHECK(next(q, &out) == 1 && out.events == IN && out.data == 701, "rearm");
    close_fd(q);
    close_fd(pair[0]);
    close_fd(pair[1]);
}

void _start(void);
void _start(void) {
    burst(EDGE);
    burst(ONESHOT);
    duplex();
    reuse();
    call(94, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
