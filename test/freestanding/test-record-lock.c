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
struct lock { short type, whence; int pad; i64 start, len; int pid, pad2; };
static i64 lock(i64 fd, int cmd, int type) {
    struct lock l = {type, 0, 0, 7, 11, 0, 0};
    return call(25, fd, cmd, P(&l), 0, 0, 0);
}
static void byte(i64 fd, int write) {
    char b = 1;
    CHECK(call(write ? 64 : 63, fd, P(&b), 1, 0, 0, 0) == 1,
          "pipe synchronization failed");
}
void _start(void);
void _start(void) {
    i64 fd = call(56, -100, P("/data/record-lock"), 0xc2, 0600, 0, 0);
    CHECK(fd >= 0, "file open failed");
    int to_parent[2], to_child[2];
    CHECK(call(59, P(to_parent), 0, 0, 0, 0, 0) == 0 &&
          call(59, P(to_child), 0, 0, 0, 0, 0) == 0, "pipe failed");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork failed");
    if (!child) {
        call(57, to_parent[0], 0, 0, 0, 0, 0);
        call(57, to_child[1], 0, 0, 0, 0, 0);
        byte(to_child[0], 0);
        struct lock query = {0, 0, 0, 7, 11, 0, 0};
        CHECK(call(25, fd, 5, P(&query), 0, 0, 0) == 0 && query.type == 2,
              "compatible read lock reported conflict");
        query.type = 1;
        CHECK(call(25, fd, 5, P(&query), 0, 0, 0) == 0 &&
              query.type == 0 && query.start == 7 && query.len == 11,
              "read conflict not translated");
        CHECK(lock(fd, 6, 0) == 0 && lock(fd, 6, 2) == 0,
              "child read lock or unlock failed");
        CHECK(lock(fd, 6, 1) == -11, "write lock ignored parent read lock");
        byte(to_parent[1], 1);
        byte(to_child[0], 0);
        CHECK(lock(fd, 7, 1) == 0, "write lock after unlock failed");
        byte(to_parent[1], 1);
        byte(to_child[0], 0);
        CHECK(lock(fd, 6, 2) == 0 && lock(fd, 6, 3) == -22,
              "unlock or invalid type failed");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    call(57, to_parent[1], 0, 0, 0, 0, 0);
    call(57, to_child[0], 0, 0, 0, 0, 0);
    CHECK(lock(fd, 6, 0) == 0, "read lock failed");
    byte(to_child[1], 1);
    byte(to_parent[0], 0);
    CHECK(lock(fd, 6, 2) == 0, "parent unlock failed");
    byte(to_child[1], 1);
    byte(to_parent[0], 0);
    struct lock query = {0, 0, 0, 7, 11, 0, 0};
    CHECK(call(25, fd, 5, P(&query), 0, 0, 0) == 0 && query.type == 1 &&
          lock(fd, 6, 0) == -11, "write conflict not translated");
    byte(to_child[1], 1);
    int status = -1;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0,
          "child failed");
    CHECK(call(35, -100, P("/data/record-lock"), 0, 0, 0, 0) == 0,
          "test file unlink failed");
    const char result[] = "record lock types, conflicts and unlock passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
