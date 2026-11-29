# AGENTS.md — Anland Core Engineering Specification & Tasks

本文档是 `wayland_core` 重构工程的**唯一事实来源（Single Source of Truth）**，涵盖编码铁律、模块边界、对外 C ABI 契约及第一期原子级开发任务（MT-01 ~ MT-08）。所有人类开发者与 AI 编码代理（含 Aider + 本地模型）必须严格遵照执行。

---

## 第一部分：编码铁律与编译门禁

### 1. 物理隔离边界（硬性禁止依赖）
- **`wayland_core/` 是完全独立的子系统**：
  - **严禁**在 `wayland_core/` 中 `#include` 任何旧目录头文件：`common/`、`libdisplay_consumer/`、`libdisplay_producer/`、`producers/`、`consumers/anland_v5/.../jni/anw_hidden.h`。
  - 对外仅暴露 `wayland_core/include/wayland_core.h` 纯 C11 ABI 头文件；禁止在 `wayland_core.h` 中出现 C++ 关键字、`std::` 类型、`wayland-server.h` 或 `EGL/` 头文件。

### 2. 编译器标准与构建门禁（Zero-Warning Gate）
- C++ 代码使用 **C++20**（`-std=c++20`），C 接口与协议生成胶水使用 **C11**（`-std=c11`）。
- 强制开启以下编译警告与限制：
  ```text
  -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion
  ```
  - 核心库禁用异常与 RTTI：`-fno-exceptions -fno-rtti`。
- **任何微任务交付前，必须通过以下命令验证（零警告、零错误）**：
  ```bash
  cmake -S wayland_core -B build_wc_check -DCMAKE_BUILD_TYPE=Release
  cmake --build build_wc_check -j$(nproc)
  ctest --test-dir build_wc_check --output-on-failure
  ```

### 3. 绝对零轮询铁律（Zero-Polling Policy）
- **严禁出现以下阻塞/忙等/轮询 API**：
  - `usleep`、`sleep`、`nanosleep`、`std::this_thread::sleep_for`、`std::this_thread::sleep_until`
  - 在工作线程中使用固定毫秒超时循环（如 `poll(..., 100)` / `epoll_wait(..., 250)`）做状态探测或重连退避
- **事件驱动唯一法则**：
  - 后台核心线程仅阻塞于 `wl_event_loop_dispatch(loop, -1)`（无限等待 `epoll`）。
  - 跨线程通信（UI 线程 $\to$ Core 线程）仅允许 **Wait-free SPSC 环形队列 + `eventfd`**。
  - GPU 同步等待（`sync_file`）只能通过 `wl_event_loop_add_fd(..., WL_EVENT_READABLE, ...)` 异步回调触发，**严禁调用阻塞的 `sync_wait()` 或 `eglClientWaitSyncKHR(..., EGL_FOREVER_KHR)`**。

### 4. 严禁全局可变静态状态（No Global Mutable State）
- 严禁定义全局或文件作用域的可变静态变量（如 `static struct xxx g_state;`、`static int g_fd = -1;`）。
- 除只读 `constexpr` 常量表外，一切运行时状态必须封装在实例对象（`wc_core` 等）中，支持确定性创建与销毁。

### 5. 严格 RAII 与 FD 所有权铁律
- **禁止在长期结构体中持有裸 `int fd`**，统一使用 `wc::UniqueFd`（不可拷贝、仅可移动，析构自动 `close()`，复制使用 `F_DUPFD_CLOEXEC`）。
- `EGLImageKHR` 与 `EGLSyncKHR` 必须由 RAII 包装类持有，销毁前检查 `EGLDisplay != EGL_NO_DISPLAY`。
- 所有 Wayland `wl_resource` 必须绑定 `destroy` 回调，在 `wl_client` 异常断连时自动释放关联的 `UniqueFd` 与缓存槽位。
- 所有创建的 Socket / Pipe / `eventfd` 必须设置 `CLOEXEC` 与 `O_NONBLOCK`，读写正确处理 `EAGAIN` / `EWOULDBLOCK` / `EINTR`。

