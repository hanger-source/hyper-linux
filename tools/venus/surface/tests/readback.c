// SPDX-License-Identifier: MIT
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
typedef void *P;
typedef unsigned U;
#define SYM(lib, ret, name, ...)                                                                             \
    ret (*name)(__VA_ARGS__) = dlsym(lib, #name);                                                            \
    if (!name) {                                                                                             \
        fprintf(stderr, #name " missing\n");                                                                 \
        return 2;                                                                                            \
    }
#define CHECK(expr)                                                                                          \
    if (!(expr)) {                                                                                           \
        fprintf(stderr, "METAL fail " #expr " egl=%x\n", eglGetError());                                     \
        return 4;                                                                                            \
    }

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
static uint64_t ns(int type) {
    struct timespec t;
    if (clock_gettime(type, &t))
        abort();
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}
int main(void) {
    setbuf(stdout, NULL);
    Display *x = XOpenDisplay(NULL);
    if (!x)
        return 1;
    P egl = dlopen("/angle/libEGL.so", RTLD_NOW | RTLD_GLOBAL);
    P gl = dlopen("/angle/libGLESv2.so", RTLD_NOW);
    if (!egl || !gl) {
        fprintf(stderr, "libraries %s\n", dlerror());
        return 2;
    }
    SYM(egl, P, eglGetProcAddress, const char *);
    SYM(egl, U, eglGetError, void);
    SYM(egl, U, eglInitialize, P, int *, int *);
    SYM(egl, U, eglChooseConfig, P, int *, P *, int, int *);
    SYM(egl, P, eglCreateContext, P, P, P, int *);
    SYM(egl, P, eglCreatePbufferSurface, P, P, int *);
    SYM(egl, U, eglMakeCurrent, P, P, P, P);

    SYM(egl, U, eglDestroyContext, P, P);
    SYM(egl, U, eglDestroySurface, P, P);
    SYM(egl, U, eglTerminate, P);
    SYM(gl, const char *, glGetString, U);
    SYM(gl, void, glClearColor, float, float, float, float);
    SYM(gl, void, glEnable, U);
    SYM(gl, void, glDisable, U);
    SYM(gl, void, glScissor, int, int, int, int);
    SYM(gl, void, glClear, U);
    SYM(gl, U, glGetError, void);
    P (*platform)(U, P, const int *) = eglGetProcAddress("eglGetPlatformDisplayEXT");
    CHECK(platform);
    P display = platform(0x3202, x, (int[]){0x3203, 0x3450, 0x348f, 0x31d5, 0x3038});
    CHECK(display);
    CHECK(eglInitialize(display, 0, 0));
    int count = 0;
    P cfg = NULL;
    int options[] = {0x3033, 1, 0x3040, 0x40, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
    CHECK(eglChooseConfig(display, options, &cfg, 1, &count) && count == 1);
    P ctx = eglCreateContext(display, cfg, NULL, (int[]){0x3098, 3, 0x3038});
    CHECK(ctx);

    SYM(gl, void, glReadPixels, int, int, int, int, U, U, P);
    SYM(gl, void, glFinish, void);
    SYM(gl, void, glGenBuffers, int, U *);
    SYM(gl, void, glBindBuffer, U, U);
    SYM(gl, void, glBufferData, U, ptrdiff_t, const void *, U);
    SYM(gl, P, glMapBufferRange, U, ptrdiff_t, ptrdiff_t, U);
    SYM(gl, U, glUnmapBuffer, U);
    SYM(gl, void, glDeleteBuffers, int, const U *);
    SYM(gl, void, glGetIntegerv, U, int *);
    SYM(gl, void, glPixelStorei, U, int);
    SYM(gl, void, glGenRenderbuffers, int, U *);
    SYM(gl, void, glBindRenderbuffer, U, U);
    SYM(gl, void, glRenderbufferStorage, U, U, int, int);
    SYM(gl, void, glGenFramebuffers, int, U *);
    SYM(gl, void, glBindFramebuffer, U, U);
    SYM(gl, void, glFramebufferRenderbuffer, U, U, U, U);
    SYM(gl, U, glCheckFramebufferStatus, U);
    SYM(gl, void, glDeleteRenderbuffers, int, const U *);
    SYM(gl, void, glDeleteFramebuffers, int, const U *);
    enum { W = 820, H = 1478, SZ = W * H * 4, N = 90, PACK = 0x88eb };
    P surface = eglCreatePbufferSurface(display, cfg, (int[]){0x3057, W, 0x3056, H, 0x3038});
    CHECK(surface && eglMakeCurrent(display, surface, surface, ctx));
    int preferred = 0;
    glGetIntegerv(0x8b9b, &preferred);
    printf("METAL OSR backend=%s preferred=%x\n", glGetString(0x1f01), preferred);
    void (*byEGL)(int, int, int, int, U, U, P) = eglGetProcAddress("glReadPixels");
    P original = dlopen("/opt/hl-angle/libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
    CHECK(original);
    __typeof__(glReadPixels) reference = dlsym(original, "glReadPixels");
    CHECK(byEGL == glReadPixels && byEGL != reference && reference);
    typedef void (*Robust)(int, int, int, int, U, U, int, int *, int *, int *, P);
    Robust robust = eglGetProcAddress("glReadPixelsRobustANGLE");
    Robust baseline = dlsym(original, "glReadPixelsRobustANGLE");
    CHECK(robust && baseline && robust != baseline);
    typedef void (*Bounded)(int, int, int, int, U, U, int, P);
    printf("METAL API %s\n", glGetString(0x1f02));
    printf("METAL OSR EGL_same=%d robust=%d\n", byEGL == glReadPixels,
           strstr(glGetString(0x1f03), "GL_ANGLE_robust_client_memory") != NULL);
    enum { CAP = SZ + 65536, FB = 0x8d40, RB = 0x8d41 };
    unsigned char *buf = calloc(CAP, 1), *expected = calloc(CAP, 1);
    CHECK(buf && expected);
    U pbo;
    glGenBuffers(1, &pbo);
    glBindBuffer(PACK, pbo);
    glBufferData(PACK, SZ, NULL, 0x88e1);
    glBindBuffer(PACK, 0);
    CHECK(!glGetError());
    U fb, rb;
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(RB, rb);
    glRenderbufferStorage(RB, 0x8058, W, H);
    glGenFramebuffers(1, &fb);
    for (int round = 0; round < 2; round++) {
        if (round) {
            glBindFramebuffer(FB, fb);
            glFramebufferRenderbuffer(FB, 0x8ce0, RB, rb);
            CHECK(glCheckFramebufferStatus(FB) == 0x8cd5);
        }
        for (int mode = 0; mode <= 6; mode++) {
            int pack = mode >= 5;
            int bgra = !(mode & 1);
            U fmt = bgra ? 0x80e1 : 0x1908;
            if (pack)
                glBindBuffer(PACK, pbo);
            uint64_t cpu = 0, wall = 0;
            for (int i = -5; i < N; i++) {
                if (!i) {
                    wall = ns(CLOCK_MONOTONIC);
                    cpu = ns(CLOCK_PROCESS_CPUTIME_ID);
                }
                int f = i + 15;
                glDisable(0x0c11);
                glClearColor(f / 255.f, 0, 1, 1);
                glClear(0x4000);
                glEnable(0x0c11);
                glScissor(0, 0, 7, 3);
                glClearColor(0, 1, 0, 1);
                glClear(0x4000);
                if (!mode) {
                    glFinish();
                    continue;
                }
                (mode <= 2 ? reference : (round ? byEGL : glReadPixels))(0, 0, W, H, fmt, 0x1401,
                                                                         pack ? NULL : buf);
                if (pack) {
                    void *mapped = glMapBufferRange(PACK, 0, SZ, 1);
                    CHECK(mapped);
                    memcpy(buf, mapped, SZ);
                    CHECK(glUnmapBuffer(PACK));
                }
                unsigned char *a = buf;
                if (a[0] || a[1] != 255 || a[2] || a[3] != 255 || a[SZ - 4 + (bgra ? 2 : 0)] != f ||
                    a[SZ - 4 + (bgra ? 0 : 2)] != 255 || a[SZ - 3] != 0 || a[SZ - 1] != 255) {
                    printf("METAL wrong color mode=%d frame=%d error=%x\n", mode, i, glGetError());
                    return 6;
                }
            }
            cpu = ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
            wall = ns(CLOCK_MONOTONIC) - wall;
            CHECK(!glGetError());
            printf("METAL OSR round=%d mode=%d n=%d wall_us=%llu cpu_us=%llu\n", round, mode, N,
                   (unsigned long long)wall / (1000 * N), (unsigned long long)cpu / (1000 * N));
            if (pack)
                glBindBuffer(PACK, 0);
        }
    }
    glDisable(0x0c11);
    glClearColor(0.06f, 0.25f, 0.9f, 0.7f);
    glClear(0x4000);
    glEnable(0x0c11);
    glScissor(13, 19, 41, 15);
    glClearColor(0.83f, 0.62f, 0.47f, 0.23f);
    glClear(0x4000);
    glDisable(0x0c11);
    const char *names[] = {"glReadnPixels", "glReadnPixelsEXT", "glReadnPixelsKHR"};
    for (int j = 0; j < 3; j++) {
        Bounded bounded = eglGetProcAddress(names[j]);
        Bounded boundedRef = dlsym(original, names[j]);
        CHECK(bounded && boundedRef && bounded != boundedRef);
        for (int i = 0; i < 2; i++) {
            memset(buf, 0x48, CAP);
            memset(expected, 0x48, CAP);
            boundedRef(0, 0, W, H, 0x80e1, 0x1401, SZ - i, expected);
            U error = glGetError();
            bounded(0, 0, W, H, 0x80e1, 0x1401, SZ - i, buf);
            U ours = glGetError();
            if (ours != error || memcmp(expected, buf, CAP)) {
                printf("METAL mismatch %s case=%d ref=%x ours=%x\n", names[j], i, error, ours);
                return 8;
            }
            if (!i)
                printf("METAL %s reference=%x\n", names[j], error);
        }
    }
    for (int i = 0; i < 10; i++) {
        int w = W - (i == 2 || i == 3) + (i == 4), h = i == 5 ? H / 2 : H;
        int fmt = i & 1 ? 0x1908 : 0x80e1;
        int capacity = i == 8 ? SZ - 4 : CAP;
        glPixelStorei(0x0d05, i == 3 ? 8 : 4);
        glPixelStorei(0x0d02, i == 6 ? W + 3 : 0);
        glPixelStorei(0x0d03, i == 7 ? 2 : 0);
        glPixelStorei(0x0d04, i == 7 ? 1 : 0);
        if (strstr(glGetString(0x1f03), "GL_ANGLE_pack_reverse_row_order"))
            glPixelStorei(0x93a4, i == 9);
        CHECK(!glGetError());
        int a = -2, b = -2, ar = -2, br = -2, ac = -2, bc = -2, binding = -1;
        memset(expected, 0xa3, CAP);
        memset(buf, 0xa3, CAP);
        baseline(0, 0, w, h, fmt, 0x1401, capacity, &a, &ac, &ar, expected);
        U error = glGetError();
        robust(0, 0, w, h, fmt, 0x1401, capacity, &b, &bc, &br, buf);
        U ours = glGetError();
        glGetIntegerv(0x88ed, &binding);
        if (a != b || ac != bc || ar != br || ours != error || binding || memcmp(expected, buf, CAP)) {
            printf("METAL robust mismatch case=%d ref=%d,%d,%d,%x pack=%d,%d,%d,%x\n", i, a, ac, ar, error, b,
                   bc, br, ours);
            return 8;
        }
    }
    glDeleteBuffers(1, &pbo);
    glDeleteFramebuffers(1, &fb);
    glDeleteRenderbuffers(1, &rb);
    CHECK(!glGetError());
    P second = eglCreateContext(display, cfg, NULL, (int[]){0x3098, 3, 0x3038});
    CHECK(second);
    for (int i = 0; i < 4; i++) {
        CHECK(eglMakeCurrent(display, surface, surface, (i & 1) ? ctx : second));
        glDisable(0x0c11);
        glClearColor(i / 255.f, 0, 1, 1);
        glClear(0x4000);
        int h = i == 0 ? H / 2 : H;
        byEGL(0, 0, W, h, 0x1908, 0x1401, buf);
        CHECK(!glGetError() && buf[0] == i && buf[W * h * 4 - 4] == i);
    }
    CHECK(eglDestroyContext(display, second));
    puts("METAL pixel comparison 10 layouts, 6 bounded reads and 4 context changes passed");
    // The WMPF client can use ES2 or no-error contexts, both of which
    // differ from the default ES3 context in the exposed readback extensions.
    for (int disabled = 0; disabled <= 1; disabled++)
        for (int major = 2; major <= (disabled ? 2 : 3); major++)
            for (int noError = 0; noError < 2; noError++) {
                P alternate = eglCreateContext(
                    display, cfg, NULL,
                    (int[]){0x3098, major, 0x3483, 0, 0x31b3, noError, 0x345f, !disabled, 0x3038});
                CHECK(alternate && eglMakeCurrent(display, surface, surface, alternate));
                const char *exts = glGetString(0x1f03);
#define HAS(name) (strstr(exts, "GL_" #name) != 0)
                printf("METAL alternate %d noerror=%d robust=%d pack=%d map=%d unmap=%d bgra=%d flags=%d "
                       "api=%s\n",
                       major, noError, HAS(ANGLE_robust_client_memory), HAS(NV_pixel_buffer_object),
                       HAS(EXT_map_buffer_range), HAS(OES_mapbuffer), HAS(EXT_read_format_bgra),
                       HAS(KHR_no_error), glGetString(0x1f02));
                if (disabled)
                    CHECK(!HAS(NV_pixel_buffer_object) && HAS(ANGLE_request_extension));
                for (int i = 0; i < 4; i++) {
                    int w = i == 1 ? W + 1 : W, h = i == 2 ? H - 1 : H;
                    int impl = 0;
                    glGetIntegerv(0x8b9b, &impl);
                    U fmt = (i == 3 || (disabled && (i < 2 || impl != 0x80e1))) ? 0x1908 : 0x80e1;
                    glClearColor(0.05f, 0.1f, 0.7f, 0.9f);
                    glClear(0x4000);
                    glEnable(0x0c11);
                    glScissor(1, 5, 197, 183);
                    glClearColor(i / 7.f, 0.6f, 0.3f, 0.4f);
                    glClear(0x4000);
                    glDisable(0x0c11);
                    memset(expected, i + 5, CAP);
                    memset(buf, i + 5, CAP);
                    reference(0, 0, w, h, fmt, 0x1401, expected);
                    U error = glGetError();
                    byEGL(0, 0, w, h, fmt, 0x1401, buf);
                    U actualError = glGetError();
                    if (actualError != error || memcmp(buf, expected, CAP)) {
                        printf("METAL alternate mismatch case=%d ref=%x actual=%x pixel=%d\n", i, error,
                               actualError, memcmp(buf, expected, CAP));
                        return 9;
                    }
                    int out[3] = {-1, -1, -1}, ref[3] = {-1, -1, -1};
                    memset(expected, i + 7, CAP);
                    memset(buf, i + 7, CAP);
                    baseline(0, 0, w, h, fmt, 0x1401, CAP, ref, ref + 1, ref + 2, expected);
                    U refError = glGetError();
                    robust(0, 0, w, h, fmt, 0x1401, CAP, out, out + 1, out + 2, buf);
                    if (!i)
                        printf("METAL outputs ES%d noerror=%d ref=%d,%d,%d adapted=%d,%d,%d\n", major,
                               noError, ref[0], ref[1], ref[2], out[0], out[1], out[2]);
                    CHECK(refError == glGetError() && !memcmp(out, ref, sizeof(out)) &&
                          !memcmp(buf, expected, CAP));
                    CHECK(!refError);
                    if (!noError)
                        CHECK(out[0] == w * h * 4 && out[1] == W && out[2] == h);
                }
                if (disabled) {
                    exts = glGetString(0x1f03);
                    CHECK(HAS(NV_pixel_buffer_object) && HAS(OES_mapbuffer) && HAS(EXT_map_buffer_range));
                    printf("METAL requested ES2 noerror=%d\n", noError);
                    for (int mode = 0; mode < 2; mode++) {
                        uint64_t start = ns(CLOCK_PROCESS_CPUTIME_ID);
                        for (int i = 0; i < N; i++) {
                            int length = -1, cols = -1, rows = -1;
                            glClearColor(i / 255.f, 0.48f, 0.66f, 1);
                            glClear(0x4000);
                            (mode ? robust : baseline)(0, 0, W, H, 0x1908, 0x1401, SZ, &length, &cols, &rows,
                                                       buf);
                            CHECK(buf[0] == i && buf[SZ - 4] == i && !glGetError());
                        }
                        printf("METAL optional ES2 noerror=%d adapted=%d cpu_us=%llu\n", noError, mode,
                               (unsigned long long)(ns(CLOCK_PROCESS_CPUTIME_ID) - start) / (1000 * N));
                    }
                } else if (noError) {
                    uint64_t start = ns(CLOCK_PROCESS_CPUTIME_ID);
                    for (int i = 0; i < N; i++) {
                        glClearColor(i / 255.f, 0.46f, 0.37f, 1);
                        glClear(0x4000);
                        byEGL(0, 0, W, H, 0x80e1, 0x1401, buf);
                        CHECK(buf[2] == i && buf[SZ - 2] == i);
                    }
                    printf("METAL noerror ES%d cpu_us=%llu\n", major,
                           (unsigned long long)(ns(CLOCK_PROCESS_CPUTIME_ID) - start) / (1000 * N));
                    for (int mode = 0; mode <= 1; mode++) {
                        start = ns(CLOCK_PROCESS_CPUTIME_ID);
                        for (int i = 0; i < N; i++) {
                            int length = -1, cols = -1, rows = -1;
                            glClearColor(i / 255.f, 0.41f, 0.68f, 0.9f);
                            glClear(0x4000);
                            (mode ? robust : baseline)(0, 0, W, H, 0x80e1, 0x1401, SZ, &length, &cols, &rows,
                                                       buf);
                            CHECK(buf[2] == i && buf[SZ - 2] == i);
                        }
                        printf("METAL noerror output ES%d adapted=%d cpu_us=%llu\n", major, mode,
                               (unsigned long long)(ns(CLOCK_PROCESS_CPUTIME_ID) - start) / (1000 * N));
                    }
                }
                CHECK(eglMakeCurrent(display, NULL, NULL, NULL));
                CHECK(eglDestroyContext(display, alternate));
            }
    P webgl =
        eglCreateContext(display, cfg, NULL, (int[]){0x3098, 2, 0x3483, 0, 0x33ac, 1, 0x345f, 0, 0x3038});
    CHECK(webgl && eglMakeCurrent(display, surface, surface, webgl));
    const char *exts = glGetString(0x1f03);
    CHECK(HAS(ANGLE_webgl_compatibility) && !HAS(NV_pixel_buffer_object));
    CHECK(HAS(ANGLE_request_extension) && HAS(ANGLE_robust_client_memory));
    const char *available = glGetString(0x93a8);
    CHECK(available && strstr(available, "GL_NV_pixel_buffer_object") &&
          strstr(available, "GL_OES_mapbuffer") && strstr(available, "GL_EXT_map_buffer_range"));
    for (int i = 0; i < 5; i++) {
        int width = W + (i == 1), size = i == 2 ? SZ - 1 : CAP;
        int fmt = i == 3 ? 0x80e1 : 0x1908;
        glClearColor(0.125f, 0.5f, 0.375f, 1);
        glClear(0x4000);
        glEnable(0x0c11);
        glScissor(3, 7, 223, 145);
        glClearColor(0.3f, i / 7.f, 0.8f, 0.4f);
        glClear(0x4000);
        glDisable(0x0c11);
        memset(expected, 28 + i, CAP);
        memset(buf, 28 + i, CAP);
        int ref[3] = {-1, -1, -1}, out[3] = {-1, -1, -1};
        baseline(0, 0, width, H, fmt, 0x1401, size, ref, ref + 1, ref + 2, expected);
        U err = glGetError();
        robust(0, 0, width, H, fmt, 0x1401, size, out, out + 1, out + 2, buf);
        U other = glGetError();
        int bound = -1;
        glGetIntegerv(0x88ed, &bound);
        printf("METAL WebGL case=%d error=%x/%x binding=%d size=%d cols=%d rows=%d\n", i, err, other, bound,
               out[0], out[1], out[2]);
        CHECK(err == other && !memcmp(buf, expected, CAP) && !memcmp(ref, out, sizeof(out)) && !bound &&
              !glGetError());
        if (i == 0)
            CHECK(!err && out[0] == SZ);
        if (i == 2)
            CHECK(err != 0);
    }
    exts = glGetString(0x1f03);
    CHECK(HAS(ANGLE_webgl_compatibility) && HAS(ANGLE_robust_client_memory) && HAS(NV_pixel_buffer_object) &&
          HAS(EXT_map_buffer_range) && HAS(OES_mapbuffer));
    for (int mode = 0; mode < 2; mode++) {
        uint64_t start = ns(CLOCK_PROCESS_CPUTIME_ID);
        for (int i = 0; i < N; i++) {
            int length = -1, cols = -1, rows = -1;
            glClearColor(i / 255.f, 0.48f, 0.66f, 1);
            glClear(0x4000);
            (mode ? robust : baseline)(0, 0, W, H, 0x1908, 0x1401, SZ, &length, &cols, &rows, buf);
            CHECK(buf[0] == i && buf[SZ - 4] == i && !glGetError() && length == SZ && cols == W && rows == H);
        }
        printf("METAL WebGL ES2 adapted=%d cpu_us=%llu\n", mode,
               (unsigned long long)(ns(CLOCK_PROCESS_CPUTIME_ID) - start) / (1000 * N));
    }
    puts("METAL WebGL pixels and validation matched");
    CHECK(eglMakeCurrent(display, NULL, NULL, NULL) && eglDestroyContext(display, webgl));
    free(buf);
    free(expected);
    CHECK(eglMakeCurrent(display, NULL, NULL, NULL));
    CHECK(eglDestroySurface(display, surface));
    CHECK(eglDestroyContext(display, ctx));
    CHECK(eglTerminate(display));
    XCloseDisplay(x);
    puts("METAL readback complete");
    return 0;
}
