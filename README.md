# Wayshim

English | [简体中文](README.zh-CN.md)

## Overview

**Wayshim** is an Android Wayland display, input, audio, camera, and clipboard consumer backed by a standalone pure-C11 / C++20 `wayland_core` server (`libwayland_core.so`). It enables Linux desktop compositors (such as KDE Plasma, GNOME, Hyprland, niri, and other Wayland compositors running inside a Linux container) to render directly onto an Android `Surface` / `SurfaceControl` using Vulkan and `AHardwareBuffer` zero-copy scanout.

To work cleanly under Android **SELinux Enforcing** without installing extra Magisk/KernelSU SELinux modules or modifying third-party container daemons, Wayshim introduces a dual-transport architecture (`Native.Transport`):

* **`BinderTransport` + `WayshimRootHost` (Default with `su`)**: Spawns a lightweight `app_process` host in the `su` SELinux domain, receives container `SCM_RIGHTS` file descriptors (`wl_shm` / `DMA-BUF` / pipes) directly, and renders onto the `Surface` / `SurfaceControl` passed from the Android app over Binder.
* **`LocalTransport` (Fallback)**: Runs `libwayland_core.so` directly in-process via JNI when `su` is unavailable or disabled.

---

## Architecture & Flowchart

```mermaid
flowchart TD
    subgraph Container["Linux Container (u:r:droidspacesd:s0)"]
        App["Linux Apps / Steam / XWayland"]
        Compositor["Wayland Compositor (KDE / GNOME / Hyprland / niri)"]
        Proxy["wayshim-wayland-proxy"]
        App --> Compositor --> Proxy
    end

    Proxy -- "AF_UNIX + SCM_RIGHTS (wl_shm / AHB FD)" --> Core

    subgraph RootHost["WayshimRootHost (su + app_process, u:r:ksu:s0)"]
        NativeHost["Native (LocalTransport)"]
        Core["libwayland_core.so (Wayland Server + Vulkan/AHB)"]
        NativeHost --> Core
    end

    subgraph AndroidApp["Wayshim App (com.wayshim.wayland, untrusted_app)"]
        UI["MainActivity / SurfaceView + Input / Clipboard"]
        Provider["WayshimHostProvider (uid == 0 check)"]
        Client["WayshimHostClient (BinderTransport)"]
        UI --> Client
    end

    Provider -. "Binder Handshake" .- RootHost
    Client -- "Binder (Surface, SurfaceControl, TouchBatch, >256KiB Chunked Clipboard)" --> NativeHost
    Core -- "ASurfaceControl / ANativeWindow (Zero-Copy Scanout)" --> SF["Android SurfaceFlinger"]
```

---

## Prerequisites

### Runtime Environment
* **Android**: Android 11+ (`minSdk 30`, `targetSdk 37`), `arm64-v8a` device.
* **Root (`su`)**: KernelSU or Magisk (recommended for `WayshimRootHost` under `SELinux = Enforcing`).
* **Linux Container**: A running Linux rootfs/container with a Wayland compositor (KDE Plasma, GNOME, Hyprland, niri, etc.) and the Wayshim container runtime bridge.

### Build Environment (From Source)
* **JDK**: 17+
* **Android SDK**: `platforms;android-37`
* **Android NDK**: `29.0.13113456` (Gradle) / `r27c` (`scripts/build_wayland_android.sh`)
* **Linux Host Tools (WSL/Debian)**: `cmake`, `gcc`/`g++` (C++20 / C11), `wayland-scanner`

---

## Usage

### 1. Running on Device
1. Install the built APK (`app-plain-debug.apk` or release APK) on your Android device.
2. Launch **Wayshim** and **grant permanent Root (`su`) permission** when KernelSU/Magisk prompts.
3. Start your Linux container and Wayland desktop session (via `wayshim-session-start.sh`).
4. Wayshim automatically connects `WayshimRootHost` over Binder and presents frames to `SurfaceControl`.

### 2. Building & Testing from Source

* **Host `wayland_core` CTest (WSL/Linux)**:
  ```bash
  cmake -S wayland_core -B /tmp/build_wc_check -DCMAKE_BUILD_TYPE=Release
  cmake --build /tmp/build_wc_check -j8
  ctest --test-dir /tmp/build_wc_check --output-on-failure
  ```

* **Native JNI Host Tests (ASan + UBSan)**:
  ```bash
  bash consumers/wayshim_v5/android_consumer/app/src/test/native/run_native_tests.sh
  ```

* **Build Android `libwayland_core.so`**:
  ```bash
  bash scripts/build_wayland_android.sh
  ```

* **Run JVM Unit Tests & Build APK**:
  ```bash
  cd consumers/wayshim_v5/android_consumer
  ./gradlew testPlainDebugUnitTest assemblePlainDebug
  ```

---

## Recommendations

* **Grant `su` Permanently**: If a manual root prompt takes longer than 3 seconds on first launch, the initial handshake will time out and fall back to in-process JNI (with a 5-second retry cooldown). Granting `su` permanently allows `prewarmAsync` to connect in ~70 ms.
* **Keep Container Runtime in Sync**: Ensure `wayshim-wayland-proxy`, `wayshim-clipboard-bridge`, and `libinputgrab.so` in your container match the Wayshim consumer version.
* **Large Clipboard Payloads**: Clipboards larger than `256 KiB` are automatically split into chunked Binder transactions (up to `8 MiB`) to avoid Android's `~1 MiB` shared Binder transaction buffer limit without passing FDs back to `untrusted_app`.
* **No Extra SELinux Modules Needed**: When using `WayshimRootHost` (`su`), you do **not** need `setenforce 0` or external Magisk SELinux policy modules.

---

## Acknowledgements

* **[SuperTurtleDev/anland](https://github.com/SuperTurtleDev/anland)** — Original Anland project ("Protocol For Wayland run on android") that laid the foundation for this work.
* **[Wayland](https://wayland.freedesktop.org/)** — Core display protocol and ecosystem.
* **DroidSpaces** — Linux container runtime environment on Android.
* **[libffi](https://sourceware.org/libffi/)** — Foreign function interface used by Wayland dependencies.
* **Android NDK (`Vulkan`, `AHardwareBuffer`, `ASurfaceControl`, `AAudio`, `Camera2`)** — Low-latency graphics, audio, and camera primitives.
* **scrcpy / Termux:X11 / Shizuku** — Architectural inspiration for `app_process` hosting, Binder `Surface` transfer, and `ContentProvider` rendezvous patterns.
