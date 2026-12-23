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
struct address { unsigned short family, pad; unsigned int pid, groups; };
struct header { unsigned int length; unsigned short type, flags;
                unsigned int sequence, pid; };
struct iov { i64 base, length; };
struct message { i64 name; unsigned int namelen, pad; i64 iov, iovlen,
                 control, controllen; int flags, pad1; };
static unsigned int port(i64 fd) {
    struct address address = {0};
    unsigned int length = sizeof(address);
    CHECK(call(204, fd, P(&address), P(&length), 0, 0, 0) == 0 &&
          length == sizeof(address) && address.family == 16, "netlink getsockname");
    return address.pid;
}
static void request(i64 fd, unsigned short type, unsigned int seq) {
    struct { struct header header; unsigned int family; } query = {
        .header = {20, type, 0x301, seq, 0}};
    struct address kernel = {.family = 16};
    CHECK(call(206, fd, P(&query), sizeof(query), 0, P(&kernel), sizeof(kernel)) ==
          sizeof(query), "netlink sendto dump");
}
static void drain(i64 fd, unsigned int seq, unsigned int pid,
                      unsigned short expected) {
    int found = 0;
    for (int packets = 0; packets < 512; packets++) {
        unsigned char small = 0;
        struct iov peek = {P(&small), 1};
        struct message msg = {.iov = P(&peek), .iovlen = 1};
        i64 size = call(212, fd, P(&msg), 0x22, 0, 0, 0);
        CHECK(size >= 20 && (msg.flags & 0x20), "netlink peek/trunc size");
        unsigned char data[2048];
        struct iov buffers[2] = {{P(data), 8}, {P(data + 8), sizeof(data) - 8}};
        struct address source = {0};
        msg = (struct message){.name = P(&source), .namelen = sizeof(source),
                               .iov = P(buffers), .iovlen = 2, .controllen = 0};
        CHECK(call(212, fd, P(&msg), 0, 0, 0, 0) == size &&
              msg.namelen == sizeof(source) && source.family == 16 &&
              source.pid == 0 && source.groups == 0 && msg.flags == 0,
              "netlink scatter/source");
        struct header *header = (struct header *)data;
        CHECK(header->length == size && header->sequence == seq &&
              header->pid == pid, "netlink sequence/port");
        if (header->type == 3) { CHECK(found, "empty netlink dump"); return; }
        CHECK(header->type == expected, "unexpected netlink reply");
        found++;
    }
    CHECK(0, "netlink dump missing done");
}
static int number(const char *text) {
    int value = 0;
    while (*text) value = value * 10 + *text++ - '0';
    return value;
}
static void decimal(char *text, unsigned int value) {
    char backwards[16]; int count = 0;
    do { backwards[count++] = (char)('0' + value % 10); value /= 10; } while (value);
    for (int i = 0; i < count; i++) text[i] = backwards[count - 1 - i];
    text[count] = 0;
}
static void subscriptions(void) {
    unsigned int pid = (unsigned int)call(172, 0, 0, 0, 0, 0, 0);
    i64 monitor = call(198, 16, 3, 0, 0, 0, 0);
    i64 collision = call(198, 16, 3, 0, 0, 0, 0);
    CHECK(monitor >= 0 && collision >= 0, "netlink subscription sockets");
    struct address address = {.family = 16, .pid = pid, .groups = 0x113};
    CHECK(call(200, monitor, P(&address), sizeof(address), 0, 0, 0) == 0,
          "netlink current pid/group binding");
    struct address actual = {0}; unsigned int length = sizeof(actual);
    CHECK(call(204, monitor, P(&actual), P(&length), 0, 0, 0) == 0 &&
          actual.pid == pid && actual.groups == 0x113,
          "netlink subscription metadata");
    CHECK(call(200, collision, P(&address), sizeof(address), 0, 0, 0) == -98,
          "netlink duplicate port accepted");
    address.pid = 0x7fffffffu;
    CHECK(call(200, collision, P(&address), sizeof(address), 0, 0, 0) == -95,
          "netlink foreign port accepted");
    address.pid = pid;
    int ready[2], release[2];
    CHECK(call(59, P(ready), 0, 0, 0, 0, 0) == 0 &&
          call(59, P(release), 0, 0, 0, 0, 0) == 0, "netlink guard test pipes");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "netlink subscriber fork");
    unsigned char byte = 1;
    if (!child) {
        CHECK(port(monitor) == pid, "fork lost subscribed port");
        i64 own = call(198, 16, 3, 0, 0, 0, 0);
        struct address own_address = {.family = 16, .groups = 0x113,
            .pid = (unsigned int)call(172, 0, 0, 0, 0, 0, 0)};
        CHECK(own >= 0 && call(200, own, P(&own_address), sizeof(own_address),
              0, 0, 0) == 0, "child current pid binding");
        call(57, own, 0, 0, 0, 0, 0);
        CHECK(call(64, ready[1], P(&byte), 1, 0, 0, 0) == 1 &&
              call(63, release[0], P(&byte), 1, 0, 0, 0) == 1,
              "netlink child guard handshake");
        call(94, 0, 0, 0, 0, 0, 0); __builtin_unreachable();
    }
    CHECK(call(63, ready[0], P(&byte), 1, 0, 0, 0) == 1,
          "netlink parent guard handshake");
    call(57, monitor, 0, 0, 0, 0, 0);
    CHECK(call(200, collision, P(&address), sizeof(address), 0, 0, 0) == -98,
          "parent reused port still held by child");
    CHECK(call(64, release[1], P(&byte), 1, 0, 0, 0) == 1,
          "release netlink child guard");
    int status = -1;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 0,
          "netlink subscriber child failed");
    CHECK(call(200, collision, P(&address), sizeof(address), 0, 0, 0) == 0,
          "netlink port not released after last owner");
    call(57, collision, 0, 0, 0, 0, 0);
    for (int i = 0; i < 2; i++) {
        call(57, ready[i], 0, 0, 0, 0, 0);
        call(57, release[i], 0, 0, 0, 0, 0);
    }
}
void test_main(i64 *sp);
void _start(void);
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nbl test_main\nbrk #0\n");
void test_main(i64 *sp) {
    if (sp[0] > 1) {
        char **args = (char **)(sp + 1);
        i64 fd = number(args[1]), cloexec = number(args[3]);
        CHECK(port(fd) == (unsigned int)number(args[2]), "exec lost netlink port");
        unsigned int length = 12; struct address address;
        CHECK(call(204, cloexec, P(&address), P(&length), 0, 0, 0) == -9,
              "netlink CLOEXEC not closed");
        request(fd, 22, 44);
        call(94, 42, 0, 0, 0, 0, 0); __builtin_unreachable();
    }
    subscriptions();
    CHECK(call(198, 16, 3, 15, 0, 0, 0) == -93, "unsupported netlink protocol");
    i64 fd = call(198, 16, 3, 0, 0, 0, 0);
    CHECK(fd >= 0, "netlink socket");
    struct address address = {.family = 16, .groups = 0x80000000u};
    CHECK(call(200, fd, P(&address), sizeof(address), 0, 0, 0) == -95,
          "unsupported netlink multicast accepted");
    address.groups = 0;
    CHECK(call(200, fd, P(&address), sizeof(address), 0, 0, 0) == 0,
          "netlink bind");
    unsigned int pid = port(fd);
    CHECK(pid, "netlink autobind missing");
    int kind = 0; unsigned int length = 4;
    CHECK(call(209, fd, 1, 3, P(&kind), P(&length), 0) == 0 && kind == 3,
          "netlink socket type");
    i64 alias = call(23, fd, 0, 0, 0, 0, 0);
    CHECK(alias >= 0 && port(alias) == pid, "netlink dup metadata");
    request(fd, 18, 33);
    struct { int fd; short events, revents; } pollfd = {(int)alias, 1, 0};
    struct { i64 sec, nsec; } timeout = {0};
    CHECK(call(73, P(&pollfd), 1, P(&timeout), 0, 0, 0) == 1 &&
          (pollfd.revents & 1), "netlink poll readiness");
    CHECK(call(57, fd, 0, 0, 0, 0, 0) == 0, "close original netlink fd");
    drain(alias, 33, pid, 16);
    i64 cloexec = call(198, 16, 0x80003, 0, 0, 0, 0);
    CHECK(cloexec >= 0, "netlink cloexec socket");
    i64 child = call(220, 17, 0, 0, 0, 0, 0);
    CHECK(child >= 0, "netlink fork");
    if (!child) {
        CHECK(port(alias) == pid, "fork lost netlink port");
        char fd_arg[16], pid_arg[16], cloexec_arg[16];
        decimal(fd_arg, (unsigned int)alias); decimal(pid_arg, pid);
        decimal(cloexec_arg, (unsigned int)cloexec);
        char *args[] = {"/test/test-netlink", fd_arg, pid_arg, cloexec_arg, 0};
        call(221, P(args[0]), P(args), 0, 0, 0, 0);
        CHECK(0, "netlink exec failed");
    }
    int status = 0;
    CHECK(call(260, child, P(&status), 0, 0, 0, 0) == child && status == 42 * 256,
          "netlink fork/exec child failed");
    drain(alias, 44, pid, 20);
    struct { struct header header; unsigned int family; } query = {
        .header = {20, 18, 0x301, 55, 0}};
    struct iov request_iovs[2] = {{P(&query), 8}, {P((char *)&query + 8), 12}};
    CHECK(call(66, alias, P(request_iovs), 2, 0, 0, 0) == 20,
          "netlink writev split one request");
    unsigned char reply[2048];
    struct iov reply_iovs[2] = {{P(reply), 8}, {P(reply + 8), sizeof(reply) - 8}};
    CHECK(call(65, alias, P(reply_iovs), 2, 0, 0, 0) >= 32 &&
          ((struct header *)reply)->type == 16 &&
          ((struct header *)reply)->sequence == 55, "netlink readv split one packet");
    drain(alias, 55, pid, 16);
    request(alias, 20, 66);
    CHECK(call(207, alias, P(reply), sizeof(reply), 0, 0, 0) == 36 &&
          ((struct header *)reply)->type == 2 && *(int *)(reply + 16) == -1,
          "netlink route/address write not denied");
    query.header.length = 8;
    CHECK(call(64, alias, P(&query), sizeof(query), 0, 0, 0) == -22,
          "malformed netlink request accepted");
    unsigned char byte;
    CHECK(call(207, alias, P(&byte), 1, 0x40, 0, 0) == -11,
          "netlink nonblocking empty receive");
    call(57, alias, 0, 0, 0, 0, 0); call(57, cloexec, 0, 0, 0, 0, 0);
    struct { i64 current, maximum; } limit = {128, 128};
    CHECK(call(261, 0, 7, P(&limit), 0, 0, 0) == 0, "set fd pressure limit");
    for (int i = 0; i < 512; i++) {
        i64 socket = call(198, 16, 3, 0, 0, 0, 0);
        CHECK(socket >= 0, "netlink handle leak under fd pressure");
        call(57, socket, 0, 0, 0, 0, 0);
    }
    const char result[] = "netlink subscriptions, port lifetime, dumps, dup/fork/exec and cleanup passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0); __builtin_unreachable();
}
