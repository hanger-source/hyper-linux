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
void _start(void);
void _start(void) {
    i64 fd = call(198, 2, 2, 0, 0, 0, 0);
    CHECK(fd >= 0, "socket failed");
    struct { int length, pad; i64 buffer; } conf = {0, 0, 0};
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == 0 &&
          conf.length >= 40 && conf.length % 40 == 0, "size query failed");
    unsigned char records[40 * 256];
    conf.length = sizeof(records);
    conf.buffer = P(records);
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == 0 &&
          conf.length >= 40 && conf.length % 40 == 0, "address query failed");
    int loopback = 0;
    for (int i = 0; i < conf.length; i += 40) {
        CHECK(records[i] != 0 && records[i + 15] == 0 &&
              records[i + 16] == 2 && records[i + 17] == 0,
              "invalid name or address family");
        if (records[i + 20] == 127 && records[i + 21] == 0 &&
            records[i + 22] == 0 && records[i + 23] == 1) {
            loopback = 1;
            CHECK(call(29, fd, 0x8913, P(records + i), 0, 0, 0) == 0 &&
                  (records[i + 16] & 9) == 9, "loopback flags missing");
            CHECK(call(29, fd, 0x8927, P(records + i), 0, 0, 0) == 0 &&
                  records[i + 16] == 4 && records[i + 17] == 3,
                  "loopback hardware type incorrect");
        }
    }
    CHECK(loopback, "host loopback address missing");
    records[39] = 0x5a;
    conf.length = 39;
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == 0 &&
          conf.length == 0 && records[39] == 0x5a,
          "partial record written");
    conf.length = 40;
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == 0 &&
          conf.length == 40, "one-record buffer failed");
    conf.length = -1;
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == -22,
          "negative length accepted");
    conf.length = 40;
    conf.buffer = -4096;
    CHECK(call(29, fd, 0x8912, P(&conf), 0, 0, 0) == -14,
          "invalid buffer accepted");
    call(57, fd, 0, 0, 0, 0, 0);
    const char result[] = "interface query layouts, sizing and bounds passed\n";
    call(64, 1, P(result), sizeof(result) - 1, 0, 0, 0);
    call(94, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