### 6. 禁用 API 红线
- **禁止**引入 `ANativeWindowBuffer` 私有结构体或 `dlsym` 获取未公开系统符号（如 `ANativeWindow_dequeueBuffer`）。
- **禁止** `sprintf` / `strcpy` / `strcat`（统一用 `snprintf` / `std::string_view` / 显式边界检查）。
- **禁止**忽略关键系统调用/EGL 返回值（`write(eventfd)`、`dup`、`eglCreateImageKHR`、`wl_event_loop_add_fd` 必须检查失败并回滚）。

---

## 第二部分：目录结构与对外 C ABI 契约

### 1. 目标目录结构
```text
wayland_core/
├── CMakeLists.txt
├── include/
│   └── wayland_core.h
├── protocols/
│   ├── xdg-shell.xml
│   ├── linux-dmabuf-unstable-v1.xml
│   └── linux-explicit-synchronization-unstable-v1.xml
└── src/
    ├── util/
    │   └── raii_ipc.hpp
    ├── core/
    │   ├── core_state.hpp
    │   └── event_loop.cpp
    ├── wayland/
    │   ├── xdg_shell.cpp
    │   ├── dmabuf.cpp
    │   └── explicit_sync.cpp
    ├── graphics/
    │   └── egl_renderer.cpp
    └── tests/
        └── core_smoke_test.cpp
```

### 2. `wayland_core/include/wayland_core.h` 完整契约
```c
#ifndef WAYLAND_CORE_H
#define WAYLAND_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ANativeWindow ANativeWindow;
typedef struct wc_core wc_core_t;

typedef enum wc_status {
    WC_OK = 0,
    WC_ERR_INVALID_ARG = -1,
    WC_ERR_NO_MEM = -2,
    WC_ERR_IO = -3,
    WC_ERR_STATE = -4,
    WC_ERR_QUEUE_FULL = -5,
    WC_ERR_EGL = -6
} wc_status_t;

typedef enum wc_disconnect_reason {
    WC_DISCONNECT_EOF = 0,
    WC_DISCONNECT_PROTOCOL_ERROR = 1,
    WC_DISCONNECT_IO_ERROR = 2,
    WC_DISCONNECT_SERVER_STOP = 3
} wc_disconnect_reason_t;

typedef enum wc_input_type {
    WC_INPUT_KEY = 1,
    WC_INPUT_POINTER_MOTION = 2,
    WC_INPUT_POINTER_MOTION_ABS = 3,
    WC_INPUT_POINTER_BUTTON = 4,
    WC_INPUT_POINTER_AXIS = 5,
    WC_INPUT_TOUCH_DOWN = 6,
    WC_INPUT_TOUCH_UP = 7,
    WC_INPUT_TOUCH_MOTION = 8,
    WC_INPUT_TOUCH_FRAME = 9,
    WC_INPUT_TOUCH_CANCEL = 10,
    WC_INPUT_TABLET_FRAME = 11,
    WC_INPUT_FOCUS = 12
} wc_input_type_t;

typedef struct wc_input_event {
    wc_input_type_t type;
    uint32_t time_msec;
    int32_t code;
    int32_t value;
    float x;
    float y;
    float dx_unaccel;
    float dy_unaccel;
    float axis_value;
    int32_t discrete;
    struct {
        uint32_t tool_id;
        uint32_t tool_type;
        uint32_t capabilities;
        uint32_t flags;
        uint32_t buttons;
        float pressure;
        float tilt_x;
        float tilt_y;
        float distance;
    } tablet;
} wc_input_event_t;

typedef struct wc_callbacks {
    void (*on_client_connected)(void *userdata, uint64_t session_id);
    void (*on_client_disconnected)(void *userdata, uint64_t session_id,
                                   wc_disconnect_reason_t reason);
    void (*on_first_frame)(void *userdata, uint32_t width, uint32_t height);
    void (*on_pointer_constraint)(void *userdata, bool active);
    void (*on_text_input_state)(void *userdata, bool active);
    void (*on_clipboard_text)(void *userdata, const char *utf8, size_t len);
    void (*on_fatal_error)(void *userdata, wc_status_t err, const char *msg);
} wc_callbacks_t;

typedef struct wc_config {
    int initial_listen_fd;
    const char *socket_path;
    uint32_t width_px;
    uint32_t height_px;
    uint32_t refresh_mhz;
    int32_t physical_width_mm;
    int32_t physical_height_mm;
    wc_callbacks_t callbacks;
    void *userdata;
} wc_config_t;

wc_core_t *wc_create(const wc_config_t *cfg);
void wc_destroy(wc_core_t *core);
wc_status_t wc_start(wc_core_t *core);
void wc_stop(wc_core_t *core);

wc_status_t wc_set_native_window(wc_core_t *core, ANativeWindow *window,
                                 uint32_t width, uint32_t height,
                                 uint32_t refresh_mhz);
wc_status_t wc_resize_output(wc_core_t *core, uint32_t width, uint32_t height,
                             uint32_t refresh_mhz);
wc_status_t wc_adopt_client_fd(wc_core_t *core, int client_fd);

wc_status_t wc_post_input(wc_core_t *core, const wc_input_event_t *ev);
wc_status_t wc_post_text_utf8(wc_core_t *core, const char *utf8, size_t len);
wc_status_t wc_post_clipboard_utf8(wc_core_t *core, const char *utf8, size_t len);
wc_status_t wc_reset_input_state(wc_core_t *core);

#ifdef __cplusplus
}
#endif

#endif /* WAYLAND_CORE_H */
```

