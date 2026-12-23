/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Capability queries and drops must never grant host privileges. */
typedef long i64;
typedef unsigned int u32;
struct header { u32 version; int pid; };
struct caps { u32 effective, permitted, inheritable; };
static i64 call3(i64 n, i64 a, i64 b, i64 c) {
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2)
                     : "memory", "cc");
    return x0;
}
#define call(n, a, b) call3(n, a, b, 0)
static void check(int ok, int code) {
    if (!ok) {
        call(94, code, 0);
        __builtin_unreachable();
    }
}
void _start(void) {
    struct header h = {0x20080522, 0};
    struct caps c[2] = {{0}, {0}};
    check(call(91, (i64)&h, (i64)c) == 0, 1);
    c[0].effective = c[0].permitted = c[1].inheritable = 1;
    check(call(91, (i64)&h, (i64)c) == -1, 2);
    check(call(90, (i64)&h, (i64)c) == 0, 3);
    check(!(c[0].effective | c[0].permitted | c[0].inheritable |
            c[1].effective | c[1].permitted | c[1].inheritable), 4);
    h.pid = (int)call(178, 0, 0);
    check(call(91, (i64)&h, (i64)c) == 0, 5);
    h.pid = -1;
    check(call(91, (i64)&h, (i64)c) == -1, 6);
    check(call(90, (i64)&h, (i64)c) == -22, 7);
    h.pid = 0;
    check(call(90, 0, (i64)c) == -14, 8);
    check(call(91, (i64)&h, 0) == -14, 9);
    h.version = 0;
    check(call(90, (i64)&h, 0) == 0 && h.version == 0x20080522, 10);
    h.version = 0;
    check(call(91, (i64)&h, (i64)c) == -22 &&
          h.version == 0x20080522, 11);
    h.version = 0x19980330;
    c[1].effective = 1234;
    check(call(90, (i64)&h, (i64)c) == 0 &&
          c[1].effective == 1234, 12);
    check(call(91, (i64)&h, (i64)c) == 0, 13);
    static const char ok[] = "unprivileged capability query/drop passed\n";
    call3(64, 1, (i64)ok, sizeof(ok) - 1);
    call(94, 0, 0);
    __builtin_unreachable();
}
