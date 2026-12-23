/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
typedef long i64;
typedef unsigned long u64;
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
static char entries[4096];
static unsigned char statbuf[256];
static void own_proc_path(char *path, const char *suffix) {
    const char prefix[] = "/proc/";
    int pos = 0;
    while (prefix[pos]) { path[pos] = prefix[pos]; pos++; }
    u64 pid = call(172, 0, 0, 0, 0, 0, 0);
    char digits[20];
    int count = 0;
    do { digits[count++] = '0' + pid % 10; pid /= 10; } while (pid);
    while (count) path[pos++] = digits[--count];
    while (*suffix) path[pos++] = *suffix++;
    path[pos] = 0;
}
static void check_own_proc(void) {
    char path[64], exe[256], self_exe[256];
    own_proc_path(path, "/status");
    i64 fd = call(56, -100, P(path), 0, 0, 0, 0);
    CHECK(fd >= 0 && call(63, fd, P(entries), sizeof(entries), 0, 0, 0) > 0,
          "numeric own pid status unreadable");
    call(57, fd, 0, 0, 0, 0, 0);
    CHECK(call(79, -100, P(path), P(statbuf), 0, 0, 0) == 0,
          "numeric own pid stat failed");
    own_proc_path(path, "/exe");
    i64 n = call(78, -100, P(path), P(exe), sizeof(exe), 0, 0);
    i64 self_n = call(78, -100, P("/proc/self/exe"), P(self_exe),
                      sizeof(self_exe), 0, 0);
    CHECK(n > 0 && n == self_n, "numeric own pid exe readlink failed");
    for (i64 i = 0; i < n; i++)
        CHECK(exe[i] == self_exe[i], "numeric own pid exe differs");
    CHECK(call(56, -100, P("/proc/999999/status"), 0, 0, 0, 0) == -2,
          "foreign pid incorrectly aliased to self");
}
void _start(void);
void _start(void) {
    i64 original_pid = call(172, 0, 0, 0, 0, 0, 0);
    check_own_proc();
    CHECK(call(220, 0x10000011, 0, 0, 0, 0, 0) == -1,
          "unimplemented namespace was accepted");
    i64 root = call(56, -100, P("/proc/"), 0x84000, 0, 0, 0);
    CHECK(root >= 0, "open proc root failed");
    CHECK(call(80, root, P(statbuf), 0, 0, 0, 0) == 0 &&
          (*(unsigned int *)(statbuf + 16) & 0170000) == 0040000 &&
          call(25, root, 3, 0, 0, 0, 0) == 0x4000 &&
          call(25, root, 1, 0, 0, 0, 0) == 1,
          "fdopendir fstat/F_GETFL contract failed");
    CHECK(call(79, root, P("self/task/"), P(statbuf), 0, 0, 0) == 0 &&
          *(unsigned int *)(statbuf + 20) == 3,
          "proc task link count did not report the actual thread group");
    i64 task = call(56, root, P("self/task/"), 0x84000, 0, 0, 0);
    CHECK(task >= 0 && call(61, task, P(entries), sizeof(entries), 0, 0, 0) > 48,
          "proc task enumeration failed");
    i64 fd = call(56, root, P("self/fd/"), 0x84000, 0, 0, 0);
    CHECK(fd >= 0, "relative open proc fd failed");
    i64 high = call(25, root, 0, 500, 0, 0, 0);
    CHECK(high == 500, "duplicate virtual dir at high fd failed");
    CHECK(call(79, fd, P("500"), P(statbuf), 0, 0, 0) == 0 &&
          (*(unsigned int *)(statbuf + 16) & 0170000) == 0040000,
          "relative fstatat did not follow guest fd");
    CHECK(call(79, fd, P("501"), P(statbuf), 0, 0, 0) < 0,
          "closed guest fd was exposed");
    int found = 0;
    i64 n;
    while ((n = call(61, fd, P(entries), sizeof(entries), 0, 0, 0)) > 0) {
        for (i64 p = 0; p < n;) {
            unsigned short size = *(unsigned short *)(entries + p + 16);
            CHECK(size >= 24 && p + size <= n, "invalid dirent");
            char *name = entries + p + 19;
            if (name[0] == '5' && name[1] == '0' && name[2] == '0' &&
                name[3] == 0) {
                CHECK(entries[p + 18] == 10, "guest fd is not a symlink");
                found = 1;
            }
            p += size;
        }
    }
    CHECK(n == 0 && found, "proc fd enumeration missed high guest fd");
    CHECK(call(62, fd, 0, 0, 0, 0, 0) == 0, "rewind proc dir failed");
    i64 alias = call(24, fd, 0, 0, 0, 0, 0);
    CHECK(alias >= 0, "dup proc dir failed");
    CHECK(call(25, alias, 4, 0x80801, 0, 0, 0) == 0 &&
          call(25, fd, 3, 0, 0, 0, 0) == 0x4800 &&
          call(25, alias, 1, 0, 0, 0, 0) == 0,
          "directory status flags not shared or access/CLOEXEC mutated");
    CHECK(call(61, alias, P(entries), 24, 0, 0, 0) == 24,
          "read one directory entry failed");
    CHECK(call(62, fd, 0, 1, 0, 0, 0) == 1, "dup cursor not shared");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "fork with proc dir failed");
    if (child == 0) {
        check_own_proc();
        i64 child_pid = call(172, 0, 0, 0, 0, 0, 0);
        i64 grandchild = call(220, 17, 0, 0, 0, 0, 0);
        CHECK(grandchild >= 0, "nested fork failed");
        if (grandchild == 0) {
            i64 pid = call(172, 0, 0, 0, 0, 0, 0);
            CHECK(pid != child_pid && pid != original_pid &&
                  call(173, 0, 0, 0, 0, 0, 0) == child_pid,
                  "nested fork reused a live PID");
            check_own_proc();
            call(93, 0, 0, 0, 0, 0, 0);
            __builtin_unreachable();
        }
        int nested_status = 0;
        CHECK(call(260, grandchild, P(&nested_status), 0, 0, 0, 0) == grandchild &&
              nested_status == 0, "nested PID identity child failed");
        CHECK(call(25, fd, 3, 0, 0, 0, 0) == 0x4800 &&
              call(25, alias, 4, 0, 0, 0, 0) == 0,
              "fork lost directory status flags");
        CHECK(call(61, fd, P(entries), 24, 0, 0, 0) == 24 &&
              entries[19] == '.' && entries[20] == '.',
              "inherited proc directory cursor wrong");
        call(93, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int status = 0;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0,
          "proc directory child failed");
    CHECK(call(62, fd, 0, 1, 0, 0, 0) == 2, "fork cursor not shared");
    CHECK(call(25, fd, 3, 0, 0, 0, 0) == 0x4000,
          "fork directory status changes not shared");
    CHECK(call(24, root, 0, 0, 0, 0, 0) >= 0, "parent directory lost");
    const char result[] = "proc directories, guest fd view and fork cursor passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
