#ifndef WAYLAND_CORE_CORE_STATE_HPP
#define WAYLAND_CORE_CORE_STATE_HPP

#include "wayland_core.h"
#include "../util/raii_ipc.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <wayland-server.h>

namespace wc {

struct FormatModifier {
    uint32_t format{0};
    uint64_t modifier{0};
};

struct DmabufPlane {
    UniqueFd fd{};
    uint32_t offset{0};
    uint32_t stride{0};
};

struct DmabufDesc {
    uint64_t uid{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t format{0};
    uint64_t modifier{0};
    uint32_t num_planes{0};
    bool y_invert{false};
    std::array<DmabufPlane, 4> planes{};
    wl_resource* buffer_res{nullptr};
};

struct PendingCommit {
    uint64_t buffer_uid{0};
    wl_resource* buffer_res{nullptr};
    const DmabufDesc* dmabuf{nullptr};
    int32_t damage_x{0};
    int32_t damage_y{0};
    int32_t damage_w{0};
    int32_t damage_h{0};
    bool full_damage{true};
    bool is_first_mapped_frame{false};
    wl_resource* release_res{nullptr};
    UniqueFd acquire_fence{};
    wl_list frame_callbacks{};

    PendingCommit() noexcept {
        wl_list_init(&frame_callbacks);
    }

    PendingCommit(const PendingCommit&) = delete;
    PendingCommit& operator=(const PendingCommit&) = delete;

    PendingCommit(PendingCommit&& other) noexcept
        : buffer_uid(other.buffer_uid),
          buffer_res(other.buffer_res),
          dmabuf(other.dmabuf),
          damage_x(other.damage_x),
          damage_y(other.damage_y),
          damage_w(other.damage_w),
          damage_h(other.damage_h),
          full_damage(other.full_damage),
          is_first_mapped_frame(other.is_first_mapped_frame),
          release_res(other.release_res),
          acquire_fence(std::move(other.acquire_fence)) {
        wl_list_init(&frame_callbacks);
        wl_list_insert_list(&frame_callbacks, &other.frame_callbacks);
        wl_list_init(&other.frame_callbacks);
        other.buffer_uid = 0;
        other.buffer_res = nullptr;
        other.dmabuf = nullptr;
        other.release_res = nullptr;
        other.is_first_mapped_frame = false;
    }

    PendingCommit& operator=(PendingCommit&& other) noexcept {
        if (this != &other) {
            buffer_uid = other.buffer_uid;
            buffer_res = other.buffer_res;
            dmabuf = other.dmabuf;
            damage_x = other.damage_x;
            damage_y = other.damage_y;
            damage_w = other.damage_w;
            damage_h = other.damage_h;
            full_damage = other.full_damage;
            is_first_mapped_frame = other.is_first_mapped_frame;
            release_res = other.release_res;
            acquire_fence = std::move(other.acquire_fence);

            wl_list_init(&frame_callbacks);
            wl_list_insert_list(&frame_callbacks, &other.frame_callbacks);
            wl_list_init(&other.frame_callbacks);

            other.buffer_uid = 0;
            other.buffer_res = nullptr;
            other.dmabuf = nullptr;
            other.release_res = nullptr;
            other.is_first_mapped_frame = false;
        }
        return *this;
    }