---

## 第三部分：第一期工程原子级微任务清单（MT-01 ~ MT-08）

> **目标**：搭通 `epoll` 主循环 + `xdg-shell` 单全屏状态机 + `dmabuf` 零拷贝上屏 + `sync_file` 双向显式同步闭环。
> **构建前置**：`wayland_core/CMakeLists.txt` 需通过 `wayland-scanner` 从 `protocols/` 生成 `xdg-shell-server-protocol.{h,c}`、`linux-dmabuf-unstable-v1-server-protocol.{h,c}`、`linux-explicit-synchronization-unstable-v1-server-protocol.{h,c}`，并链接 `wayland-server`、`EGL`、`GLESv3`、`android`、`log`。

### MT-01：创建公共 C ABI 头文件
- **目标文件**：`wayland_core/include/wayland_core.h`
- **依赖头文件**：`<stdbool.h>`、`<stddef.h>`、`<stdint.h>`
- **输入/输出签名**：完整写入第二部分第 2 节定义的枚举、结构体与 11 个 `wc_*` 函数声明。
- **核心逻辑步骤**：添加头文件保护与 `extern "C"`，确保纯 C11 兼容且不引入任何平台内部头或 C++ 类型。
- **验收标准**：`cc -std=c11 -Wall -Wextra -Werror -pedantic -fsyntax-only` 与 `c++ -std=c++20 -Wall -Wextra -Werror -pedantic -fsyntax-only` 零警告通过。

### MT-02：实现 RAII 文件描述符与无锁 SPSC 原语
- **目标文件**：`wayland_core/src/util/raii_ipc.hpp`
- **依赖头文件**：`<atomic>`、`<array>`、`<cstddef>`、`<cstdint>`、`<type_traits>`、`<utility>`、`<unistd.h>`、`<fcntl.h>`、`<sys/eventfd.h>`、`<errno.h>`
- **输入/输出签名**：
  - `wc::UniqueFd`（构造、移动、禁拷贝、`~UniqueFd()`、`get()`、`valid()`、`release()`、`reset(int)`、`dup_cloexec()`）
  - `wc::SpscRing<T, Capacity>`（`push(const T&)`、`pop(T&)`、`empty()`、`clear()`）
  - `wc::WakeupEventFd`（`init()`、`fd()`、`notify()`、`drain()`）
