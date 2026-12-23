/* Modified by hanger-source on 2026-12-23 for Linux App on HL. */
/* Actual Linux aarch64 syscall integration; no cross libc is required.
 * clang --target=aarch64-linux-gnu -O2 -ffreestanding -fno-builtin -c ...
 * ld.lld -m aarch64elf -e _start ...
 * SPDX-License-Identifier: Apache-2.0 */
typedef unsigned long u64;
typedef long i64;
typedef struct { void *base; u64 size; } iov_t;
typedef struct {
    void *name;
    unsigned namelen, pad;
    iov_t *iov;
    u64 iovlen;
    void *control;
    u64 controllen;
    int flags, pad2;
} msg_t;
typedef struct { u64 size; int level, type; int fd, pad; } rights_t;
typedef struct {
    u64 size;
    int level, type, pid;
    unsigned uid, gid, pad;
} cred_t;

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

void _start(void);
void test_main(i64 *initial_sp);
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nbl test_main\nbrk #0\n");

void test_main(i64 *initial_sp) {
    if (initial_sp[0] > 1) {
        int one = 1;
        CHECK(call(208, 100, 1, 16, PTR(&one), 4, 0) == 0,
              "exec shared endpoint option");
        CHECK(call(64, 100, PTR("exec"), 4, 0, 0, 0) == 4,
              "exec inherited seqpacket");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    int pair[2], pipefd[2], type = 0, len = 4;
    char data[16];
    CHECK(call(199, 1, 5 | 0x80000, 0, PTR(pair), 0, 0) == 0, "socketpair");
    CHECK(call(209, pair[0], 1, 3, PTR(&type), PTR(&len), 0) == 0 &&
          type == 5, "SO_TYPE");
    CHECK(call(207, pair[1], PTR(data), sizeof(data), 0x40, 0, 0) == -11,
          "empty nonblocking recv");
    CHECK(call(64, pair[0], PTR("abc"), 3, 0, 0, 0) == 3, "write first");
    CHECK(call(64, pair[0], PTR("defgh"), 5, 0, 0, 0) == 5, "write second");
    CHECK(call(63, pair[1], PTR(data), 1, 0, 0, 0) == 1 && data[0] == 'a',
          "truncate first");
    CHECK(call(63, pair[1], PTR(data), 16, 0, 0, 0) == 5 && data[0] == 'd',
          "preserve second boundary");
    iov_t iov[2] = { { "ab", 2 }, { "cd", 2 } };
    CHECK(call(66, pair[0], PTR(iov), 2, 0, 0, 0) == 4, "writev record");
    iov[0].base = data;
    iov[0].size = 1;
    iov[1].base = data + 1;
    iov[1].size = 15;
    CHECK(call(65, pair[1], PTR(iov), 2, 0, 0, 0) == 4 &&
          data[0] == 'a' && data[3] == 'd', "readv one record");
    CHECK(call(59, PTR(pipefd), 0, 0, 0, 0, 0) == 0, "pipe2");
    rights_t rights = { 20, 1, 1, pipefd[1], 0 };
    iov[0].base = "fd";
    iov[0].size = 2;
    msg_t msg = { 0, 0, 0, iov, 1, &rights, sizeof(rights), 0, 0 };
    CHECK(call(211, pair[0], PTR(&msg), 0, 0, 0, 0) == 2, "sendmsg rights");
    call(57, pipefd[1], 0, 0, 0, 0, 0);
    iov[0].base = data;
    iov[0].size = sizeof(data);
    rights.fd = -1;
    CHECK(call(212, pair[1], PTR(&msg), 0x40000000, 0, 0, 0) == 2,
          "recvmsg rights");
    CHECK(rights.fd >= 0 && call(25, rights.fd, 1, 0, 0, 0, 0) == 1,
          "received fd CLOEXEC");
    CHECK(call(64, rights.fd, PTR("x"), 1, 0, 0, 0) == 1 &&
          call(63, pipefd[0], PTR(data), 1, 0, 0, 0) == 1 && data[0] == 'x',
          "received pipe works");
    call(57, rights.fd, 0, 0, 0, 0, 0);
    call(57, pipefd[0], 0, 0, 0, 0, 0);
    int one = 1, option = 0;
    CHECK(call(208, pair[1], 1, 16, PTR(&one), 4, 0) == 0, "SO_PASSCRED");
    int alias = (int)call(23, pair[1], 0, 0, 0, 0, 0);
    len = 4;
    CHECK(alias >= 0 &&
          call(209, alias, 1, 16, PTR(&option), PTR(&len), 0) == 0 &&
          option == 1, "dup shared SO_PASSCRED");
    call(57, alias, 0, 0, 0, 0, 0);
    int other[2];
    CHECK(call(199, 1, 5, 0, PTR(other), 0, 0) == 0, "second socketpair");
    CHECK(call(208, other[1], 1, 16, PTR(&one), 4, 0) == 0,
          "passed endpoint option");
    rights = (rights_t){ 20, 1, 1, other[1], 0 };
    iov[0].base = "s";
    iov[0].size = 1;
    msg = (msg_t){ 0, 0, 0, iov, 1, &rights, sizeof(rights), 0, 0 };
    CHECK(call(211, pair[0], PTR(&msg), 0, 0, 0, 0) == 1,
          "send seqpacket endpoint");
    struct { cred_t credentials; rights_t rights; } ancillary;
    iov[0].base = data;
    iov[0].size = sizeof(data);
    msg.control = &ancillary;
    msg.controllen = sizeof(ancillary);
    CHECK(call(212, pair[1], PTR(&msg), 0, 0, 0, 0) == 1,
          "recv seqpacket with credentials");
    CHECK(ancillary.credentials.level == 1 &&
          ancillary.credentials.type == 2 && ancillary.credentials.pid == 1 &&
          ancillary.credentials.uid == 1000 && ancillary.credentials.gid == 1000,
          "SCM_CREDENTIALS sender");
    int passed = ancillary.rights.fd;
    option = 0;
    len = 4;
    CHECK(passed >= 0 &&
          call(209, passed, 1, 16, PTR(&option), PTR(&len), 0) == 0 &&
          option == 1, "SCM_RIGHTS retained endpoint state");
    option = 0;
    CHECK(call(208, passed, 1, 16, PTR(&option), 4, 0) == 0,
          "set passed endpoint state");
    len = 4;
    option = 1;
    CHECK(call(209, other[1], 1, 16, PTR(&option), PTR(&len), 0) == 0 &&
          option == 0, "SCM_RIGHTS shared endpoint state");
    call(57, passed, 0, 0, 0, 0, 0);
    call(57, other[0], 0, 0, 0, 0, 0);
    call(57, other[1], 0, 0, 0, 0, 0);

    CHECK(call(24, pair[0], 100, 0, 0, 0, 0) == 100 &&
          call(24, pair[1], 101, 0, 0, 0, 0) == 101, "exec aliases");
    i64 exec_child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(exec_child >= 0, "fork before exec");
    if (!exec_child) {
        const char *args[] = { "/test/test-seqpacket", "exec", 0 };
        call(221, PTR(args[0]), PTR(args), 0, 0, 0, 0);
        CHECK(0, "seqpacket exec failed");
    }
    cred_t credentials;
    msg = (msg_t){ 0, 0, 0, iov, 1, &credentials, sizeof(credentials), 0, 0 };
    CHECK(call(212, pair[1], PTR(&msg), 0, 0, 0, 0) == 4 &&
          data[0] == 'e' && credentials.pid == exec_child &&
          credentials.uid == 1000, "exec record credentials");
    int exec_status = -1;
    CHECK(call(260, exec_child, PTR(&exec_status), 0, 0, 0, 0) == exec_child &&
          exec_status == 0, "exec child status");
    len = 4;
    option = 0;
    CHECK(call(209, pair[0], 1, 16, PTR(&option), PTR(&len), 0) == 0 &&
          option == 1, "fork exec option remains shared");
    call(57, 100, 0, 0, 0, 0, 0);
    call(57, 101, 0, 0, 0, 0, 0);

    CHECK(call(210, pair[0], 0, 0, 0, 0, 0) == 0 &&
          call(210, pair[1], 1, 0, 0, 0, 0) == 0, "half shutdown");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "clone");
    if (!child) {
        call(57, pair[1], 0, 0, 0, 0, 0);
        CHECK(call(64, pair[0], PTR("fork"), 4, 0, 0, 0) == 4,
              "child inherited record fd");
        call(94, 0, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    call(57, pair[0], 0, 0, 0, 0, 0);
    msg = (msg_t){ 0, 0, 0, iov, 1, &credentials, sizeof(credentials), 0, 0 };
    CHECK(call(212, pair[1], PTR(&msg), 0, 0, 0, 0) == 4 &&
          data[0] == 'f' && credentials.pid == child &&
          credentials.gid == 1000, "fork record credentials");
    CHECK(call(63, pair[1], PTR(data), 16, 0, 0, 0) == 0, "fork last-close EOF");
    int status = -1;
    CHECK(call(260, child, PTR(&status), 0, 0, 0, 0) == child && status == 0,
          "child exited");
    call(57, pair[1], 0, 0, 0, 0, 0);
    const char result[] = "seqpacket guest syscalls passed\n";
    call(64, 1, PTR(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
