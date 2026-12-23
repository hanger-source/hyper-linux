/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
typedef long i64;
static i64 call(i64 n, i64 a, i64 b, i64 c) {
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2)
                     : "memory", "cc");
    return x0;
}
void test_main(i64 *sp);
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nbl test_main\nbrk #0\n");
void test_main(i64 *sp) {
    if (sp[0] == 1) {
        char *const args[] = {"self", "reexecuted", 0};
        call(221, (i64)"/proc/self/exe", (i64)args, 0);
        call(94, 1, 0, 0);
    }
    char **argv = (char **)(sp + 1);
    int ok = sp[0] == 2 && argv[1][0] == 'r' && argv[1][1] == 'e';
    if (ok) {
        static const char message[] = "rooted proc self exec passed\n";
        call(64, 1, (i64)message, sizeof(message) - 1);
    }
    call(94, ok ? 0 : 2, 0, 0);
    __builtin_unreachable();
}
