#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "protocol_types.hpp"

namespace wl_proxy {

class UniqueFd {
public:
    UniqueFd() noexcept = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }

    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;

    UniqueFd(UniqueFd&& other) noexcept : fd_(other.release()) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }

    int release() noexcept {
        int f = fd_;
        fd_ = -1;
        return f;
    }

    void reset(int new_fd = -1) noexcept;

private:
    int fd_ = -1;
};

struct OutChunk {
    std::vector<uint8_t> bytes;
    std::vector<UniqueFd> fds;
    size_t offset = 0;
};

struct Endpoint {
    UniqueFd fd;
    std::vector<uint8_t> recv_buf;
    std::deque<UniqueFd> recv_fds;
    std::vector<uint8_t> fast_tx;
    size_t fast_tx_offset = 0;
    std::deque<OutChunk> send_queue;
    bool epoll_out_armed = false;
    bool closed = false;

    void queue_message(const uint8_t* data, size_t len, std::vector<UniqueFd>&& fds);
    void queue_message_no_fds(const uint8_t* data, size_t len);
    [[nodiscard]] bool has_pending_writes() const noexcept {
        return fast_tx_offset < fast_tx.size() || !send_queue.empty();
    }
};

struct DamageRect {
    int32_t x = 0;
    int32_t y = 0;
    int32_t w = 0;
    int32_t h = 0;
    bool is_buffer_coords = true;
};

struct ProxyObj;

struct PendingSurfaceState {
    bool has_attach = false;
    ProxyObj* buffer = nullptr;
    int32_t x = 0;
    int32_t y = 0;
    std::vector<DamageRect> damages;
    std::vector<uint32_t> frame_cbs;

    void clear() noexcept {
        has_attach = false;
        buffer = nullptr;
        x = 0;
        y = 0;
        damages.clear();
        frame_cbs.clear();
    }
};

struct SurfaceState {
    uint32_t client_id = 0;
    uint32_t server_id = 0;
    bool is_subsurface = false;
    bool pending_configure = false;
    bool ack_configure_pending_commit = false;
    bool has_buffer_committed = false;
    bool downstream_frame_pending = false;
    uint32_t downstream_frame_cb_server_id = 0;

    PendingSurfaceState pending;
    PendingSurfaceState coalesced;
    std::vector<uint32_t> inflight_client_cbs;
};

struct BufferState {
    uint32_t client_id = 0;
    uint32_t server_id = 0;
    bool client_destroyed = false;
    bool held_by_proxy = false;
    bool held_by_server = false;
};

struct ProxyObj {
    uint32_t owner_key = 0;
    uint32_t client_id = 0;
    uint32_t server_id = 0;
    const InterfaceDesc* iface = nullptr;

    // Optional role states (owned by ProxyObj)
    std::unique_ptr<SurfaceState> surface;
    std::unique_ptr<BufferState> buffer;
    uint32_t xdg_surface_target_server_id = 0;  // for xdg_surface -> wl_surface
    uint32_t callback_surface_server_id = 0;    // for proxy-owned downstream wl_callback -> wl_surface
};

struct ProxyStats {
    uint64_t frames_received = 0;
    uint64_t frames_forwarded = 0;
    uint64_t frames_coalesced = 0;
    uint64_t early_releases = 0;
};

class ProxyConn {
public:
    ProxyConn(int epoll_fd, UniqueFd client_fd, UniqueFd server_fd);
    ~ProxyConn();

    ProxyConn(const ProxyConn&) = delete;
    ProxyConn& operator=(const ProxyConn&) = delete;

    [[nodiscard]] int client_fd() const noexcept { return client_.fd.get(); }
    [[nodiscard]] int server_fd() const noexcept { return server_.fd.get(); }
    [[nodiscard]] bool is_dead() const noexcept { return dead_; }
    [[nodiscard]] const ProxyStats& stats() const noexcept { return stats_; }

    void on_epoll_event(int fd, uint32_t events);

private:
    bool read_endpoint(Endpoint& ep);
    bool flush_endpoint(Endpoint& ep);
    void update_epoll_out(Endpoint& ep);

    bool process_client_messages();
    bool process_server_messages();

    bool handle_client_message(const uint8_t* msg, size_t len);
    bool handle_server_message(const uint8_t* msg, size_t len);

    bool forward_generic(
        Endpoint& dst,
        Endpoint& src,
        const uint8_t* msg,
        size_t len,
        const MessageDesc& desc,
        bool client_to_server,
        ProxyObj* target_obj);

    uint32_t alloc_server_id() noexcept;
    uint32_t alloc_client_server_id() noexcept;

    static constexpr uint32_t kFastIdLimit = 4096u;
    [[nodiscard]] ProxyObj* find_client_obj(uint32_t id) const noexcept;
    void set_client_obj(uint32_t id, ProxyObj* obj);
    void erase_client_obj(uint32_t id) noexcept;
    [[nodiscard]] ProxyObj* find_server_obj(uint32_t id) const noexcept;
    void set_server_obj(uint32_t id, ProxyObj* obj);
    void erase_server_obj(uint32_t id) noexcept;

    void send_wl_display_delete_id(uint32_t client_id);
    void send_wl_buffer_release(uint32_t client_buf_id);
    void send_wl_buffer_destroy_to_server(uint32_t server_buf_id);
    void send_wl_callback_done_and_delete(uint32_t client_cb_id, uint32_t callback_data);

    void flush_coalesced_to_server(SurfaceState& surf);
    void commit_state_to_server(SurfaceState& surf, PendingSurfaceState& state);
    void release_buffer_from_proxy(ProxyObj* buf_obj);
    void destroy_proxy_obj_client_side(ProxyObj* obj);
    void maybe_reclaim_obj(ProxyObj* obj);

    int epoll_fd_ = -1;
    Endpoint client_;
    Endpoint server_;
    bool dead_ = false;

    uint32_t next_server_id_ = 2;
    uint32_t next_client_server_id_ = 0xFF000000u;

    std::unordered_map<uint32_t, std::unique_ptr<ProxyObj>> objects_owner_;
    std::vector<ProxyObj*> fast_client_objs_;
    std::vector<ProxyObj*> fast_server_objs_;
    std::unordered_map<uint32_t, ProxyObj*> client_to_obj_;
    std::unordered_map<uint32_t, ProxyObj*> server_to_obj_;
    uint32_t next_owner_key_ = 1;

    ProxyStats stats_{};
    uint32_t downstream_frames_pending_ = 0;
    bool sync_barrier_needed_ = true;
};

class ProxyServer {
public:
    ProxyServer() = default;
    ~ProxyServer();

    ProxyServer(const ProxyServer&) = delete;
    ProxyServer& operator=(const ProxyServer&) = delete;

    bool init(const std::string& listen_path, const std::string& upstream_path);
    int run();
    void request_stop() noexcept;

private:
    bool accept_one();
    void remove_dead_conns();

    UniqueFd epoll_fd_;
    UniqueFd listen_fd_;
    UniqueFd stop_event_fd_;
    std::string listen_path_;
    std::string upstream_path_;
    std::vector<std::unique_ptr<ProxyConn>> conns_;
    bool stop_requested_ = false;
};

}  // namespace wl_proxy
