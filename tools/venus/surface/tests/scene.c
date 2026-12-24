// SPDX-License-Identifier: MIT
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>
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
static int run(Window retained, pid_t peer) {
    setbuf(stdout, NULL);
    Display *x = XOpenDisplay(NULL);
    if (!x)
        return 1;
    int screen = DefaultScreen(x);
    XSetWindowAttributes attrs = {.override_redirect = True, .background_pixel = 0x17405a};

    Window parent[2], win[3];
    for (int i = 0; i < 2 && !retained; i++) {
        parent[i] = XCreateWindow(x, RootWindow(x, screen), i * 400, 0, 368, 240, 0, CopyFromParent,
                                  InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &attrs);
        XStoreName(x, parent[i], "HL Surface Control");
        XMapWindow(x, parent[i]);
    }
    if (retained) {
        win[0] = retained;
    }
    for (int i = 0; i < 3 && !retained; i++) {
        win[i] = XCreateSimpleWindow(x, parent[i == 1], i == 2 ? 160 : 10, 12, 320, 192, 0, 0, 0x17405a);
        XMapWindow(x, win[i]);
        printf("METAL scene child=%lu parent=%lu\n", win[i], parent[i == 1]);
    }
    XSync(x, False);
    usleep(450000);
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
    SYM(egl, P, eglCreateWindowSurface, P, P, unsigned long, int *);
    SYM(egl, U, eglMakeCurrent, P, P, P, P);
    SYM(egl, U, eglSwapBuffers, P, P);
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
    int options[] = {0x3033, 4, 0x3040, 4, 0x3024, 8, 0x3023, 8, 0x3022, 8, 0x3021, 8, 0x3038};
    CHECK(eglChooseConfig(display, options, &cfg, 1, &count) && count == 1);
    P ctx = eglCreateContext(display, cfg, NULL, (int[]){0x3098, 2, 0x3038});
    CHECK(ctx);

    P surf[3];
    unsigned frame[3] = {0}, total = 0;
    for (int k = 0; k < (retained ? 1 : 3); k++) {
        surf[k] = eglCreateWindowSurface(display, cfg, win[k], NULL);
        CHECK(surf[k]);
    }
    for (int i = 1; i <= 16; i++) {
        if (i == 6)
            XMoveWindow(x, win[2], -32, 40);
        if (i == 7)
            XUnmapWindow(x, win[2]);
        if (i == 8)
            XMapWindow(x, win[2]);
        if (i == 9) {
            CHECK(eglMakeCurrent(display, NULL, NULL, NULL));
            CHECK(eglDestroySurface(display, surf[1]));
            XResizeWindow(x, win[1], 272, 160);
            XSync(x, False);
            surf[1] = eglCreateWindowSurface(display, cfg, win[1], NULL);
            CHECK(surf[1]);
            frame[1] = 0;
        }
        if (i == 13) {
            CHECK(eglMakeCurrent(display, NULL, NULL, NULL));
            CHECK(eglDestroySurface(display, surf[2]));
            CHECK(eglDestroySurface(display, surf[0]));
            XDestroyWindow(x, parent[0]);
        }
        if (i == 6 || i == 7 || i == 8 || i == 13) {
            XSync(x, False);
            usleep(90000);
        }
        for (int k = 0; k < 3; k++) {
            if (retained && k)
                continue;
            if ((k == 2 && i == 7) || (k != 1 && i > 12))
                continue;
            int w = (k == 1 && i >= 9) ? 272 : 320, h = w == 272 ? 160 : 192;
            CHECK(eglMakeCurrent(display, surf[k], surf[k], ctx));
            if (!total)
                printf("METAL GLES renderer=%s\n", glGetString(0x1f01));
            unsigned f = win[k] % 127 + (++frame[k]) + (k == 2 ? 100 : 0);
            glDisable(0x0c11);
            glClearColor(f / 255.f, 0, 1, 1);
            glClear(0x4000);
            glEnable(0x0c11);
            glScissor(0, 0, w / 4, h / 2);
            glClearColor(0, 1, f / 255.f, 1);
            glClear(0x4000);
            CHECK(!glGetError());
            CHECK(eglSwapBuffers(display, surf[k]));
            total++;
        }
        if (retained) {
            if (i == 5) {
                usleep(50000);
                _exit(17);
            }
            usleep(35000);
        }
    }
    int status;
    if (waitpid(peer, &status, 0) != peer || !WIFEXITED(status) || WEXITSTATUS(status) != 17)
        return 15;
    puts("METAL peer exited without EGL teardown, X window remains");
    usleep(120000);
    XImage *img = XGetImage(x, win[1], 0, 0, 272, 160, AllPlanes, ZPixmap);
    unsigned changed = 0;
    if (!img)
        return 9;
    for (unsigned j = 0; j < 160; j++)
        for (unsigned i = 0; i < 272; i++)
            if ((XGetPixel(img, i, j) & 0xffffff) != 0x17405a)
                changed++;
    XDestroyImage(img);
    printf("METAL sent=%u X_changed=%u\n", total, changed);
    CHECK(eglMakeCurrent(display, NULL, NULL, NULL));
    CHECK(eglDestroySurface(display, surf[1]));
    CHECK(eglDestroyContext(display, ctx));
    CHECK(eglTerminate(display));
    usleep(150000);
    XDestroyWindow(x, parent[1]);
    XCloseDisplay(x);
    puts("METAL EGL terminated");
    return total == 39 && !changed ? 0 : 12;
}
int main(void) {
    // This process owns a two-level XID tree that outlives the other
    // process. Xpra must detach its last IOSurface even without DestroyNotify.
    Display *owner = XOpenDisplay(NULL);
    if (!owner)
        return 21;
    XSetWindowAttributes attrs = {.override_redirect = True, .background_pixel = 0x17405a};
    Window top = XCreateWindow(owner, DefaultRootWindow(owner), 810, 0, 368, 240, 0, CopyFromParent,
                               InputOutput, CopyFromParent, CWOverrideRedirect | CWBackPixel, &attrs);
    Window child = XCreateSimpleWindow(owner, top, 26, 0, 320, 192, 0, 0, 0x17405a);
    XMapWindow(owner, top);
    XMapWindow(owner, child);
    XSync(owner, False);
    printf("METAL scene peer=%lu parent=%lu\n", child, top);
    fflush(stdout);
    pid_t peer = fork();
    if (peer < 0)
        return 22;
    if (!peer)
        _exit(run(child, 0));
    int rc = run(0, peer);
    usleep(200000);
    puts("METAL owner releasing peer XID");
    XDestroyWindow(owner, top);
    XCloseDisplay(owner);
    return rc;
}
