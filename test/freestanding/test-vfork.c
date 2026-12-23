/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Check posix_spawn-style clone: shared writes, parent suspension, child stack,
 * exec address-space separation and wakeup before the new program exits. */
typedef long i64;
static char stack[32768] __attribute__((aligned(16)));
static volatile int marker, child_error;
static volatile int snapshot_marker __attribute__((aligned(16384)));
static const char executable[] = "/test/test-vfork";
static char *const args[] = { (char *)executable, "after-exec", 0 };
struct timespec { i64 sec, nsec; };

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

i64 spawn_child(void *sp, i64 mode);
void vfork_child(i64 mode);
void test_main(i64 *initial_sp);
void _start(void);
__asm__(
    ".text\n"
    ".global _start\n"
    "_start:\n"
    "mov x0, sp\n"
    "bl test_main\n"
    "brk #0\n"
    ".global spawn_child\n"
    "spawn_child:\n"
    "str x1, [x0, #-16]!\n"
    "mov x1, x0\n"
    "mov x0, #0x4111\n"
    "mov x2, xzr\n"
    "mov x3, xzr\n"
    "mov x4, xzr\n"
    "mov x8, #220\n"
    "svc #0\n"
    "cbnz x0, 1f\n"
    "ldr x0, [sp], #16\n"
    "bl vfork_child\n"
    "brk #0\n"
    "1: ret\n"
);

void vfork_child(i64 mode) {
    struct timespec pause = {0, 40000000};
    call(101, PTR(&pause), 0, 0, 0, 0, 0);
    marker = 42;
    if (mode == 0) {
        child_error = (int)-call(221, PTR("/does-not-exist"), PTR(args), 0, 0, 0, 0);
        call(93, 3, 0, 0, 0, 0, 0);
    } else {
        child_error = (int)-call(221, PTR(executable), PTR(args), 0, 0, 0, 0);
        call(93, 99, 0, 0, 0, 0, 0);
    }
    __builtin_unreachable();
}

void test_main(i64 *initial_sp) {
    if (initial_sp[0] > 1) {
        CHECK(marker == 0, "exec retained old data");
        int nested_status = 0;
        i64 nested = spawn_child(stack + sizeof(stack), 0);
        CHECK(nested > 0, "vfork after exec failed");
        CHECK(marker == 42 && child_error == 2, "nested vfork state wrong");
        CHECK(call(260, nested, PTR(&nested_status), 0, 0, 0, 0) == nested &&
              nested_status == (3 << 8), "nested vfork wait failed");
        marker = 99;
        struct timespec pause = {0, 800000000};
        call(101, PTR(&pause), 0, 0, 0, 0, 0);
        call(93, 7, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    for (int mode = 0; mode < 2; mode++) {
        marker = child_error = 0;
        i64 pid = spawn_child(stack + sizeof(stack), mode);
        CHECK(pid > 0, "vfork clone failed");
        CHECK(marker == 42, "parent resumed early or memory not shared");
        CHECK(child_error == (mode == 0 ? 2 : 0), "exec error not shared");
        int status = 0;
        if (mode != 0) {
            CHECK(call(260, pid, PTR(&status), 1, 0, 0, 0) == 0,
                  "parent waited for new program exit");
        }
        CHECK(call(260, pid, PTR(&status), 0, 0, 0, 0) == pid,
              "wait4 failed");
        CHECK(status == ((mode == 0 ? 3 : 7) << 8), "child status wrong");
        CHECK(marker == 42, "new executable overwrote parent memory");
    }
    int pipefd[2];
    CHECK(call(59, PTR(pipefd), 0, 0, 0, 0, 0) == 0, "snapshot pipe failed");
    snapshot_marker = 7;
    i64 ordinary = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(ordinary >= 0, "ordinary fork failed");
    if (ordinary == 0) {
        char token;
        CHECK(call(63, pipefd[0], PTR(&token), 1, 0, 0, 0) == 1,
              "snapshot child read failed");
        CHECK(snapshot_marker == 7, "fork observed parent's later write");
        snapshot_marker = 11;
        call(57, pipefd[0], 0, 0, 0, 0, 0);
        call(57, pipefd[1], 0, 0, 0, 0, 0);
        marker = child_error = 0;
        i64 nested = spawn_child(stack + sizeof(stack), 0);
        CHECK(nested > 0, "vfork directly after fork failed");
        CHECK(marker == 42 && child_error == 2, "fork vfork state wrong");
        int nested_status = 0;
        CHECK(call(260, nested, PTR(&nested_status), 0, 0, 0, 0) == nested &&
              nested_status == (3 << 8), "fork vfork wait failed");
        call(221, PTR(executable), PTR(args), 0, 0, 0, 0);
        call(93, 99, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    snapshot_marker = 9;
    CHECK(call(64, pipefd[1], PTR("x"), 1, 0, 0, 0) == 1,
          "snapshot parent write failed");
    call(57, pipefd[0], 0, 0, 0, 0, 0);
    call(57, pipefd[1], 0, 0, 0, 0, 0);
    int ordinary_status = 0;
    CHECK(call(260, ordinary, PTR(&ordinary_status), 0, 0, 0, 0) == ordinary &&
          ordinary_status == (7 << 8), "fork exec nested vfork failed");
    CHECK(snapshot_marker == 9, "fork child overwrote parent's data");
    const char result[] = "vfork shared memory, exec and wait passed\n";
    call(64, 1, PTR(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
