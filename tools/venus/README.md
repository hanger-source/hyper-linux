# 在 hl 上运行 ARM64 Linux Vulkan 客户端

`hl-venus` 为每个客户端启动一个独立的 macOS 进程。Linux 端使用 Mesa Venus ICD，通过本地套接字将 Vulkan 命令送到宿主，由 MoltenVK 提交给 Metal。宿主只启用 Venus 解码器。X11 客户端仍需把最终画面送到 X 服务器，窗口传输和应用自身的 CPU 绘制会继续占用 CPU。

## 构建

在 Apple Silicon 上准备 Homebrew LLVM、LLD、pkg-config、libepoxy、MoltenVK、Ninja、glslang 和 Python 3.14 环境中的 Meson、Mako、PyYAML、packaging。已验证的 MoltenVK 版本为 1.4.2。构建脚本使用以下源码。

| 源码 | 版本 |
| --- | --- |
| [slp/virglrenderer](https://github.com/slp/virglrenderer) | `bfec2d27c3953ee0530c459c2f5d042c2b619fa1`，取其中的 Venus 和 vtest |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) | `f47b7a31bf99b07d1cc64ec60afa62f8a939f951`，支持无 DMA-BUF 的 X11 交换链 |
| [venus-protocol](https://gitlab.freedesktop.org/virgl/venus-protocol) | `v1.1.3` |

用独立的 ARM64 Linux 开发 sysroot 作为第四个参数。它应包含 Debian 12 的 glibc、内核头文件、GCC 12 运行库和 C++ 开发文件，以及 libdrm、expat、zlib、zstd、X11、X11-XCB、Xrandr、xshmfence、xcb 和 dri3、present、randr、shm、sync、xfixes、shape、render 的开发包与动态库。工具会向该目录安装生成的协议头文件。第五个参数为尚未创建的构建目录。

```sh
work=$(mktemp -d -t hl-venus)
python3.14 -B tools/venus/build.py "$HOME/third-party/virglrenderer" \
    "$HOME/third-party/mesa-upstream" "$HOME/third-party/venus-protocol" \
    "$SYSROOT" "$work/build"
```

## 客户端接入

每个应用会话单独创建权限为 0700 的空目录，在该目录中传入一个未占用的套接字路径作为 `hl-venus` 唯一参数。让应用的会话管理进程持有这个工作进程组，先关闭客户端，再结束工作进程组并回收目录。只对信任的本地客户端开放。宿主 Vulkan 驱动需要能访问 Metal 编译服务。

把产出的 `bin/guest` 和套接字所在目录分别只读绑定到 Linux 的 `/opt/hl-vulkan` 和 `/run/hl-vulkan`。例如套接字名为 `venus` 时，只向需要 Vulkan 的 Linux 进程设置以下环境变量。

```sh
export VTEST_SOCKET_NAME=/run/hl-vulkan/venus
export VK_DRIVER_FILES=/opt/hl-vulkan/virtio_icd.json
export LD_LIBRARY_PATH="/opt/hl-vulkan${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

客户端需要 Linux Vulkan Loader（`libvulkan.so.1`）。在宿主进程设置 `HL_VENUS_STATS=1` 可按 2 的幂次记录实际队列提交批次和图像到缓冲区的复制区域数。`image-to-buffer` 末两列为采样区域的宽和高。记录命令时尚未提交，不应把区域数直接当成已显示帧数。用 Linux 端的 `python3.11 -B verify.py` 提交填充命令、等待 GPU 围栏并校验 64 KiB 内容。窗口应用还需检查实际帧内容和前台开销。

对使用 ANGLE 隐式多重采样的应用，可单独给它的宿主服务设置 `HL_VENUS_ANGLE_MSAA=1`。在实测的 Apple M5 Pro 和 MoltenVK 上，带有 `INPUT_ATTACHMENT` 用途的多重采样图像只允许内存类型 0 和 1，ANGLE 却会要求类型 2 的延迟分配内存，导致 `VK_ERROR_FEATURE_NOT_PRESENT`。这个选项仅在检测到对应的 Apple 单堆三类型布局时生效，使设备枚举和资源要求一致地只暴露前两种类型。ANGLE 继续在 GPU 上做多重采样，使用普通设备本地内存，可能增加显存占用。该选项影响连接此服务的所有客户端，默认关闭。

该实现通过共享文件映射和 `VK_EXT_external_memory_host` 共享主机可见内存，要求宿主支持导入页对齐的映射。暂不支持向 Linux 导出 DMA-BUF 或跨设备共享。部署目前依赖本机 Homebrew 的 MoltenVK 和 libepoxy 动态库。
