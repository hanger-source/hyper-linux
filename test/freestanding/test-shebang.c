/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Exercise rooted script paths and argv preservation without a guest libc. */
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
static int equal(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static void finish(int code, const char *message, i64 size) {
    call(64, code ? 2 : 1, (i64)message, size);
    call(94, code, 0, 0);
    __builtin_unreachable();
}
void test_main(i64 *sp);
void _start(void);
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nbl test_main\nbrk #0\n");
void test_main(i64 *sp) {
    char **argv = (char **)(sp + 1);
    if (sp[0] == 1) {
        char *const args[] = {"discarded argv zero", "alpha",
                             "argument with spaces", "", 0};
        call(221, (i64)"/test/shebang-script", (i64)args, 0);
    } else if (sp[0] == 6 &&
               equal(argv[0], "/test/test-shebang") &&
               equal(argv[1], "--interpreter") &&
               equal(argv[2], "/test/shebang-script") &&
               equal(argv[3], "alpha") &&
               equal(argv[4], "argument with spaces") &&
               equal(argv[5], "")) {
        static const char ok[] = "rooted shebang path and argv passed\n";
        finish(0, ok, sizeof(ok) - 1);
    }
    static const char error[] = "shebang exec or argv failed\n";
    finish(1, error, sizeof(error) - 1);
}
