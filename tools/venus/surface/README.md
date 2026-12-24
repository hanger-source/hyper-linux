# Venus 的 Metal 窗口呈现

这个目录单独构建，不改变 hl、Venus 或其他 Linux 应用的默认图形路径。

- `xpra/frames.inc` 将 Xpra 客户端已经协商的共享映射作为 Metal 输入。按实际行距和损伤区域更新 IOSurface，GPU 完成读取后才能确认画面并允许 Xorg 复用槽位。窗口销毁时释放该 XID 对应的纹理。
- `hl/worker.m`、`hl/layer.c` 和 `xpra/display.m` 通过 `hl/present.h` 共享窗口和纹理描述。显式 Vulkan 交换链路径还需要 Linux 端的 `VK_LAYER_HL_surface`。它只在独立 X11 场景验证过。微信网页组件实测使用离屏渲染，画面经 Xpra 的共享映射进入 Metal，仍有读回成本。

## 构建

先按[上级说明](../README.md)构建 Venus 和 ARM64 Linux 开发环境，并将 `VULKAN_HEADERS` 设为 Vulkan-Headers 的 include 绝对路径。提供开发环境中的 Xlib、XCB 头文件和库。以下三个位置都用绝对路径，输出目录须尚未创建。

```sh
zsh tools/venus/surface/build.zsh "$VENUS_WORK" "$ARM64_SYSROOT" "$OUTPUT"
```

产物为重新链接的 `hl-gpu`、宿主 `display.dylib` 及可选 Linux 层 `layer.so`、`layer.json`。宿主应用按 `libHLSurface.dylib` 加载显示库。每个会话创建私有目录和独立的 Mach 服务名，分别通过 `HL_SURFACE_DIR` 和 `HL_SURFACE_PORT` 传给工作进程。Mac 窗口客户端用同一服务名调用 `surface_start`，在主线程绑定和解绑 XID。只在受信任的本地会话使用。工作进程仍依赖本机 MoltenVK 和 libepoxy，构建结果不能直接作为自包含运行包分发。

## 离屏验证

在命令最后附加 `--shared` 或 `--test` 可生成含校验逻辑的显示库及 Linux 测试程序 `scene`，这类库仅用于测试。由应用的离屏入口在独立 X11 会话运行，保留测试进程和显示端的输出。

- `--shared` 的两个窗口使用与微信网页组件相同的窗口类，要求适配包为它们启用共享帧呈现。运行 `python3 tests/shared_result.py "$LOG"` 检查整帧、非对齐局部更新及末帧。
- `--test` 需要把受测 ANGLE 库只读挂载到 `/angle`，启用显式 Vulkan 层。运行 `python3 tests/result.py "$LOG"` 检查 XID、裁剪、尺寸变化、窗口销毁及交换链回收。

应用的启动、窗口类匹配、打包和签名由调用方负责。不要把应用本体、ANGLE 库或测试日志放入源码仓库。