    ~PendingCommit() noexcept = default;
};

struct WindowSync {
    std::mutex mtx;
    std::condition_variable cv;
    bool done{false};
    wc_status_t status{WC_OK};
};

enum class CoreCommandType : uint8_t {
    kSetNativeWindow = 1,
    kResizeOutput = 2,
    kAdoptClientFd = 3,
    kResetInput = 4,
    kStop = 5,
    kSetSurfaceControl = 6,
    kWatchFd = 7,
    kUpdateWatchFd = 8,
    kUnwatchFd = 9,
    kDisconnectClient = 10,
    kSetOutputViewport = 11,
    kSetOutputScale = 12
};

/* 必须保持 TriviallyCopyable 以存入无锁 SpscRing */
struct CoreCommand {
    CoreCommandType type{CoreCommandType::kStop};
    bool hdr_enabled{false};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t dst_width{0};
    uint32_t dst_height{0};
    uint32_t refresh_mhz{0};
    int client_fd{-1};
    ANativeWindow* window{nullptr};
    ASurfaceControl* surface_control{nullptr};
    wc_fd_watch_t* fd_watch{nullptr};
    WindowSync* sync{nullptr};
};
static_assert(std::is_trivially_copyable_v<CoreCommand>,
              "CoreCommand must be trivially copyable for SpscRing");

class EglRenderer {
public:
    EglRenderer() noexcept = default;
    ~EglRenderer() noexcept;

    EglRenderer(const EglRenderer&) = delete;
    EglRenderer& operator=(const EglRenderer&) = delete;

