// SPDX-License-Identifier: MIT
// WMPF's GLES entry points. The full upstream GLES library is a normal
// dependency of this small front-end. No changes to ANGLE or its context.
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef unsigned GLenum;
typedef unsigned GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLboolean;
typedef void (*Proc)(void);
enum {
    RGBA = 0x1908,
    BGRA = 0x80e1,
    U8 = 0x1401,
    VERSION = 0x1f02,
    PACK = 0x88eb,
    PACK_BINDING = 0x88ed,
    STREAM_READ = 0x88e1,
    STREAM_DRAW = 0x88e0,
    ROW_LENGTH = 0x0d02,
    SKIP_ROWS = 0x0d03,
    SKIP_PIXELS = 0x0d04,
    ALIGNMENT = 0x0d05,
    MAP_READ = 1,
    MAP_WRITE = 2,
    FRAMEBUFFER = 0x8d40,
    READ_FRAMEBUFFER = 0x8ca8,
    COMPLETE = 0x8cd5,
    READ_FORMAT = 0x8b9b,
    READ_TYPE = 0x8b9a,
    READ_BUFFER = 0x0c02,
    EXTENSIONS = 0x1f03,
    REQUESTABLE = 0x93a8,
    BUFFER_SIZE = 0x8764
};
#define ARGS GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type
#define INPUT x, y, w, h, fmt, type
typedef void (*Read)(ARGS, void *);
typedef void (*Robust)(ARGS, GLsizei, GLsizei *, GLsizei *, GLsizei *, void *);
typedef void (*ReadN)(ARGS, GLsizei, void *);
static struct {
    Proc (*lookup)(const char *);
    void *(*current)(void);
    unsigned (*makeCurrent)(void *, void *, void *, void *);
    unsigned (*releaseThread)(void);
    Read read;
    Robust robust;
    ReadN readn, ext, khr;
    const unsigned char *(*string)(GLenum);
    void (*request)(const char *);
    void (*get)(GLenum, GLint *);
    GLenum (*status)(GLenum);
    void (*gen)(GLsizei, GLuint *);
    void (*bind)(GLenum, GLuint);
    void (*data)(GLenum, ptrdiff_t, const void *, GLenum);
    void (*size)(GLenum, GLenum, GLint *);
    void *(*map)(GLenum, ptrdiff_t, ptrdiff_t, GLenum);
    GLboolean (*unmap)(GLenum);
    void *(*mapExt)(GLenum, ptrdiff_t, ptrdiff_t, GLenum);
    GLboolean (*unmapOes)(GLenum);
    void (*drop)(GLsizei, const GLuint *);
} gl;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static int enabled;
static void initialize(void) {
    // Resolve only the public graphics entry points on the specifically
    // bound copy, including requests dispatched via eglGetProcAddress.
    void *angle = dlopen("/opt/hl-angle/libGLESv2.so", RTLD_NOW | RTLD_NOLOAD);
    if (!angle) {
        fprintf(stderr, "HL pack missing GLES dependency\n");
        abort();
    }
#define LOAD(field, name) gl.field = (void *)dlsym(angle, name)
    LOAD(lookup, "EGL_GetProcAddress");
    LOAD(current, "EGL_GetCurrentContext");
    LOAD(makeCurrent, "EGL_MakeCurrent");
    LOAD(releaseThread, "EGL_ReleaseThread");
    LOAD(read, "glReadPixels");
    LOAD(robust, "glReadPixelsRobustANGLE");
    LOAD(readn, "glReadnPixels");
    LOAD(ext, "glReadnPixelsEXT");
    LOAD(khr, "glReadnPixelsKHR");
    LOAD(string, "glGetString");
    LOAD(request, "glRequestExtensionANGLE");
    LOAD(get, "glGetIntegerv");
    LOAD(status, "glCheckFramebufferStatus");
    LOAD(gen, "glGenBuffers");
    LOAD(bind, "glBindBuffer");
    LOAD(data, "glBufferData");
    LOAD(size, "glGetBufferParameteriv");
    LOAD(map, "glMapBufferRange");
    LOAD(unmap, "glUnmapBuffer");
    LOAD(mapExt, "glMapBufferRangeEXT");
    LOAD(unmapOes, "glUnmapBufferOES");
    LOAD(drop, "glDeleteBuffers");
#undef LOAD
    if (!gl.lookup || !gl.read || !gl.robust || !gl.readn || !gl.ext || !gl.khr || !gl.makeCurrent ||
        !gl.releaseThread || !gl.current || !gl.string || !gl.get || !gl.status || !gl.gen || !gl.bind ||
        !gl.data || !gl.map || !gl.unmap || !gl.drop || !gl.size) {
        fprintf(stderr, "HL pack incompatible GLES dependency\n");
        abort();
    }
    const char *flag = getenv("HL_PACK_PIXELS");
    enabled = flag && !strcmp(flag, "1");
    if (enabled)
        fprintf(stderr, "HL pack ready 1\n");
}
static int integer(GLenum property) {
    GLint value = 0;
    gl.get(property, &value);
    return value;
}
static int listed(GLenum property, const char *name) {
    const char *extensions = (const char *)gl.string(property);
    if (!extensions)
        return 0;
    const char *match = strstr(extensions, name);
    if (!match || (match != extensions && match[-1] != ' '))
        return 0;
    return !match[strlen(name)] || match[strlen(name)] == ' ';
}
static int extension(const char *name) { return listed(EXTENSIONS, name); }
enum Route {
    ORIGINAL,
    MAPPED_RGBA,
    MAPPED_BGRA,
    ALREADY_PACKED,
    NONLINEAR,
    UNAVAILABLE,
    ALLOCATED,
    RELEASED,
    CLIPPED,
    ES2,
    NO_ERROR,
    NO_PACK,
    NO_MAP,
    NO_READ,
    ROBUST_OUTPUT,
    REQUESTED,
    WEBGL,
    ROUTES
};
static void count(enum Route route) {
    static _Atomic unsigned counts[ROUTES];
    static const char *const names[] = {"direct",      "rgba",      "bgra",     "application", "layout",
                                        "unavailable", "allocated", "released", "clipped",     "es2",
                                        "noerror",     "noPack",    "noMap",    "noRead",      "output",
                                        "requested",   "webgl"};
    unsigned n = atomic_fetch_add_explicit(&counts[route], 1, memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0)
        fprintf(stderr, "HL pack %s %u\n", names[route], n);
}
// ANGLE also starts its WebGL-compatible ES2 contexts with optional
// extensions disabled. Request only the three advertised transfer
// capabilities. Context validation and format restrictions remain in force.
static int ensurePackExtensions(void) {
    static const char *const names[] = {"GL_OES_mapbuffer", "GL_EXT_map_buffer_range",
                                        "GL_NV_pixel_buffer_object"};
    unsigned missing = 0;
    for (unsigned i = 0; i < 3; i++)
        if (!extension(names[i]))
            missing |= 1u << i;
    if (!missing)
        return 1;
    if (!gl.request || !extension("GL_ANGLE_request_extension"))
        return 0;
    for (unsigned i = 0; i < 3; i++)
        if ((missing & (1u << i)) && !listed(REQUESTABLE, names[i]))
            return 0;
    for (unsigned i = 0; i < 3; i++) {
        if (!extension(names[i]))
            gl.request(names[i]);
        if (!extension(names[i]))
            return 0;
    }
    count(REQUESTED);
    return 1;
}
// A GL buffer name belongs to a share group. Keep one only as long as
// this thread keeps its current EGL context, even when the app destroys
// the current context before unbinding it.
typedef struct {
    void *context;
    GLuint buffer;
    size_t capacity;
} Storage;
static _Thread_local Storage storage;
static void discard(void) {
    if (storage.buffer && gl.current() == storage.context) {
        gl.drop(1, &storage.buffer);
        count(RELEASED);
    }
    storage = (Storage){0};
}
unsigned EGL_MakeCurrent(void *display, void *draw, void *read, void *context) {
    pthread_once(&once, initialize);
    if (storage.context && storage.context != context)
        discard();
    return gl.makeCurrent(display, draw, read, context);
}
unsigned EGL_ReleaseThread(void) {
    pthread_once(&once, initialize);
    if (storage.context)
        discard();
    return gl.releaseThread();
}
// This is restricted to a contiguous, full-origin 8-bit colour read.
// Do not reinterpret a pointer as host memory when the app uses its own
// pack buffer. Keep the application's error state and packing parameters.
static int readPacked(ARGS, int capacity, int *length, int *columns, int *rows, void *dst) {
    if (!enabled || x || y || w <= 0 || h <= 0 || type != U8 || (fmt != RGBA && fmt != BGRA))
        return 0;
    size_t bytes = (size_t)w * h * 4;
    if (bytes < 262144 || bytes > 128 * 1024 * 1024 || capacity < 0 || (size_t)capacity < bytes)
        return 0;
    const char *version = (const char *)gl.string(VERSION);
    int es2 = version && !strncmp(version, "OpenGL ES 2.", 12);
    if (!version || (!es2 && strncmp(version, "OpenGL ES 3.", 12))) {
        count(ORIGINAL);
        return 0;
    }
    if (extension("GL_ANGLE_webgl_compatibility")) {
        count(WEBGL);
    }
    if ((!es2 || extension("GL_NV_pixel_buffer_object")) && integer(PACK_BINDING)) {
        count(ALREADY_PACKED);
        return 0;
    }
    int subimage = !es2 || extension("GL_NV_pack_subimage");
    int stride = subimage ? integer(ROW_LENGTH) : 0;
    if (!dst || (subimage && (integer(SKIP_PIXELS) || integer(SKIP_ROWS))) || (stride && stride != w) ||
        ((w & 1) && integer(ALIGNMENT) == 8) || gl.status(es2 ? FRAMEBUFFER : READ_FRAMEBUFFER) != COMPLETE) {
        count(NONLINEAR);
        return 0;
    }
    // BGRA is implementation-dependent. Never convert an unsupported
    // request to a different format.
    if ((!es2 && !integer(READ_BUFFER)) || integer(READ_TYPE) != U8 ||
        (fmt == BGRA && integer(READ_FORMAT) != BGRA && !extension("GL_EXT_read_format_bgra"))) {
        count(ORIGINAL);
        return 0;
    }
    void *ctx = gl.current();
    if (!ctx)
        return 0;
    int robust = extension("GL_ANGLE_robust_client_memory");
    if (!robust && !extension("GL_KHR_no_error")) {
        count(NO_READ);
        return 0;
    }
    if (es2 && (!gl.mapExt || !gl.unmapOes || !ensurePackExtensions())) {
        count(extension("GL_NV_pixel_buffer_object") ? NO_MAP : NO_PACK);
        return 0;
    }
    // Only glReadPixelsRobustANGLE supplies output arguments. The WMPF
    // build computes them during validation, which no-error contexts omit.
    int outputs = length || columns || rows;
    if (storage.context != ctx) {
        storage = (Storage){.context = ctx};
        gl.gen(1, &storage.buffer);
        if (!storage.buffer) {
            discard();
            count(UNAVAILABLE);
            return 0;
        }
    }
    gl.bind(PACK, storage.buffer);
    if ((GLuint)integer(PACK_BINDING) != storage.buffer) {
        discard();
        count(UNAVAILABLE);
        return 0;
    }
    if (storage.capacity < bytes) {
        gl.data(PACK, bytes, NULL, es2 ? STREAM_DRAW : STREAM_READ);
        GLint size = 0;
        gl.size(PACK, BUFFER_SIZE, &size);
        if (size != (GLint)bytes) {
            gl.bind(PACK, 0);
            discard();
            count(UNAVAILABLE);
            return 0;
        }
        storage.capacity = bytes;
        count(ALLOCATED);
    }
    __typeof__(gl.map) map = es2 ? gl.mapExt : gl.map;
    __typeof__(gl.unmap) unmap = es2 ? gl.unmapOes : gl.unmap;
    int actualW = -1, actualH = -1;
    if (robust) {
        gl.robust(INPUT, (int)bytes, NULL, &actualW, &actualH, NULL);
    } else {
        // A plain read in a no-error context has no output dimensions.
        // Seed the mapped range with the caller's bytes so an out-of-bounds
        // pixel remains untouched instead of coming from an older frame.
        void *ptr = map(PACK, 0, bytes, MAP_WRITE);
        if (ptr)
            memcpy(ptr, dst, bytes);
        if (ptr && unmap(PACK)) {
            if (outputs)
                gl.robust(INPUT, capacity, length, columns, rows, NULL);
            else
                gl.read(INPUT, NULL);
            actualW = w;
            actualH = h;
        }
    }
    int ok = 0;
    if (actualW == w && actualH == h) {
        void *ptr = map(PACK, 0, bytes, MAP_READ);
        if (ptr) {
            memcpy(dst, ptr, bytes);
            ok = unmap(PACK);
        }
    }
    gl.bind(PACK, 0);
    // The original entry point owns clipped reads and all exceptional cases.
    if (actualW >= 0 && actualH >= 0 && (actualW < w || actualH < h)) {
        count(CLIPPED);
        return 0;
    }
    if (!ok) {
        discard();
        count(UNAVAILABLE);
        return 0;
    }
    if (robust && length)
        *length = (int)bytes;
    if (robust && columns)
        *columns = w;
    if (robust && rows)
        *rows = h;
    count(fmt == BGRA ? MAPPED_BGRA : MAPPED_RGBA);
    if (es2)
        count(ES2);
    if (!robust)
        count(NO_ERROR);
    if (outputs)
        count(ROBUST_OUTPUT);
    return 1;
}

