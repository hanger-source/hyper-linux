#!/usr/bin/env python3
"""Linux LP64 Vulkan 硬件队列与主机共享内存探针，无窗口。"""
import ctypes as c
import sys
import time
from contextlib import ExitStack

P, U, Q, I = c.c_void_p, c.c_uint32, c.c_uint64, c.c_int32
S, ref, ptr = c.c_char_p, c.byref, c.pointer
N, DATA, WHOLE = 65536, 0xA17BC53E, (1 << 64) - 1
start = time.monotonic()
errors = {
    1: "VK_NOT_READY", 2: "VK_TIMEOUT", 5: "VK_INCOMPLETE",
    -1: "VK_ERROR_OUT_OF_HOST_MEMORY", -2: "VK_ERROR_OUT_OF_DEVICE_MEMORY",
    -3: "VK_ERROR_INITIALIZATION_FAILED", -4: "VK_ERROR_DEVICE_LOST",
    -5: "VK_ERROR_MEMORY_MAP_FAILED", -6: "VK_ERROR_LAYER_NOT_PRESENT",
    -7: "VK_ERROR_EXTENSION_NOT_PRESENT", -8: "VK_ERROR_FEATURE_NOT_PRESENT",
    -9: "VK_ERROR_INCOMPATIBLE_DRIVER", -10: "VK_ERROR_TOO_MANY_OBJECTS",
    -11: "VK_ERROR_FORMAT_NOT_SUPPORTED", -12: "VK_ERROR_FRAGMENTED_POOL",
    -13: "VK_ERROR_UNKNOWN", -1000011001: "VK_ERROR_VALIDATION_FAILED_EXT",
    -1000072003: "VK_ERROR_INVALID_EXTERNAL_HANDLE",
}


def log(*args):
    print(f"[vk {time.monotonic()-start:7.3f}s]", *args, flush=True)


def struct(name, fields, *types):
    return type(name, (c.Structure,), {"_fields_": list(zip(fields.split(), types, strict=True))})


def info(name, fields, *types):
    return struct(name, "sType pNext " + fields, U, P, *types)


Ext = struct("Ext", "name version", c.c_char * 256, U)
App = info("App", "name version engine engineVersion api", S, U, S, U, U)
Instance = info("Instance", "flags app layers layerNames extensions names",
                U, c.POINTER(App), U, P, U, c.POINTER(S))
# 只取 VkPhysicalDeviceProperties 的固定前缀，留足 UUID、limits 和 sparseProperties 的空间。
Props = struct("Props", "api driver vendor device kind name tail", U, U, U, U, U, c.c_char * 256, Q * 128)
Family = struct("Family", "flags count timestamps granularity", U, U, U, U * 3)
Queue = info("Queue", "flags family count priorities", U, U, U, c.POINTER(c.c_float))
Device = info("Device", "flags count queues layers layerNames extensions names features",
              U, U, c.POINTER(Queue), U, P, U, c.POINTER(S), P)
Buffer = info("Buffer", "flags size usage sharing count families", U, Q, U, U, U, P)
Req = struct("Req", "size alignment bits", Q, Q, U)
MemType = struct("MemType", "flags heap", U, U)
Heap = struct("Heap", "size flags", Q, U)
MemProps = struct("MemProps", "count types heapCount heaps", U, MemType * 32, U, Heap * 16)
Alloc = info("Alloc", "size index", Q, U)
Mapped = info("Mapped", "memory offset size", P, Q, Q)
Pool = info("Pool", "flags family", U, U)
Cmd = info("Cmd", "pool level count", P, U, U)
Begin = info("Begin", "flags inheritance", U, P)
Barrier = info("Barrier", "srcAccess dstAccess", U, U)
Fence = info("Fence", "flags", U)
Submit = info("Submit", "waitCount waits stages count commands signalCount signals",
              U, P, P, U, c.POINTER(P), U, P)


