// SPDX-License-Identifier: MIT
// Target: one Vulkan instance and device per WMPF GPU process. Windows and
// generations have distinct chains. Multiple processes share only Xpra.
#define VK_USE_PLATFORM_XCB_KHR
#define VK_USE_PLATFORM_XLIB_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "geometry.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
static VkInstance instance;
static VkDevice device;
static VkQueue queue;
static PFN_vkGetInstanceProcAddr gi;
static PFN_vkGetDeviceProcAddr gd;
static PFN_GetPhysicalDeviceProcAddr gp;
static VkPhysicalDeviceMemoryProperties props;
static int control = -1;
static pthread_mutex_t rpcLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t creation = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t submitLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint_fast64_t sequence;
typedef struct Surface {
    struct Surface *next;
    VkSurfaceKHR handle;
    uint32_t xid;
} Surface;
static Surface *surfaces;
typedef struct {
    Geometry geometry;
    uint64_t id;
    VkImage images[HL_MAX_IMAGES];
    VkDeviceMemory mem[HL_MAX_IMAGES];
    VkFence ready;
    unsigned count, next;
    atomic_uint held;
    atomic_bool retired;
} Chain;
#define F(n) ((PFN_vk##n)gd(device, "vk" #n))
#define I(n) ((PFN_vk##n)gi(instance, "vk" #n))
#define VKCALL(call)                                                                                         \
    do {                                                                                                     \
        VkResult v = (call);                                                                                 \
        if (v != VK_SUCCESS) {                                                                               \
            fprintf(stderr, "HL surface %s = %d\n", #call, v);                                               \
            return v;                                                                                        \
        }                                                                                                    \
    } while (0)
int request(const Request *q) {
    pthread_mutex_lock(&rpcLock);
    int32_t answer = 0;
    for (int reading = 0; reading < 2; reading++) {
        size_t k = 0, len = reading ? sizeof(answer) : sizeof(*q);
        while (k < len) {
            ssize_t n = reading ? recv(control, (char *)&answer + k, len - k, 0)
                                : send(control, (const char *)q + k, len - k, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                if (control >= 0)
                    close(control);
                control = -1;
                answer = -1;
                goto done;
            }
            k += n;
        }
    }
done:
    pthread_mutex_unlock(&rpcLock);
    return answer;
}
static void destroyInstance(VkInstance v, const VkAllocationCallbacks *a) {
    if (control >= 0)
        close(control);
    control = -1;
    I(DestroyInstance)(v, a);
    instance = NULL;
}
static void destroyDevice(VkDevice d, const VkAllocationCallbacks *a) {
    F(DestroyDevice)(d, a);
    queue = NULL;
    device = NULL;
}
static VkResult makeInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a,
                             VkInstance *out) {
    VkLayerInstanceCreateInfo *c = (void *)info->pNext;
    while (c &&
           (c->sType != VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO || c->function != VK_LAYER_LINK_INFO))
        c = (void *)c->pNext;
    if (instance || !c)
        return VK_ERROR_INITIALIZATION_FAILED;
    gi = c->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    gp = c->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr;
    c->u.pLayerInfo = c->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (void *)gi(NULL, "vkCreateInstance");

    uint64_t key;
    if (getentropy(&key, sizeof(key)) || !key)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkInstanceCreateInfo cfg = *info;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO};
    if (info->pApplicationInfo)
        app = *info->pApplicationInfo;
    char *engine;
    if (asprintf(&engine, HL_ENGINE "%016llx/%s", (unsigned long long)key,
                 app.pEngineName ? app.pEngineName : "") < 0)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    app.pEngineName = engine;
    cfg.pApplicationInfo = &app;
    VkResult status = create(&cfg, a, out);
    free(engine);
    if (status != VK_SUCCESS)
        return status;
    instance = *out;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "/run/hl-vulkan/%016llx", (unsigned long long)key);
    control = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval tv = {.tv_sec = 3};
    if (control < 0 || connect(control, (void *)&addr, sizeof(addr))) {
        fprintf(stderr, "HL surface control failed errno=%d\n", errno);
        destroyInstance(*out, a);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    setsockopt(control, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(control, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return VK_SUCCESS;
}
static VkResult makeDevice(VkPhysicalDevice p, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a,
                           VkDevice *out) {
    VkLayerDeviceCreateInfo *c = (void *)info->pNext;
    while (c &&
           (c->sType != VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO || c->function != VK_LAYER_LINK_INFO))
        c = (void *)c->pNext;
    if (device || !c)
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkCreateDevice create =
        (void *)c->u.pLayerInfo->pfnNextGetInstanceProcAddr(instance, "vkCreateDevice");
    gd = c->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    c->u.pLayerInfo = c->u.pLayerInfo->pNext;
    ((PFN_vkGetPhysicalDeviceMemoryProperties)gi(instance, "vkGetPhysicalDeviceMemoryProperties"))(p, &props);
    VKCALL(create(p, info, a, out));

    device = *out;
    F(GetDeviceQueue)(device, info->pQueueCreateInfos[0].queueFamilyIndex, 0, &queue);
    return VK_SUCCESS;
}
static VkResult record(VkResult result, VkSurfaceKHR *out, uint32_t xid, const VkAllocationCallbacks *a) {
    if (result != VK_SUCCESS)
        return result;
    Surface *s = calloc(1, sizeof(*s));
    if (!s) {
        I(DestroySurfaceKHR)(instance, *out, a);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutex_lock(&creation);
    *s = (Surface){surfaces, *out, xid};
    surfaces = s;
    pthread_mutex_unlock(&creation);
    return VK_SUCCESS;
}
static VkResult xcbSurface(VkInstance v, const VkXcbSurfaceCreateInfoKHR *p, const VkAllocationCallbacks *a,
                           VkSurfaceKHR *s) {
    return record(I(CreateXcbSurfaceKHR)(v, p, a, s), s, p->window, a);
}
static VkResult xlibSurface(VkInstance v, const VkXlibSurfaceCreateInfoKHR *p, const VkAllocationCallbacks *a,
                            VkSurfaceKHR *s) {
    return record(I(CreateXlibSurfaceKHR)(v, p, a, s), s, p->window, a);
}
static void destroySurface(VkInstance v, VkSurfaceKHR s, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&creation);
    for (Surface **link = &surfaces; *link; link = &(*link)->next)
        if ((*link)->handle == s) {
            Surface *old = *link;
            *link = old->next;
            free(old);
            break;
        }
    pthread_mutex_unlock(&creation);
    I(DestroySurfaceKHR)(v, s, a);
}
static VkResult image(VkDevice d, const VkImageCreateInfo *p, const VkAllocationCallbacks *a, VkImage *out) {
    pthread_mutex_lock(&creation);
    VkResult r = F(CreateImage)(d, p, a, out);
    pthread_mutex_unlock(&creation);
    return r;
}
// This uncached synchronous Venus call drains the command ring, even when
// image requirements were cached. DeviceWaitIdle only drains GPU queues.
static void drain(void) {
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkDescriptorSetLayoutSupport answer = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT};
    F(GetDescriptorSetLayoutSupport)(device, &ci, &answer);
}
static VkResult allocate(Chain *c, unsigned i, const VkSwapchainCreateInfoKHR *ci) {
    VkDevice d = device;
    VkImage *images = c->images;
    VkDeviceMemory *mem = c->mem;
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = ci->imageFormat,
                               .extent = {ci->imageExtent.width, ci->imageExtent.height, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = ci->imageUsage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VKCALL(F(CreateImage)(d, &image, NULL, &images[i]));
    VkMemoryRequirements req;
    F(GetImageMemoryRequirements)(d, images[i], &req);
    int type = -1;
    for (unsigned j = 0; j < props.memoryTypeCount; j++) {
        VkMemoryPropertyFlags flags = props.memoryTypes[j].propertyFlags;
        if ((req.memoryTypeBits & (1u << j)) && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(flags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT))) {
            type = j;
            break;
        }
    }
    if (type < 0)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                               .image = images[i]};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                  .pNext = &dedicated,
                                  .allocationSize = req.size,
                                  .memoryTypeIndex = (uint32_t)type};
    VKCALL(F(AllocateMemory)(d, &alloc, NULL, &mem[i]));
    VKCALL(F(BindImageMemory)(d, images[i], mem[i], 0));

    return VK_SUCCESS;
}
static void drop(VkDevice d, VkSwapchainKHR sc, const VkAllocationCallbacks *a) {
    if (!sc)
        return;
    Chain *c = (void *)sc;
    unwatch(&c->geometry);
    if (c->ready)
        F(DestroyFence)(d, c->ready, NULL);
    for (unsigned i = 0; i < c->count; i++) {
        if (c->images[i])
            F(DestroyImage)(d, c->images[i], NULL);
        if (c->mem[i])
            F(FreeMemory)(d, c->mem[i], NULL);
    }
    free(c);
}
static VkResult makeChain(VkDevice d, const VkSwapchainCreateInfoKHR *ci, const VkAllocationCallbacks *a,
                          VkSwapchainKHR *out) {
    if (ci->oldSwapchain)
        ((Chain *)ci->oldSwapchain)->retired = 1;
    if (d != device || ci->minImageCount > HL_MAX_IMAGES || ci->imageArrayLayers != 1 ||
        ci->imageSharingMode != VK_SHARING_MODE_EXCLUSIVE ||
        ci->preTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR ||
        (ci->imageFormat != VK_FORMAT_B8G8R8A8_UNORM && ci->imageFormat != VK_FORMAT_B8G8R8A8_SRGB) ||
        !F(GetDescriptorSetLayoutSupport))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    Chain *c = calloc(1, sizeof(*c));
    if (!c)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    c->id = atomic_fetch_add(&sequence, 1) + 1;
    c->count = ci->minImageCount < 3 ? 3 : ci->minImageCount;
    Request q = {.chain = c->id,
                 .width = ci->imageExtent.width,
                 .height = ci->imageExtent.height,
                 .format = ci->imageFormat,
                 .opaque = ci->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR};
    pthread_mutex_lock(&creation);
    uint32_t xid = 0;
    for (Surface *s = surfaces; s; s = s->next)
        if (s->handle == ci->surface) {
            xid = s->xid;
            break;
        }
    VkResult r = xid ? VK_SUCCESS : VK_ERROR_SURFACE_LOST_KHR;
    if (!r)
        drain();
    for (unsigned i = 0; !r && i < c->count; i++) {
        q.slot = i;
        q.op = HL_RESERVE;
        if (request(&q) < 0) {
            r = VK_ERROR_DEVICE_LOST;
            break;
        }
        r = allocate(c, i, ci);
        drain();
        q.op = HL_CHECK;
        if (request(&q) < 0 && !r)
            r = VK_ERROR_DEVICE_LOST;
    }
    pthread_mutex_unlock(&creation);
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (!r)
        r = F(CreateFence)(d, &fence, NULL, &c->ready);
    if (!r && watch(&c->geometry, xid, q))
        r = VK_ERROR_SURFACE_LOST_KHR;
    if (r) {
        fprintf(stderr, "HL surface chain creation failed xid=%u result=%d\n", xid, r);
        drop(d, (VkSwapchainKHR)c, NULL);
        return r;
    }
    *out = (VkSwapchainKHR)c;
    return VK_SUCCESS;
}
static VkResult getImages(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *p) {
    Chain *c = (void *)sc;
    if (!p) {
        *n = c->count;
        return VK_SUCCESS;
    }
    if (*n > c->count)
        *n = c->count;
    memcpy(p, c->images, *n * sizeof(*p));
    return *n == c->count ? VK_SUCCESS : VK_INCOMPLETE;
}
static VkResult submit(VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f) {
    pthread_mutex_lock(&submitLock);
    VkResult result = F(QueueSubmit)(q, n, s, f);
    pthread_mutex_unlock(&submitLock);
    return result;
}
static uint64_t now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
static VkResult acquire(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, VkFence fence,
                        uint32_t *idx) {
    Chain *c = (void *)sc;
    uint64_t start = now();
    for (;;) {
        if (c->retired)
            return VK_ERROR_OUT_OF_DATE_KHR;
        int mask = request(&(Request){.op = HL_ACQUIRE, .chain = c->id});
        if (mask < 0)
            return VK_ERROR_DEVICE_LOST;
        for (unsigned j = 0; j < c->count; j++) {
            unsigned i = c->next++ % c->count;
            if (!(mask & (1u << i)) || (c->held & (1u << i)))
                continue;
            VkSubmitInfo sub = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                .signalSemaphoreCount = !!sem,
                                .pSignalSemaphores = &sem};
            VKCALL(submit(queue, 1, &sub, fence));
            *idx = i;
            atomic_fetch_or(&c->held, 1u << i);
            return VK_SUCCESS;
        }
        if (!timeout)
            return VK_NOT_READY;
        if (now() - start >= timeout)
            return VK_TIMEOUT;
        usleep(1000);
    }
}
static VkResult acquire2(VkDevice d, const VkAcquireNextImageInfoKHR *p, uint32_t *idx) {
    return acquire(d, p->swapchain, p->timeout, p->semaphore, p->fence, idx);
}
static VkResult present(VkQueue q, const VkPresentInfoKHR *pi) {
    if (pi->waitSemaphoreCount > 64)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    const VkFence *completion = NULL;
    for (const VkBaseInStructure *p = pi->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT) {
            const VkSwapchainPresentFenceInfoEXT *info = (const void *)p;
            if (info->swapchainCount == pi->swapchainCount)
                completion = info->pFences;
        }
    }
    VkPipelineStageFlags stages[64];
    for (unsigned i = 0; i < pi->waitSemaphoreCount; i++)
        stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo sub = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .waitSemaphoreCount = pi->waitSemaphoreCount,
                        .pWaitSemaphores = pi->pWaitSemaphores,
                        .pWaitDstStageMask = stages};
    if (!pi->swapchainCount)
        return submit(q, 1, &sub, VK_NULL_HANDLE);
    // QueuePresent externally synchronizes access to its swapchains.
    VkFence ready = ((Chain *)pi->pSwapchains[0])->ready;
    VkResult result = submit(q, 1, &sub, ready);
    if (!result)
        result = F(WaitForFences)(device, 1, &ready, VK_TRUE, UINT64_MAX);
    if (result)
        return result;
    VKCALL(F(ResetFences)(device, 1, &ready));
    for (uint32_t i = 0; i < pi->swapchainCount; i++) {
        Chain *c = (void *)pi->pSwapchains[i];
        unsigned slot = pi->pImageIndices[i];
        VkResult r = VK_ERROR_OUT_OF_DATE_KHR;
        if (slot < c->count && (c->held & (1u << slot))) {
            r = show(&c->geometry, slot);
            atomic_fetch_and(&c->held, ~(1u << slot));
        }
        if (completion && completion[i])
            VKCALL(submit(q, 0, NULL, completion[i]));
        if (pi->pResults)
            pi->pResults[i] = r;
        if (r)
            result = r;
    }
    return result;
}
static VkResult releaseImages(VkDevice d, const VkReleaseSwapchainImagesInfoEXT *p) {
    Chain *c = (void *)p->swapchain;
    for (unsigned i = 0; i < p->imageIndexCount; i++) {
        unsigned index = p->pImageIndices[i];
        if (index >= c->count)
            return VK_ERROR_OUT_OF_DATE_KHR;
        atomic_fetch_and(&c->held, ~(1u << index));
    }
    return VK_SUCCESS;
}
static PFN_vkVoidFunction our(const char *n) {
#define MATCH(name, f)                                                                                       \
    if (!strcmp(n, "vk" #name))                                                                              \
    return (PFN_vkVoidFunction)(PFN_vk##name)f
    MATCH(CreateInstance, makeInstance);
    MATCH(CreateDevice, makeDevice);
    MATCH(DestroyInstance, destroyInstance);
    MATCH(DestroyDevice, destroyDevice);
    MATCH(CreateXcbSurfaceKHR, xcbSurface);
    MATCH(CreateXlibSurfaceKHR, xlibSurface);
    MATCH(DestroySurfaceKHR, destroySurface);
    MATCH(CreateImage, image);
    MATCH(QueueSubmit, submit);
    MATCH(CreateSwapchainKHR, makeChain);
    MATCH(DestroySwapchainKHR, drop);
    MATCH(GetSwapchainImagesKHR, getImages);
    MATCH(AcquireNextImageKHR, acquire);
    MATCH(AcquireNextImage2KHR, acquire2);
    MATCH(QueuePresentKHR, present);
    MATCH(ReleaseSwapchainImagesEXT, releaseImages);
    MATCH(ReleaseSwapchainImagesKHR, releaseImages);
    return NULL;
}
static PFN_vkVoidFunction dpa(VkDevice d, const char *n) {
    PFN_vkVoidFunction f = our(n);
    return f ? f : gd(d, n);
}
static PFN_vkVoidFunction ipa(VkInstance i, const char *n) {
    MATCH(GetInstanceProcAddr, ipa);
    MATCH(GetDeviceProcAddr, dpa);
    PFN_vkVoidFunction f = our(n);
    return f ? f : (gi ? gi(i, n) : NULL);
}
static PFN_vkVoidFunction ppa(VkInstance i, const char *n) { return gp ? gp(i, n) : NULL; }
VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v) {
    if (v->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = ipa;
    v->pfnGetDeviceProcAddr = dpa;
    v->pfnGetPhysicalDeviceProcAddr = ppa;
    return VK_SUCCESS;
}