- **核心逻辑步骤**：
  1. `UniqueFd` 在析构与 `reset` 时自动关闭 `>= 0` 的 fd；`dup_cloexec()` 使用 `fcntl(fd_, F_DUPFD_CLOEXEC, 0)`。
  2. `SpscRing` 用 `alignas(64) std::atomic<size_t>` 维护 `head_`/`tail_`，使用 `acquire`/`release` 语义实现无锁读写。
  3. `WakeupEventFd` 使用 `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)`；`notify()` 用 `atomic<bool> armed_` 合并重复唤醒；`drain()` 清空标志并循环读至 `EAGAIN`（跳过 `EINTR`）。
- **验收标准**：`-std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti` 编译通过；单测验证 10 万次多线程 `SpscRing` 传输零丢失、无 fd 泄漏。

### MT-03：定义内部核心模块接口与跨模块状态契约
- **目标文件**：`wayland_core/src/core/core_state.hpp`
- **依赖头文件**：`"wayland_core.h"`、`"../util/raii_ipc.hpp"`、`<wayland-server.h>`、`<cstdint>`、`<vector>`
- **输入/输出签名**：
  - `wc::DmabufPlane`、`wc::DmabufDesc`（含自增 `uint64_t uid` 与 `UniqueFd planes[4]`）
  - `wc::FormatModifier { uint32_t format; uint64_t modifier; }`
  - `wc::PendingCommit`（含 `buffer_uid`、`wl_resource* buffer_res`、`const DmabufDesc* dmabuf`、帧回调列表、`wl_resource* release_res`、`UniqueFd acquire_fence`）
  - `wc::CoreCommand`（`SET_NATIVE_WINDOW`、`RESIZE_OUTPUT`、`ADOPT_CLIENT_FD`、`RESET_INPUT`、`STOP`）
  - 前向/接口类：`XdgShellManager`、`DmabufManager`、`ExplicitSyncManager`、`EglRenderer` 及 `struct wc_core` 完整布局。
- **核心逻辑步骤**：确定所有内部模块的构造函数、析构函数、回调钩子与状态结构体；确保 `fd` 跨模块传递全部通过 `UniqueFd` 右值移交。
- **验收标准**：任意仅 `#include "core_state.hpp"` 的测试单元在 `-Wall -Wextra -Werror -fno-exceptions -fno-rtti` 下零警告编译通过。

### MT-04：实现 `epoll` 主循环、C ABI 与热重连熔断器
- **目标文件**：`wayland_core/src/core/event_loop.cpp`
- **依赖头文件**：`"core_state.hpp"`、`<sys/socket.h>`、`<sys/un.h>`、`<thread>`、`<mutex>`、`<condition_variable>`
- **输入/输出签名**：实现 `wayland_core.h` 中 `wc_create`、`wc_destroy`、`wc_start`、`wc_stop`、`wc_set_native_window`、`wc_resize_output`、`wc_adopt_client_fd`、`wc_post_input`、`wc_reset_input_state`、`wc_post_text_utf8`、`wc_post_clipboard_utf8`。
- **核心逻辑步骤**：
  1. `wc_create` 创建 `wl_display`、绑定 `wl_output` 及各协议管理器，监听 `initial_listen_fd` 或绑定 `socket_path`。
  2. `wc_start` 注册 `WakeupEventFd` 到 `wl_event_loop_add_fd` 并启动唯一后台线程循环调用 `wl_display_flush_clients` + `wl_event_loop_dispatch(loop, -1)`。
  3. 命令回调处理 `SET_NATIVE_WINDOW`（同步通知调用线程 `EGLSurface` 已安全切换）、`RESIZE_OUTPUT`（更新 `wl_output` 并触发 `XdgShellManager::request_resize`）、`ADOPT_CLIENT_FD`（`wl_client_create` + 挂载 destroy listener）。
  4. 客户端 `destroy` 熔断回调：依次重置 `ExplicitSyncManager`、`XdgShellManager`、`EglRenderer` 缓存，释放客户端引用并通知 `on_client_disconnected`，保持 socket 持续监听热重连。