void glReadPixels(ARGS, void *dst) {
    pthread_once(&once, initialize);
    if (!readPacked(INPUT, INT_MAX, NULL, NULL, NULL, dst))
        gl.read(INPUT, dst);
}
void glReadPixelsRobustANGLE(ARGS, int size, int *length, int *cols, int *rows, void *dst) {
    pthread_once(&once, initialize);
    if (!readPacked(INPUT, size, length, cols, rows, dst))
        gl.robust(INPUT, size, length, cols, rows, dst);
}
static int coreReadN(void) {
    const char *version = (const char *)gl.string(VERSION);
    return version && !strncmp(version, "OpenGL ES 3.2", 13);
}
#define READ_N(name, fn, supported)                                                                          \
    void name(ARGS, int size, void *dst) {                                                                   \
        pthread_once(&once, initialize);                                                                     \
        if (!(supported) || !readPacked(INPUT, size, NULL, NULL, NULL, dst))                                 \
            gl.fn(INPUT, size, dst);                                                                         \
    }
READ_N(glReadnPixels, readn, coreReadN())
READ_N(glReadnPixelsEXT, ext, extension("GL_EXT_robustness"))
READ_N(glReadnPixelsKHR, khr, extension("GL_KHR_robustness"))

Proc EGL_GetProcAddress(const char *name) {
    pthread_once(&once, initialize);
    Proc original = gl.lookup(name);
    if (!original || !name)
        return original;
    if (!strcmp(name, "eglMakeCurrent"))
        return (Proc)EGL_MakeCurrent;
    if (!strcmp(name, "eglReleaseThread"))
        return (Proc)EGL_ReleaseThread;
#define BIND(sym)                                                                                            \
    if (!strcmp(name, #sym))                                                                                 \
    return (Proc)sym
    BIND(glReadPixels);
    BIND(glReadPixelsRobustANGLE);
    BIND(glReadnPixels);
    BIND(glReadnPixelsEXT);
    BIND(glReadnPixelsKHR);
    return original;
}