    [[nodiscard]] bool init_display() noexcept;
    void bind_wakeup(WakeupEventFd* wakeup) noexcept;
    void configure_target(uint32_t width,
                          uint32_t height,
                          uint32_t refresh_mhz,
                          bool hdr_enabled = false) noexcept;
    [[nodiscard]] bool is_ready() const noexcept;
    [[nodiscard]] bool has_window() const noexcept;
    [[nodiscard]] bool can_export_dmabuf() const noexcept;
    [[nodiscard]] bool export_shared_dmabuf(uint64_t min_bytes,
                                            UniqueFd& out_fd,
                                            uint64_t& out_actual_bytes) noexcept;
    [[nodiscard]] std::vector<FormatModifier> query_dmabuf_formats() const noexcept;
    [[nodiscard]] wc_status_t set_window(ANativeWindow* window,
                                         uint32_t width,
                                         uint32_t height) noexcept;
    [[nodiscard]] wc_status_t set_surface_control(ASurfaceControl* surface_control,
                                                  ANativeWindow* window,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t dst_width,
                                                  uint32_t dst_height,
                                                  uint32_t refresh_mhz,
                                                  bool hdr_enabled) noexcept;
    void notify_output_resize(uint32_t width,
                              uint32_t height,
                              uint32_t refresh_mhz = 0) noexcept;
    void set_output_viewport(uint32_t dst_width, uint32_t dst_height) noexcept;
    void register_dmabuf_uid(uint64_t uid, int dmabuf_fd) noexcept;
    [[nodiscard]] bool try_direct_scanout(PendingCommit& commit) noexcept;
    [[nodiscard]] bool submit_vk_frame(PendingCommit& commit) noexcept;
    void drain_scanout_releases(class ExplicitSyncManager* sync_mgr) noexcept;
    [[nodiscard]] bool render_frame(const DmabufDesc& buf,
                                    int32_t damage_x,
                                    int32_t damage_y,
                                    int32_t damage_w,
                                    int32_t damage_h,
                                    bool full_damage,
                                    UniqueFd& out_release_fence) noexcept;
    [[nodiscard]] bool render_shm_frame(const uint8_t* data,
                                        uint32_t width,
                                        uint32_t height,
                                        uint32_t stride,
                                        uint32_t format) noexcept;
    void purge_buffer_uid(uint64_t uid) noexcept;
    void purge_all_images() noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class DmabufManager {
public:
    DmabufManager() noexcept = default;
    ~DmabufManager() noexcept;

    DmabufManager(const DmabufManager&) = delete;
    DmabufManager& operator=(const DmabufManager&) = delete;

    [[nodiscard]] bool init(wl_display* display,
                            EglRenderer* renderer,
                            std::vector<FormatModifier> formats) noexcept;
    [[nodiscard]] const DmabufDesc* lookup_buffer(wl_resource* buffer_res) const noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class ExplicitSyncManager {
public:
    ExplicitSyncManager() noexcept = default;
    ~ExplicitSyncManager() noexcept;

    ExplicitSyncManager(const ExplicitSyncManager&) = delete;
    ExplicitSyncManager& operator=(const ExplicitSyncManager&) = delete;

    [[nodiscard]] bool init(wl_display* display,
                            wl_event_loop* loop,
                            wc_core* core) noexcept;
    void set_pending_acquire_fence(wl_resource* surface_res, UniqueFd fence) noexcept;
    [[nodiscard]] UniqueFd take_pending_acquire_fence(wl_resource* surface_res) noexcept;
    void set_pending_release_resource(wl_resource* surface_res,
                                      wl_resource* release_res) noexcept;
    [[nodiscard]] wl_resource* take_pending_release_resource(wl_resource* surface_res) noexcept;
    void submit_frame(PendingCommit&& commit) noexcept;
    void watch_release_fence(wl_resource* buffer_res, UniqueFd release_fd) noexcept;
    void complete_buffer_release(wl_resource* buffer_res,
                                 wl_resource* release_res,
                                 UniqueFd release_fd) noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class XdgShellManager {
public:
    XdgShellManager() noexcept = default;
    ~XdgShellManager() noexcept;

    XdgShellManager(const XdgShellManager&) = delete;
    XdgShellManager& operator=(const XdgShellManager&) = delete;

    [[nodiscard]] bool init(wl_display* display,
                            wl_global* output_global,
                            DmabufManager* dmabuf,
                            ExplicitSyncManager* sync_mgr,
                            wc_core* core,
                            uint32_t width,
                            uint32_t height) noexcept;
    void request_resize(uint32_t width, uint32_t height) noexcept;
    void notify_frame_presented(uint32_t time_msec) noexcept;
    void on_vsync_wakeup() noexcept;
    void on_window_attached() noexcept;
    [[nodiscard]] wl_resource* active_surface() const noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class SeatManager {
public:
    SeatManager() noexcept = default;
    ~SeatManager() noexcept;

    SeatManager(const SeatManager&) = delete;
    SeatManager& operator=(const SeatManager&) = delete;

    [[nodiscard]] bool init(wl_display* display, wc_core* core) noexcept;
    void on_surface_mapped(wl_resource* surface_res) noexcept;
    void on_surface_destroyed(wl_resource* surface_res) noexcept;
    void handle_input(const wc_input_event_t& ev) noexcept;
    void reset_input_state() noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class TabletManager {
public:
    TabletManager() noexcept = default;
    ~TabletManager() noexcept;

    TabletManager(const TabletManager&) = delete;
    TabletManager& operator=(const TabletManager&) = delete;

    [[nodiscard]] bool init(wl_display* display, wc_core* core) noexcept;
    void on_surface_mapped(wl_resource* surface_res) noexcept;
    void on_surface_destroyed(wl_resource* surface_res) noexcept;
    [[nodiscard]] bool has_bound_seat() const noexcept;
    void handle_tablet_frame(const wc_input_event_t& ev) noexcept;
    void reset_input_state() noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class DataDeviceManager {
public:
    DataDeviceManager() noexcept = default;
    ~DataDeviceManager() noexcept;

    DataDeviceManager(const DataDeviceManager&) = delete;
    DataDeviceManager& operator=(const DataDeviceManager&) = delete;

    [[nodiscard]] bool init(wl_display* display,
                            wl_event_loop* loop,
                            wc_core* core) noexcept;
    void set_host_clipboard(std::string utf8) noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class TextInputManager {
public:
    TextInputManager() noexcept = default;
    ~TextInputManager() noexcept;

    TextInputManager(const TextInputManager&) = delete;
    TextInputManager& operator=(const TextInputManager&) = delete;

    [[nodiscard]] bool init(wl_display* display, wc_core* core) noexcept;
    void on_surface_mapped(wl_resource* surface_res) noexcept;
    void on_surface_destroyed(wl_resource* surface_res) noexcept;
    void set_window_focus(bool focused) noexcept;
    void commit_utf8(const std::string& utf8) noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

class ViewportManager {
public:
    ViewportManager() noexcept = default;
    ~ViewportManager() noexcept;

    ViewportManager(const ViewportManager&) = delete;
    ViewportManager& operator=(const ViewportManager&) = delete;

    [[nodiscard]] bool init(wl_display* display, wc_core* core) noexcept;
    void set_preferred_scale(uint32_t scale_120) noexcept;
    void on_client_disconnected() noexcept;

private:
    struct Impl;
    Impl* impl_{nullptr};
};

enum class TextPayloadKind : uint8_t {
    kTextInput = 1,
    kClipboard = 2
};

struct PendingTextPayload {
    TextPayloadKind kind{TextPayloadKind::kTextInput};
    std::string utf8{};
};

struct DisplayDestroyGuard {
    wl_display* display{nullptr};
    DisplayDestroyGuard() noexcept = default;
    DisplayDestroyGuard(const DisplayDestroyGuard&) = delete;
    DisplayDestroyGuard& operator=(const DisplayDestroyGuard&) = delete;
    ~DisplayDestroyGuard() noexcept {
        if (display != nullptr) {
            wl_display_destroy(display);
            display = nullptr;
        }
    }
};

}  // namespace wc

struct wc_core {
    wc_config_t config{};
    wc::DisplayDestroyGuard display_guard{};
    wl_display* display{nullptr};
    wl_event_loop* loop{nullptr};
    wl_global* output_global{nullptr};
    wl_global* subcompositor_global{nullptr};
    std::vector<wl_resource*> output_resources{};

    wl_client* active_client{nullptr};
    wl_listener client_created_listener{};
    wl_listener client_destroy_listener{};
    bool client_created_listener_active{false};
    uint64_t next_session_id{1};
    uint64_t active_session_id{0};
    std::atomic<int32_t> active_client_pid{-1};

    uint32_t output_width{0};
    uint32_t output_height{0};
    uint32_t output_refresh_mhz{0};
    uint32_t output_scale_120{120U};

    [[nodiscard]] static uint32_t logical_dim(uint32_t phys, uint32_t scale_120) noexcept {
        const uint32_t s = scale_120 > 0U ? scale_120 : 120U;
        const uint32_t val = (phys * 120U + (s / 2U)) / s;
        return val > 0U ? val : 1U;
    }

    [[nodiscard]] double inv_scale() const noexcept {
        if (output_scale_120 == 0U || output_scale_120 == 120U) {
            return 1.0;
        }
        return 120.0 / static_cast<double>(output_scale_120);
    }

    std::string socket_path{};
    std::string alloc_socket_path{};
    wc::UniqueFd alloc_listen_fd{};
    wl_event_source* alloc_listen_source{nullptr};

    wc::WakeupEventFd wakeup{};
    wl_event_source* wakeup_source{nullptr};
    std::mutex input_push_mtx{};
    wc::SpscRing<wc_input_event_t, 1024> input_ring{};
    std::mutex cmd_push_mtx{};
    wc::SpscRing<wc::CoreCommand, 64> cmd_ring{};
    std::mutex text_queue_mtx{};
    std::vector<wc::PendingTextPayload> text_queue{};

    std::thread loop_thread{};
    std::thread::id loop_thread_id{};
    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::vector<wc_fd_watch_t*> fd_watches{};

    wc::EglRenderer renderer{};
    wc::DmabufManager dmabuf_mgr{};
    wc::ExplicitSyncManager sync_mgr{};
    wc::XdgShellManager xdg_mgr{};
    wc::SeatManager seat_mgr{};
    wc::TabletManager tablet_mgr{};
    wc::DataDeviceManager data_device_mgr{};
    wc::TextInputManager text_input_mgr{};
    wc::ViewportManager viewport_mgr{};
};

#endif  // WAYLAND_CORE_CORE_STATE_HPP
