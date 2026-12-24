// SPDX-License-Identifier: MIT
// Linked into the hl Venus executable. Each vtest worker hosts one instance.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_metal.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "present.h"

static PFN_vkGetDeviceProcAddr nextG;
static PFN_vkCreateDevice nextDevice;
static PFN_vkCreateInstance nextInstance;
static PFN_vkExportMetalObjectsEXT exportMetal;
static bool active, trace;
static mach_port_t endpoint;
static uint64_t client;
static void linkVulkan(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Dl_info info;
        if (!dladdr((void *)vkEnumerateInstanceVersion, &info))
            abort();
        void *lib = dlopen(info.dli_fname, RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            abort();
        nextG = dlsym(lib, "vkGetDeviceProcAddr");
        nextDevice = dlsym(lib, "vkCreateDevice");
        nextInstance = dlsym(lib, "vkCreateInstance");
        exportMetal = dlsym(lib, "vkExportMetalObjectsEXT");
        if (!nextG || !nextDevice || !nextInstance || !exportMetal)
            abort();
        trace = getenv("HL_SURFACE_TRACE") != NULL;
    });
}

typedef struct Slot {
    struct Slot *next;
    uint64_t chain;
    unsigned index;
    VkImage image;
    IOSurfaceRef io;
    bool bound;
} Slot;
static Slot *slots;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Request reservation;

