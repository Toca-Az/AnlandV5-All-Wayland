# Wayshim

[English](README.md) | 简体中文

## 简介

**Wayshim** 是一个面向 Android 平台的 Wayland 显示、输入、音频、相机与剪贴板消费端项目，底层由独立封装的纯 C11 / C++20 服务端核心库 `wayland_core`（`libwayland_core.so`）驱动。它能够让运行在 Linux 容器中的桌面环境（如 KDE Plasma、GNOME、Hyprland、niri 等各类 Wayland 合成器），通过 Vulkan 与 `AHardwareBuffer` 零拷贝直出（Scanout）到 Android `Surface` / `SurfaceControl`。

为了在 **Android SELinux `Enforcing` 模式**下**不引入额外的 Magisk/KernelSU SELinux 策略模块、也不修改第三方容器二进制**即可稳定运行，项目采用了 `Native.Transport` 双通道架构：

* **`BinderTransport` + `WayshimRootHost`（Root 默认路径）**：通过 `su` + `app_process` 拉起独立宿主进程运行 `libwayland_core.so`，在 `su` 域内直接接收容器跨进程 `SCM_RIGHTS` FD（`wl_shm` / `DMA-BUF` / 管道），并通过 Binder 将画面直接渲染到 App 传入的 `Surface` / `SurfaceControl`。
* **`LocalTransport`（自动回退路径）**：在无 `su` 权限或关闭 Root 模式时，自动退回到进程内 JNI 直接运行。

---

## 架构与流程图

```mermaid
flowchart TD
    subgraph Container["Linux 容器 (u:r:droidspacesd:s0)"]
        App["Linux 应用 / Steam / XWayland"]
        Compositor["Wayland 合成器 (KDE / GNOME / Hyprland / niri)"]
        Proxy["wayshim-wayland-proxy"]
        App --> Compositor --> Proxy
    end

    Proxy -- "AF_UNIX + SCM_RIGHTS (wl_shm / AHB FD)" --> Core

    subgraph RootHost["WayshimRootHost (su + app_process, u:r:ksu:s0)"]
        NativeHost["Native (LocalTransport)"]
        Core["libwayland_core.so (Wayland 服务端 + Vulkan/AHB)"]
        NativeHost --> Core
    end

    subgraph AndroidApp["Wayshim App (com.wayshim.wayland, untrusted_app)"]
        UI["MainActivity / SurfaceView + 输入 / 剪贴板"]
        Provider["WayshimHostProvider (uid == 0 鉴权)"]
        Client["WayshimHostClient (BinderTransport)"]
        UI --> Client
    end

    Provider -. "Binder 握手" .- RootHost
    Client -- "Binder (Surface, SurfaceControl, 批量触控, >256KiB 分块剪贴板)" --> NativeHost
    Core -- "ASurfaceControl / ANativeWindow (零拷贝 Scanout)" --> SF["Android SurfaceFlinger"]
```

---

## 前置要求

### 运行环境
* **Android 系统**：Android 11 及以上（`minSdk 30`、`targetSdk 37`），`arm64-v8a` 架构设备。
* **Root 环境（`su`）**：KernelSU 或 Magisk（推荐，用于在 `SELinux = Enforcing` 下运行 `WayshimRootHost`）。
* **Linux 容器**：已部署 Wayland 合成器（KDE Plasma、GNOME、Hyprland、niri 等）与 Wayshim 容器侧运行时桥接组件。

### 编译环境（源码构建）
* **JDK**：17 及以上
* **Android SDK**：`platforms;android-37`
* **Android NDK**：`29.0.13113456`（Gradle 构建） / `r27c`（`scripts/build_wayland_android.sh`）
* **宿主机编译工具（WSL / Debian）**：`cmake`、`gcc`/`g++`（支持 C++20 / C11）、`wayland-scanner`

---

## 使用方法

### 1. 设备端使用
1. 在设备安装编译好的 APK（如 `app-plain-debug.apk`）。
2. 打开 **Wayshim**，在 KernelSU / Magisk 弹出 Root 授权提示时**永久授予 `su` 权限**。
3. 启动你的 Linux 容器与 Wayland 桌面会话（例如通过 `wayshim-session-start.sh` 拉起）。
4. Wayshim 会自动完成 `WayshimRootHost` Binder 握手并将容器桌面零拷贝呈现到屏幕上。

### 2. 源码编译与测试

* **宿主机 `wayland_core` CTest（WSL / Linux）**：
  ```bash
  cmake -S wayland_core -B /tmp/build_wc_check -DCMAKE_BUILD_TYPE=Release
  cmake --build /tmp/build_wc_check -j8
  ctest --test-dir /tmp/build_wc_check --output-on-failure
  ```

* **原生 JNI 宿主单测（ASan + UBSan）**：
  ```bash
  bash consumers/wayshim_v5/android_consumer/app/src/test/native/run_native_tests.sh
  ```

* **编译 Android 端 `libwayland_core.so`**：
  ```bash
  bash scripts/build_wayland_android.sh
  ```

* **运行 Java 单元测试并打包 APK**：
  ```bash
  cd consumers/wayshim_v5/android_consumer
  ./gradlew testPlainDebugUnitTest assemblePlainDebug
  ```

---

## 使用建议

* **永久授予 Root 权限**：首次拉起时如果手动确认授权弹窗超过 3 秒，握手会超时回退到进程内 JNI（带 5 秒冷却重试）。提前永久授权后，`prewarmAsync` 通常可在约 70 ms 内完成建连。
* **保持容器侧运行时同步**：建议同步更新容器内的 `wayshim-wayland-proxy`、`wayshim-clipboard-bridge` 与 `libinputgrab.so`。
* **大剪贴板传输**：超过 `256 KiB` 的剪贴板数据会自动切分为分块 Binder 事务（最大支持 `8 MiB`），既绕过 Android 单次 ~1 MiB Binder 缓冲区上限，也避免反向向 `untrusted_app` 传递 FD。
* **无需额外 SELinux 模块**：使用 `WayshimRootHost` 时**无需**执行 `setenforce 0`，也无需安装额外 Magisk SELinux 模块。

---

## 鸣谢

* **[SuperTurtleDev/anland](https://github.com/SuperTurtleDev/anland)** — 感谢原 Anland 项目（Protocol For Wayland run on android）奠定的基础。
* **[Wayland](https://wayland.freedesktop.org/)** — 提供现代 Wayland 显示协议体系与生态。
* **DroidSpaces** — 提供 Android 下的 Linux 容器运行环境。
* **[libffi](https://sourceware.org/libffi/)** — Wayland 依赖所使用的底层 FFI 库。
* **Android NDK（`Vulkan`、`AHardwareBuffer`、`ASurfaceControl`、`AAudio`、`Camera2`）** — 提供低延迟图形、音频与相机原生接口。
* **scrcpy / Termux:X11 / Shizuku** — 为 `app_process` 独立宿主、跨进程 Binder `Surface` 传递与 `ContentProvider` 握手方案提供了重要的架构灵感。
