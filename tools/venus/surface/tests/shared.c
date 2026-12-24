// SPDX-License-Identifier: MIT
// A real X11 software client. Its interior damage has the same unaligned
// pitch as the observed applet. No Vulkan swapchain is involved.
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <unistd.h>
int main(void) {
    Display *x = XOpenDisplay(NULL);
    if (!x)
        return 1;
    Window windows[2];
    GC gc = DefaultGC(x, DefaultScreen(x));
    for (int i = 0; i < 2; i++) {
        XSetWindowAttributes attr = {.override_redirect = True};
        Window w = XCreateWindow(x, DefaultRootWindow(x), i * 900, 0, 834, 1582, 0, CopyFromParent,
                                 InputOutput, CopyFromParent, CWOverrideRedirect, &attr);
        XClassHint cls = {"com.tencent.wechatappex", "WeChatAppEx"};
        XSetClassHint(x, w, &cls);
        XSetWindowBackground(x, w, w % 2 ? 0x1759e2 : 0x57ba10);
        windows[i] = w;
        XMapWindow(x, w);
        XClearWindow(x, w);
        printf("METAL software xid=%lu color=%lu\n", w, w % 2);
    }
    XSync(x, False);
    usleep(1500000);
    for (int f = 0; f < 28; f++) {
        for (int i = 0; i < 2; i++) {
            if (i == 1 && f >= 18)
                continue;
            unsigned int rgb = (windows[i] % 2 ? 0xe13200 : 0x62ec00) + f + 1;
            XSetForeground(x, gc, rgb);
            XFillRectangle(x, windows[i], gc, 2, 91, 830, 1488);
        }
        if (f == 18)
            XDestroyWindow(x, windows[1]);
        XSync(x, False);
        usleep(48000);
    }
    usleep(300000);
    for (int i = 0; i < 6; i++) {
        XSetForeground(x, gc, 0x5920d0 + i);
        XFillRectangle(x, windows[0], gc, 7, 4, 127, 53);
        XSync(x, False);
        usleep(80000);
    }
    usleep(600000);
    XDestroyWindow(x, windows[0]);
    XCloseDisplay(x);
    puts("METAL software done");
    return 0;
}