def call(name, signature, *args, result=I):
    log(name)
    fn = getattr(vk, name)
    fn.argtypes = [{"p": P, "u": U, "q": Q}[k] for k in signature]
    fn.restype = result
    rc = fn(*args)
    if rc:
        raise RuntimeError(f"{name}: {errors.get(rc, 'VkResult')} ({rc})")


def void(name, signature, *args):
    call(name, signature, *args, result=None)


def items(name, item, *args, result=I):
    n = U()
    sig = "p" * (len(args) + 2)
    call(name, sig, *args, ref(n), None, result=result)
    log(name, "count =", n.value)
    out = (item * n.value)()
    if n.value:
        call(name, sig, *args, ref(n), out, result=result)
    return out[:n.value]


def probe(stack):
    exts = {e.name for e in items("vkEnumerateInstanceExtensionProperties", Ext, None)}
    enum = b"VK_KHR_portability_enumeration"
    names = (S * 1)(enum) if enum in exts else None
    app = App(0, None, b"vk-probe", 1, None, 0, 1 << 22)
    ci = Instance(1, None, int(bool(names)), ptr(app), 0, None, int(bool(names)), names)
    instance = P()
    call("vkCreateInstance", "ppp", ref(ci), None, ref(instance))
    stack.callback(void, "vkDestroyInstance", "pp", instance, None)
    hardware = []
    for i, pd in enumerate(items("vkEnumeratePhysicalDevices", P, instance)):
        props = Props()
        void("vkGetPhysicalDeviceProperties", "pp", pd, ref(props))
        name = props.name.decode(errors="replace")
        kind = {1: "integrated", 2: "discrete", 3: "virtual", 4: "cpu"}.get(props.kind, "other")
        api = props.api
        log(f"GPU[{i}] {name!r} type={kind}({props.kind}) vendor=0x{props.vendor:04x} "
            f"device=0x{props.device:04x} api={api >> 22}.{(api >> 12) & 1023}.{api & 4095} "
            f"driver=0x{props.driver:x}")
        if props.kind in (1, 2) and not any(x in name.lower() for x in
                ("swiftshader", "llvmpipe", "lavapipe", "softpipe", "software", "swrast")):
            hardware.append((i, pd, name))
    if not hardware:
        raise RuntimeError("没有确认的集成或独立 GPU，拒绝执行软件或未知设备")
    i, pd, name = hardware[0]
    log("selected", i, name)
    families = items("vkGetPhysicalDeviceQueueFamilyProperties", Family, pd, result=None)
    for j, f in enumerate(families):
        log(f"family[{j}] count={f.count} flags=0x{f.flags:x}")
    # Vulkan 1.0 的 vkCmdFillBuffer 要求 graphics 或 compute。
    family = next((j for j, f in enumerate(families) if f.count and f.flags & 3), None)
    if family is None:
        raise RuntimeError("缺少 graphics/compute 队列")
    dext = {e.name for e in items("vkEnumerateDeviceExtensionProperties", Ext, pd, None)}
    subset = b"VK_KHR_portability_subset"
    names = (S * 1)(subset) if subset in dext else None
    log("queue family", family, "portability subset", bool(names))
    qci = Queue(2, None, 0, family, 1, ptr(c.c_float(1)))
    dci = Device(3, None, 0, 1, ptr(qci), 0, None, int(bool(names)), names, None)
    dev, queue, buf, mem, addr, pool, cmd, fence = (P() for _ in range(8))
    call("vkCreateDevice", "pppp", pd, ref(dci), None, ref(dev))
    stack.callback(void, "vkDestroyDevice", "pp", dev, None)
    void("vkGetDeviceQueue", "puup", dev, family, 0, ref(queue))
    if not queue:
        raise RuntimeError("vkGetDeviceQueue returned NULL")
    bci = Buffer(12, None, 0, N, 2, 0, 0, None)  # TRANSFER_DST, EXCLUSIVE
    call("vkCreateBuffer", "pppp", dev, ref(bci), None, ref(buf))

    def free_buffer():
        void("vkDestroyBuffer", "ppp", dev, buf, None)
        if mem:
            void("vkFreeMemory", "ppp", dev, mem, None)

    stack.callback(free_buffer)
    req, mp = Req(), MemProps()
    void("vkGetBufferMemoryRequirements", "ppp", dev, buf, ref(req))
    void("vkGetPhysicalDeviceMemoryProperties", "pp", pd, ref(mp))
    log(f"allocation={req.size} align={req.alignment} mask=0x{req.bits:x}",
        "flags", [hex(t.flags) for t in mp.types[:mp.count]])
    visible = [j for j in range(mp.count) if req.bits & (1 << j) and mp.types[j].flags & 2]
    if not visible:
        raise RuntimeError("无可绑定的 HOST_VISIBLE 内存")
    index = max(visible, key=lambda j: mp.types[j].flags & 5)
    coherent = bool(mp.types[index].flags & 4)
    log("memory index", index, "host coherent", coherent)
    alloc = Alloc(5, None, req.size, index)
    allocated = P()
    call("vkAllocateMemory", "pppp", dev, ref(alloc), None, ref(allocated))
    mem = allocated
    call("vkBindBufferMemory", "pppq", dev, buf, mem, 0)
    call("vkMapMemory", "ppqqup", dev, mem, 0, WHOLE, 0, ref(addr))
    stack.callback(void, "vkUnmapMemory", "pp", dev, mem)
    if not addr:
        raise RuntimeError("vkMapMemory returned NULL")
    log("host clear", N)
    c.memset(addr, 0, N)
    mapped = Mapped(6, None, mem, 0, WHOLE)
    if not coherent:
        call("vkFlushMappedMemoryRanges", "pup", dev, 1, ref(mapped))
    call("vkCreateCommandPool", "pppp", dev, ref(Pool(39, None, 0, family)), None, ref(pool))
    stack.callback(void, "vkDestroyCommandPool", "ppp", dev, pool, None)
    call("vkAllocateCommandBuffers", "ppp", dev, ref(Cmd(40, None, pool, 0, 1)), ref(cmd))
    call("vkBeginCommandBuffer", "pp", cmd, ref(Begin(42, None, 1, None)))
    void("vkCmdFillBuffer", "ppqqu", cmd, buf, 0, N, DATA)
    # TRANSFER / TRANSFER_WRITE -> HOST / HOST_READ。提交前的主机写由队列提交同步。
    barrier = Barrier(46, None, 0x1000, 0x2000)
    void("vkCmdPipelineBarrier", "puuuupupup", cmd, 0x1000, 0x4000, 0,
         1, ref(barrier), 0, None, 0, None)
    call("vkEndCommandBuffer", "p", cmd)
    call("vkCreateFence", "pppp", dev, ref(Fence(8, None, 0)), None, ref(fence))
    stack.callback(void, "vkDestroyFence", "ppp", dev, fence, None)
    submit = Submit(4, None, 0, None, None, 1, ptr(cmd), 0, None)
    call("vkQueueSubmit", "pupp", queue, 1, ref(submit), fence)
    try:
        call("vkWaitForFences", "pupuq", dev, 1, ref(fence), 1, 5_000_000_000)
    except BaseException as exc:
        log("fence failed", exc, "等待队列停止后再释放")
        call("vkDeviceWaitIdle", "p", dev)
        raise
    if not coherent:
        call("vkInvalidateMappedMemoryRanges", "pup", dev, 1, ref(mapped))
    log("host read", N)
    words = (U * (N // 4)).from_address(addr.value)
    for j, word in enumerate(words):
        if word != DATA:
            raise RuntimeError(f"readback offset={j*4} expected=0x{DATA:08x} got=0x{word:08x}")
    log(f"verified {len(words)} words x 0x{DATA:08x} on {name}")


if __name__ == "__main__":
    try:
        if c.sizeof(P) != 8:
            raise RuntimeError("需要 64 位 Vulkan ABI")
        log("load libvulkan.so.1")
        vk = c.CDLL("libvulkan.so.1")
        with ExitStack() as stack:
            probe(stack)
    except Exception as exc:
        log("FAIL", type(exc).__name__, exc)
        sys.exit(1)
    log("PASS")