- **验收标准**：测试客户端建立连接后 `kill -9` 强杀，核心无崩溃无阻塞，触发断开回调并能立即接受下一客户端连接。

### MT-05：实现 `wl_compositor` 与 `xdg-shell` 单全屏状态机
- **目标文件**：`wayland_core/src/wayland/xdg_shell.cpp`
- **依赖头文件**：`"../core/core_state.hpp"`、`"xdg-shell-server-protocol.h"`
- **输入/输出签名**：`XdgShellManager` 全部成员方法（`bind_compositor`、`bind_xdg_wm_base`、`request_resize`、`on_client_disconnected`、`notify_frame_presented`）。
- **核心逻辑步骤**：
  1. 实现 `wl_compositor`（`create_surface`、`create_region`）、`wl_surface`（双缓冲 `pending`/`committed`、`frame` 回调链表收集、`commit` 触发状态推进）。
  2. 实现 `xdg_wm_base`（`ping`/`pong`）、`xdg_surface`（`ack_configure` 校验）、`xdg_toplevel`（强制单全屏状态 `XDG_TOPLEVEL_STATE_FULLSCREEN | XDG_TOPLEVEL_STATE_ACTIVATED`，忽略客户端擅自调整窗口大小的请求）。
  3. 首次无 buffer `commit` 立即下发初始 `configure`；收到有效 buffer `commit` 且 `ack_configure` 匹配后，投递 `PendingCommit` 至 `ExplicitSyncManager::submit_frame`，首帧触发 `on_first_frame`。
  4. `notify_frame_presented` 批量触发帧回调 `wl_callback_send_done` 并销毁回调资源。
- **验收标准**：客户端发送 `get_xdg_surface -> get_toplevel -> commit(null)` 后立即收到含 `FULLSCREEN | ACTIVATED` 的 `configure` 序列号。

### MT-06：实现 `zwp_linux_dmabuf_v1` 与 RAII Buffer 托管
- **目标文件**：`wayland_core/src/wayland/dmabuf.cpp`
- **依赖头文件**：`"../core/core_state.hpp"`、`"linux-dmabuf-unstable-v1-server-protocol.h"`、`<drm_fourcc.h>`
- **输入/输出签名**：`DmabufManager` 全部成员方法（`init_supported_formats`、`bind_dmabuf`、`lookup_buffer`、`on_client_disconnected`）。
- **核心逻辑步骤**：
  1. 绑定 `zwp_linux_dmabuf_v1`（v3/v4）时广播支持的格式/modifier 表（如 `ARGB8888`/`XRGB8888`/`ABGR8888` + `LINEAR`/`QCOM_COMPRESSED`）。
  2. `params.add` 校验 `plane_idx < 4` 后立即用 `UniqueFd` 托管传入 fd；失败时发协议错误并自动析构关闭 fd。
  3. `create`/`create_immed` 校验尺寸/stride 并生成单调递增 `uint64_t uid`，创建 `wl_buffer` 并绑定销毁回调。
  4. `wl_buffer` 销毁时移除 `DmabufDesc`、关闭所有平面 `UniqueFd`，并调用 `EglRenderer::purge_buffer_uid(uid)` 驱逐对应 `EGLImageKHR`。
- **验收标准**：非法 `plane_idx` 或重复添加 plane 时客户端收到协议错误且服务端 `/proc/self/fd` 数量无增长。