static int transmit(const Request *q, IOSurfaceRef io) {
    Message m = {0};
    m.client = client;
    m.req = *q;
    m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.header.msgh_size = sizeof(m);
    m.header.msgh_id = HL_MSG;
    m.header.msgh_remote_port = endpoint;
    if (io) {
        m.header.msgh_bits |= MACH_MSGH_BITS_COMPLEX;
        m.body.msgh_descriptor_count = 1;
        m.surface.name = IOSurfaceCreateMachPort(io);
        if (!m.surface.name)
            return -1;
        m.surface.disposition = MACH_MSG_TYPE_MOVE_SEND;
        m.surface.type = MACH_MSG_PORT_DESCRIPTOR;
    }
    mach_msg_return_t r = mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(m), 0, 0, 1000, 0);
    if (r && io)
        mach_port_deallocate(mach_task_self(), m.surface.name);
    return r ? -1 : 0;
}
static int handle(const Request *q) {
    if (!q->chain || q->layout.count > HL_MAX_PARENTS || q->slot >= HL_MAX_IMAGES)
        return -1;
    if (q->op == HL_RETIRE || q->op == HL_LAYOUT)
        return transmit(q, NULL);
    int rc = -1;
    IOSurfaceRef io = NULL;
    pthread_mutex_lock(&lock);
    Slot *found = NULL;
    unsigned freeMask = 0;
    for (Slot *p = slots; p; p = p->next)
        if (p->chain == q->chain) {
            if (p->index == q->slot)
                found = p;
            if (p->bound && !IOSurfaceIsInUse(p->io))
                freeMask |= 1u << p->index;
        }
    switch (q->op) {
    case HL_ACQUIRE:
        rc = (int)freeMask;
        break;
    case HL_RESERVE:
        if (!reservation.chain && !found && q->width && q->height && q->width <= 16384 &&
            q->height <= 16384) {
            reservation = *q;
            rc = 0;
        }
        break;
    case HL_CHECK:
        if (found && found->bound)
            rc = 0;
        reservation = (Request){0};
        break;
    case HL_PRESENT:
        if (found && found->bound && q->layout.count &&
            q->layout.parents[0].width == IOSurfaceGetWidth(found->io) &&
            q->layout.parents[0].height == IOSurfaceGetHeight(found->io))
            io = (IOSurfaceRef)CFRetain(found->io);
        break;
    }
    pthread_mutex_unlock(&lock);
    if (io) {
        rc = transmit(q, io);
        CFRelease(io);
    }
    return rc;
}
static void *serve(void *arg) {
    int listener = (int)(intptr_t)arg;
    struct sockaddr_un addr = {0};
    socklen_t len = sizeof(addr);
    int path = getsockname(listener, (void *)&addr, &len);
    int fd;
    do
        fd = accept(listener, NULL, NULL);
    while (fd < 0 && errno == EINTR);
    if (path == 0 && addr.sun_path[0])
        unlink(addr.sun_path);
    close(listener);
    if (fd < 0)
        return NULL;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    Request q;
    for (;;) {
        size_t used = 0;
        while (used < sizeof(q)) {
            ssize_t n = recv(fd, (char *)&q + used, sizeof(q) - used, 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                goto done;
            used += n;
        }
        int32_t answer = handle(&q);
        ssize_t n;
        do
            n = send(fd, &answer, sizeof(answer), 0);
        while (n < 0 && errno == EINTR);
        if (n != sizeof(answer))
            break;
    }
done:
    transmit(&(Request){.op = HL_EXIT}, NULL);
    close(fd);
    return NULL;
}
static bool listenForLayer(const char *key) {
    const char *dir = getenv("HL_SURFACE_DIR"), *name = getenv("HL_SURFACE_PORT");
    if (!name || !dir || strlen(key) != 16 || strspn(key, "0123456789abcdef") != 16)
        return false;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/%s", dir, key) >= (int)sizeof(addr.sun_path))
        return false;
    if (bootstrap_look_up(bootstrap_port, name, &endpoint))
        return false;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    pthread_t thread;
    client = strtoull(key, NULL, 16);
    if (!client || bind(fd, (void *)&addr, sizeof(addr)) || listen(fd, 1) ||
        pthread_create(&thread, NULL, serve, (void *)(intptr_t)fd)) {
        close(fd);
        return false;
    }
    pthread_detach(thread);
    return true;
}

VkResult vkCreateInstance(const VkInstanceCreateInfo *cfg, const VkAllocationCallbacks *a, VkInstance *out) {
    linkVulkan();
    const char *engine = cfg->pApplicationInfo ? cfg->pApplicationInfo->pEngineName : NULL;
    size_t n = strlen(HL_ENGINE);
    if (!engine || strncmp(engine, HL_ENGINE, n) || strlen(engine) < n + 17 || engine[n + 16] != '/')
        return nextInstance(cfg, a, out);
    char key[17] = {0};
    memcpy(key, engine + n, 16);
    VkInstanceCreateInfo c = *cfg;
    VkApplicationInfo app = *cfg->pApplicationInfo;
    app.pEngineName = engine + n + 17;
    c.pApplicationInfo = &app;
    if (!listenForLayer(key)) {
        fprintf(stderr, "HL surface endpoint failed (%d)\n", errno);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    active = true;
    return nextInstance(&c, a, out);
}
VkResult vkCreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *cfg, const VkAllocationCallbacks *a,
                        VkDevice *out) {
    linkVulkan();
    if (!active)
        return nextDevice(p, cfg, a, out);
    VkDeviceCreateInfo c = *cfg;
    const char **names = calloc(c.enabledExtensionCount + 1, sizeof(*names));
    if (!names)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (unsigned i = 0; i < c.enabledExtensionCount; i++)
        names[i] = c.ppEnabledExtensionNames[i];
    names[c.enabledExtensionCount++] = VK_EXT_METAL_OBJECTS_EXTENSION_NAME;
    c.ppEnabledExtensionNames = names;
    VkResult rc = nextDevice(p, &c, a, out);
    free(names);
    return rc;
}

static VkResult create(VkDevice d, const VkImageCreateInfo *info, const VkAllocationCallbacks *a,
                       VkImage *out) {
    PFN_vkCreateImage fn = (void *)nextG(d, "vkCreateImage");
    pthread_mutex_lock(&lock);
    Request r = reservation;
    reservation = (Request){0};
    pthread_mutex_unlock(&lock);
    if (!r.chain)
        return fn(d, info, a, out);
    if (info->extent.width != r.width || info->extent.height != r.height || info->format != r.format ||
        info->samples != VK_SAMPLE_COUNT_1_BIT || info->arrayLayers != 1 ||
        !(info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    @autoreleasepool {
        Slot *slot = calloc(1, sizeof(*slot));
        if (!slot)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @(r.width),
            (id)kIOSurfaceHeight : @(r.height),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfacePixelFormat : @(0x42475241)
        });
        if (!io) {
            free(slot);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        VkExportMetalObjectCreateInfoEXT ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECT_CREATE_INFO_EXT,
                                               .pNext = (void *)info->pNext,
                                               .exportObjectType =
                                                   VK_EXPORT_METAL_OBJECT_TYPE_METAL_TEXTURE_BIT_EXT};
        VkImportMetalIOSurfaceInfoEXT imp = {
            .sType = VK_STRUCTURE_TYPE_IMPORT_METAL_IO_SURFACE_INFO_EXT, .pNext = &ex, .ioSurface = io};
        VkImageCreateInfo ci = *info;
        ci.pNext = &imp;
        VkResult result = fn(d, &ci, a, out);
        if (result != VK_SUCCESS) {
            CFRelease(io);
            free(slot);
            return result;
        }
        *slot = (Slot){.chain = r.chain, .index = r.slot, .io = io, .image = *out};
        pthread_mutex_lock(&lock);
        slot->next = slots;
        slots = slot;
        pthread_mutex_unlock(&lock);
        return VK_SUCCESS;
    }
}
static void bound(VkDevice d, VkImage img) {
    pthread_mutex_lock(&lock);
    for (Slot *p = slots; p; p = p->next)
        if (p->image == img) {
            @autoreleasepool {
                VkExportMetalTextureInfoEXT tex = {.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_TEXTURE_INFO_EXT,
                                                   .image = img,
                                                   .plane = VK_IMAGE_ASPECT_COLOR_BIT};
                VkExportMetalObjectsInfoEXT q = {.sType = VK_STRUCTURE_TYPE_EXPORT_METAL_OBJECTS_INFO_EXT,
                                                 .pNext = &tex};
                exportMetal(d, &q);
                id<MTLTexture> t = tex.mtlTexture;
                p->bound = t.iosurface && IOSurfaceGetID(t.iosurface) == IOSurfaceGetID(p->io);
                if (p->bound && !p->index && getenv("HL_VENUS_STATS"))
                    fprintf(stderr, "HL surface verified\n");
                if (trace || !p->bound)
                    fprintf(stderr, "HL surface bind chain=%llu slot=%u id=%u verified=%d\n", p->chain,
                            p->index, IOSurfaceGetID(p->io), p->bound);
            }
            break;
        }
    pthread_mutex_unlock(&lock);
}
static VkResult bindOne(VkDevice d, VkImage i, VkDeviceMemory mem, VkDeviceSize off) {
    VkResult r = ((PFN_vkBindImageMemory)nextG(d, "vkBindImageMemory"))(d, i, mem, off);
    if (!r)
        bound(d, i);
    return r;
}
static VkResult bindTwo(VkDevice d, uint32_t count, const VkBindImageMemoryInfo *i) {
    VkResult r = ((PFN_vkBindImageMemory2)nextG(d, "vkBindImageMemory2"))(d, count, i);
    if (!r)
        for (uint32_t j = 0; j < count; j++)
            bound(d, i[j].image);
    return r;
}
static void destroy(VkDevice d, VkImage i, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&lock);
    for (Slot **l = &slots; *l; l = &(*l)->next)
        if ((*l)->image == i) {
            Slot *p = *l;
            *l = p->next;
            CFRelease(p->io);
            free(p);
            break;
        }
    pthread_mutex_unlock(&lock);
    ((PFN_vkDestroyImage)nextG(d, "vkDestroyImage"))(d, i, a);
}
PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice d, const char *name) {
    linkVulkan();
    if (active) {
        if (!strcmp(name, "vkCreateImage"))
            return (PFN_vkVoidFunction)create;
        if (!strcmp(name, "vkBindImageMemory"))
            return (PFN_vkVoidFunction)bindOne;
        if (!strcmp(name, "vkBindImageMemory2") || !strcmp(name, "vkBindImageMemory2KHR"))
            return (PFN_vkVoidFunction)bindTwo;
        if (!strcmp(name, "vkDestroyImage"))
            return (PFN_vkVoidFunction)destroy;
    }
    return nextG(d, name);
}