### MT-07：实现 `zwp_linux_explicit_synchronization_v1` 双向异步栅栏
- **目标文件**：`wayland_core/src/wayland/explicit_sync.cpp`
- **依赖头文件**：`"../core/core_state.hpp"`、`"linux-explicit-synchronization-unstable-v1-server-protocol.h"`、`<poll.h>`
- **输入/输出签名**：`ExplicitSyncManager` 全部成员方法（`bind_explicit_sync`、`submit_frame`、`watch_release_fence`、`on_client_disconnected`）。
- **核心逻辑步骤**：
  1. 实现 `set_acquire_fence(fd)`（立即转交 `UniqueFd` 至 `wl_surface` pending 状态）与 `get_release(id)`（创建 `zwp_linux_buffer_release_v1` 资源）。
  2. `submit_frame`（MailBox 最新帧替换）：若存在未触发渲染的旧等待监听器，立即 `wl_event_source_remove` 并对旧帧发出 `immediate_release` 或 `wl_buffer_send_release`；新帧若有未就绪 `acquire_fence`，通过 `wl_event_loop_add_fd(..., WL_EVENT_READABLE)` 异步等待，**严禁阻塞等待**。
  3. 渲染器返回后：有显式 release 资源且 `release_fence` 有效则发 `fenced_release(fd)` 并销毁资源（否则 `immediate_release`）；无显式 release 资源则将 `release_fence` 注册至 `wl_event_loop_add_fd`，待 `WL_EVENT_READABLE` 后异步发送 `wl_buffer_send_release`。
- **验收标准**：以未触发的管道/`eventfd` 模拟 `acquire_fence`，连续提交两帧时旧帧立即释放且主循环零阻塞；栅栏变可读后立即触发渲染回调。

### MT-08：实现 `EGLImageKHR` 缓存池与 `ANativeWindow` 零拷贝渲染器
- **目标文件**：`wayland_core/src/graphics/egl_renderer.cpp`
- **依赖头文件**：`"../core/core_state.hpp"`、`<EGL/egl.h>`、`<EGL/eglext.h>`、`<GLES3/gl3.h>`、`<GLES2/gl2ext.h>`、`<android/native_window.h>`
- **输入/输出签名**：`EglRenderer` 全部成员方法（`init_display`、`query_dmabuf_formats`、`set_window`、`render_frame`、`purge_buffer_uid`、`purge_all_images`）。
- **核心逻辑步骤**：
  1. `init_display` 初始化 `EGL_DEFAULT_DISPLAY`、GLES3 `EGLContext` 并解析 `eglCreateImageKHR`、`glEGLImageTargetTexture2DOES`、`eglCreateSyncKHR`、`eglDupNativeFenceFDANDROID`、`eglQueryDmaBufFormatsEXT`、`eglQueryDmaBufModifiersEXT`。
  2. `set_window` 解绑并销毁旧 `EGLSurface`；当 `win != nullptr` 时创建新 `EGLSurface` 并编译全屏三角形 + `GL_OES_EGL_image_external_essl3` 着色器。
  3. 维护 32 槽位 `uid -> EGLImageKHR` LRU 缓存池（使用 `EGL_LINUX_DMA_BUF_EXT` 导入平面 fd 与 modifier）。
  4. `render_frame` 绑定纹理执行满屏绘制，通过 `EGL_SYNC_NATIVE_FENCE_ANDROID` + `eglDupNativeFenceFDANDROID` 导出 `UniqueFd out_release_fence`，随后调用 `eglSwapBuffers` 并销毁 `EGLSyncKHR`。
  5. 析构与 `purge_all_images` 确定性清理全部 `EGLImageKHR`、GL 对象、`EGLSurface`、`EGLContext` 与 `EGLDisplay`。
- **验收标准**：NDK (`arm64-v8a`, `android-30`) `-std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti` 编译链接 `libwayland_core.so` 零警告通过；`readelf -d` 确认无任何旧私有库依赖且仅导出 `wc_*` 符号。