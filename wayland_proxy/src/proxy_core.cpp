#include "proxy_core.hpp"
#include "protocol_table.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace wl_proxy {

namespace {

constexpr size_t kMaxFdsPerSend = 28;
constexpr size_t kMaxDamageRects = 16;

uint32_t read_u32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

int32_t read_i32(const uint8_t* p) noexcept {
    int32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void write_u32(uint8_t* p, uint32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

void write_i32(uint8_t* p, int32_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

size_t align4(size_t n) noexcept {
    return (n + 3u) & ~size_t{3u};
}

const InterfaceDesc* lookup_iface(std::string_view name) noexcept {
    return find_interface(name, generated::kInterfaces, generated::kInterfaceCount);
}

bool set_nonblock_cloexec(int fd) noexcept {
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0 || fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
        return false;
    }
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        return false;
    }
    return true;
}

bool epoll_ctl_mod(int epoll_fd, int fd, uint32_t events) noexcept {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    return epoll_ctl(epoll_fd, EPOLL_CTL_MOD, fd, &ev) == 0;
}

bool epoll_ctl_add(int epoll_fd, int fd, uint32_t events) noexcept {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    return epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &ev) == 0;
}

void epoll_ctl_del(int epoll_fd, int fd) noexcept {
    if (epoll_fd >= 0 && fd >= 0) {
        (void)epoll_ctl(epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
    }
}

void append_damage_rects(std::vector<DamageRect>& dst, const DamageRect& r) {
    if (dst.size() >= kMaxDamageRects) {
        dst.clear();
        dst.push_back(DamageRect{0, 0, INT32_MAX, INT32_MAX, true});
        return;
    }
    if (dst.size() == 1 && dst[0].w == INT32_MAX && dst[0].h == INT32_MAX) {
        return;
    }
    dst.push_back(r);
}

}  // namespace

void UniqueFd::reset(int new_fd) noexcept {
    if (fd_ >= 0) {
        (void)close(fd_);
    }
    fd_ = new_fd;
}

void Endpoint::queue_message_no_fds(const uint8_t* data, size_t len) {
    if (closed || len == 0) {
        return;
    }
    if (send_queue.empty() && fast_tx.size() + len <= 65536u) {
        fast_tx.insert(fast_tx.end(), data, data + len);
        return;
    }
    if (!send_queue.empty() && send_queue.back().offset == 0 && send_queue.back().fds.empty() &&
        send_queue.back().bytes.size() + len <= 65536u) {
        auto& back = send_queue.back().bytes;
        back.insert(back.end(), data, data + len);
        return;
    }
    OutChunk chunk;
    chunk.bytes.assign(data, data + len);
    send_queue.push_back(std::move(chunk));
}

void Endpoint::queue_message(const uint8_t* data, size_t len, std::vector<UniqueFd>&& fds) {
    if (closed || len == 0) {
        return;
    }
    if (fds.empty()) {
        queue_message_no_fds(data, len);
        return;
    }
    OutChunk chunk;
    chunk.bytes.assign(data, data + len);
    chunk.fds = std::move(fds);
    send_queue.push_back(std::move(chunk));
}

ProxyConn::ProxyConn(int epoll_fd, UniqueFd client_fd, UniqueFd server_fd)
    : epoll_fd_(epoll_fd),
      fast_client_objs_(kFastIdLimit, nullptr),
      fast_server_objs_(kFastIdLimit, nullptr) {
    client_.fd = std::move(client_fd);
    server_.fd = std::move(server_fd);
    client_.recv_buf.reserve(65536u);
    client_.fast_tx.reserve(65536u);
    server_.recv_buf.reserve(65536u);
    server_.fast_tx.reserve(65536u);

    int buf_sz = 262144;
    (void)setsockopt(client_.fd.get(), SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(client_.fd.get(), SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(server_.fd.get(), SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(server_.fd.get(), SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

    if (!epoll_ctl_add(epoll_fd_, client_.fd.get(), EPOLLIN | EPOLLRDHUP) ||
        !epoll_ctl_add(epoll_fd_, server_.fd.get(), EPOLLIN | EPOLLRDHUP)) {
        dead_ = true;
        return;
    }

    // Register wl_display (id = 1) on both sides.
    auto disp_obj = std::make_unique<ProxyObj>();
    disp_obj->owner_key = next_owner_key_++;
    disp_obj->client_id = 1u;
    disp_obj->server_id = 1u;
    disp_obj->iface = lookup_iface("wl_display");
    ProxyObj* raw = disp_obj.get();
    objects_owner_.emplace(disp_obj->owner_key, std::move(disp_obj));
    set_client_obj(1u, raw);
    set_server_obj(1u, raw);
}

ProxyObj* ProxyConn::find_client_obj(uint32_t id) const noexcept {
    if (id < kFastIdLimit) {
        return fast_client_objs_[id];
    }
    auto it = client_to_obj_.find(id);
    return (it != client_to_obj_.end()) ? it->second : nullptr;
}

void ProxyConn::set_client_obj(uint32_t id, ProxyObj* obj) {
    if (id < kFastIdLimit) {
        fast_client_objs_[id] = obj;
    } else {
        client_to_obj_[id] = obj;
    }
}

void ProxyConn::erase_client_obj(uint32_t id) noexcept {
    if (id < kFastIdLimit) {
        fast_client_objs_[id] = nullptr;
    } else {
        client_to_obj_.erase(id);
    }
}

ProxyObj* ProxyConn::find_server_obj(uint32_t id) const noexcept {
    if (id < kFastIdLimit) {
        return fast_server_objs_[id];
    }
    auto it = server_to_obj_.find(id);
    return (it != server_to_obj_.end()) ? it->second : nullptr;
}

void ProxyConn::set_server_obj(uint32_t id, ProxyObj* obj) {
    if (id < kFastIdLimit) {
        fast_server_objs_[id] = obj;
    } else {
        server_to_obj_[id] = obj;
    }
}

void ProxyConn::erase_server_obj(uint32_t id) noexcept {
    if (id < kFastIdLimit) {
        fast_server_objs_[id] = nullptr;
    } else {
        server_to_obj_.erase(id);
    }
}

ProxyConn::~ProxyConn() {
    if (client_.fd) {
        epoll_ctl_del(epoll_fd_, client_.fd.get());
    }
    if (server_.fd) {
        epoll_ctl_del(epoll_fd_, server_.fd.get());
    }
}

uint32_t ProxyConn::alloc_server_id() noexcept {
    while (next_server_id_ == 0u || next_server_id_ >= 0xFF000000u ||
           find_server_obj(next_server_id_) != nullptr) {
        ++next_server_id_;
        if (next_server_id_ >= 0xFF000000u) {
            next_server_id_ = 2u;
        }
    }
    return next_server_id_++;
}

uint32_t ProxyConn::alloc_client_server_id() noexcept {
    while (next_client_server_id_ < 0xFF000000u ||
           find_client_obj(next_client_server_id_) != nullptr) {
        ++next_client_server_id_;
        if (next_client_server_id_ == 0u) {
            next_client_server_id_ = 0xFF000000u;
        }
    }
    return next_client_server_id_++;
}

void ProxyConn::update_epoll_out(Endpoint& ep) {
    if (ep.closed || !ep.fd) {
        return;
    }
    bool need_out = ep.has_pending_writes();
    if (need_out == ep.epoll_out_armed) {
        return;
    }
    uint32_t ev = EPOLLIN | EPOLLRDHUP | (need_out ? EPOLLOUT : 0u);
    if (epoll_ctl_mod(epoll_fd_, ep.fd.get(), ev)) {
        ep.epoll_out_armed = need_out;
    }
}

bool ProxyConn::read_endpoint(Endpoint& ep) {
    uint8_t buf[16384];
    alignas(cmsghdr) uint8_t cmsg_buf[CMSG_SPACE(sizeof(int) * 64)];

    for (;;) {
        iovec iov{};
        iov.iov_base = buf;
        iov.iov_len = sizeof(buf);

        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = recvmsg(ep.fd.get(), &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            ep.closed = true;
            return false;
        }

        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = static_cast<size_t>(cmsg->cmsg_len) - CMSG_LEN(0);
                size_t fd_count = data_len / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                for (size_t i = 0; i < fd_count; ++i) {
                    ep.recv_fds.emplace_back(fds[i]);
                }
            }
        }

        if (n == 0) {
            ep.closed = true;
            return false;
        }

        ep.recv_buf.insert(ep.recv_buf.end(), buf, buf + n);
        if (static_cast<size_t>(n) < sizeof(buf)) {
            return true;
        }
    }
}

bool ProxyConn::flush_endpoint(Endpoint& ep) {
    if (ep.fast_tx_offset < ep.fast_tx.size()) {
        while (ep.fast_tx_offset < ep.fast_tx.size()) {
            size_t rem = ep.fast_tx.size() - ep.fast_tx_offset;
            ssize_t n = send(ep.fd.get(), ep.fast_tx.data() + ep.fast_tx_offset, rem,
                             MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return true;
                }
                ep.closed = true;
                return false;
            }
            if (n == 0) {
                return true;
            }
            ep.fast_tx_offset += static_cast<size_t>(n);
        }
        ep.fast_tx.clear();
        ep.fast_tx_offset = 0;
    }

    while (!ep.send_queue.empty()) {
        OutChunk& chunk = ep.send_queue.front();
        size_t remaining = chunk.bytes.size() - chunk.offset;
        if (remaining == 0) {
            ep.send_queue.pop_front();
            continue;
        }

        iovec iov{};
        iov.iov_base = chunk.bytes.data() + chunk.offset;
        iov.iov_len = remaining;

        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        alignas(cmsghdr) uint8_t cmsg_buf[CMSG_SPACE(sizeof(int) * kMaxFdsPerSend)];
        size_t fds_to_send = std::min(chunk.fds.size(), kMaxFdsPerSend);
        int raw_fds[kMaxFdsPerSend];

        if (fds_to_send > 0 && chunk.offset == 0) {
            for (size_t i = 0; i < fds_to_send; ++i) {
                raw_fds[i] = chunk.fds[i].get();
            }
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = static_cast<socklen_t>(CMSG_SPACE(sizeof(int) * fds_to_send));
            cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = static_cast<socklen_t>(CMSG_LEN(sizeof(int) * fds_to_send));
            std::memcpy(CMSG_DATA(cmsg), raw_fds, sizeof(int) * fds_to_send);
        }

        ssize_t n = sendmsg(ep.fd.get(), &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            ep.closed = true;
            return false;
        }
        if (n == 0) {
            return true;
        }

        // Kernel consumed the attached SCM_RIGHTS FDs on the first sent byte.
        if (fds_to_send > 0 && chunk.offset == 0) {
            chunk.fds.erase(chunk.fds.begin(),
                            chunk.fds.begin() + static_cast<std::ptrdiff_t>(fds_to_send));
        }

        chunk.offset += static_cast<size_t>(n);
        if (chunk.offset >= chunk.bytes.size()) {
            ep.send_queue.pop_front();
        }
    }
    return true;
}

void ProxyConn::on_epoll_event(int fd, uint32_t events) {
    if (dead_) {
        return;
    }
    bool is_client = (fd == client_.fd.get());
    Endpoint& ep = is_client ? client_ : server_;

    if (events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
        // Drain any remaining readable bytes before closing.
        if (events & EPOLLIN) {
            (void)read_endpoint(ep);
            if (is_client) {
                (void)process_client_messages();
            } else {
                (void)process_server_messages();
            }
        }
        dead_ = true;
        return;
    }

    if (events & EPOLLIN) {
        if (!read_endpoint(ep)) {
            if (is_client) {
                (void)process_client_messages();
            } else {
                (void)process_server_messages();
            }
            dead_ = true;
            return;
        }
        bool ok = is_client ? process_client_messages() : process_server_messages();
        if (!ok) {
            dead_ = true;
            return;
        }
    }

    if (events & EPOLLOUT) {
        if (!flush_endpoint(ep)) {
            dead_ = true;
            return;
        }
    }

    // Opportunistically flush queued writes immediately so we avoid extra epoll round-trips.
    if (client_.has_pending_writes() && !flush_endpoint(client_)) {
        dead_ = true;
        return;
    }
    if (server_.has_pending_writes() && !flush_endpoint(server_)) {
        dead_ = true;
        return;
    }

    update_epoll_out(client_);
    update_epoll_out(server_);
}

bool ProxyConn::process_client_messages() {
    size_t off = 0;
    const size_t total = client_.recv_buf.size();
    while (off + 8u <= total) {
        uint32_t size_op = read_u32(client_.recv_buf.data() + off + 4u);
        uint32_t msg_size = size_op >> 16u;
        if (msg_size < 8u || (msg_size & 3u) != 0u) {
            return false;
        }
        if (off + msg_size > total) {
            break;
        }
        if (!handle_client_message(client_.recv_buf.data() + off, msg_size)) {
            return false;
        }
        off += msg_size;
    }
    if (off == total) {
        client_.recv_buf.clear();
    } else if (off > 0) {
        client_.recv_buf.erase(client_.recv_buf.begin(),
                               client_.recv_buf.begin() + static_cast<std::ptrdiff_t>(off));
    }
    return true;
}

bool ProxyConn::process_server_messages() {
    size_t off = 0;
    const size_t total = server_.recv_buf.size();
    while (off + 8u <= total) {
        uint32_t size_op = read_u32(server_.recv_buf.data() + off + 4u);
        uint32_t msg_size = size_op >> 16u;
        if (msg_size < 8u || (msg_size & 3u) != 0u) {
            return false;
        }
        if (off + msg_size > total) {
            break;
        }
        if (!handle_server_message(server_.recv_buf.data() + off, msg_size)) {
            return false;
        }
        off += msg_size;
    }
    if (off == total) {
        server_.recv_buf.clear();
    } else if (off > 0) {
        server_.recv_buf.erase(server_.recv_buf.begin(),
                               server_.recv_buf.begin() + static_cast<std::ptrdiff_t>(off));
    }
    return true;
}

void ProxyConn::send_wl_display_delete_id(uint32_t client_id) {
    uint8_t pkt[12];
    write_u32(pkt + 0u, 1u);
    write_u32(pkt + 4u, (12u << 16u) | 1u);  // wl_display.delete_id (opcode 1)
    write_u32(pkt + 8u, client_id);
    client_.queue_message_no_fds(pkt, sizeof(pkt));
}

void ProxyConn::send_wl_buffer_release(uint32_t client_buf_id) {
    uint8_t pkt[8];
    write_u32(pkt + 0u, client_buf_id);
    write_u32(pkt + 4u, (8u << 16u) | 0u);  // wl_buffer.release (opcode 0)
    client_.queue_message_no_fds(pkt, sizeof(pkt));
}

void ProxyConn::send_wl_buffer_destroy_to_server(uint32_t server_buf_id) {
    uint8_t pkt[8];
    write_u32(pkt + 0u, server_buf_id);
    write_u32(pkt + 4u, (8u << 16u) | 0u);  // wl_buffer.destroy (opcode 0)
    server_.queue_message_no_fds(pkt, sizeof(pkt));
}

void ProxyConn::send_wl_callback_done_and_delete(uint32_t client_cb_id, uint32_t callback_data) {
    uint8_t pkt[12];
    write_u32(pkt + 0u, client_cb_id);
    write_u32(pkt + 4u, (12u << 16u) | 0u);  // wl_callback.done (opcode 0)
    write_u32(pkt + 8u, callback_data);
    client_.queue_message_no_fds(pkt, sizeof(pkt));

    ProxyObj* obj = find_client_obj(client_cb_id);
    if (obj != nullptr) {
        erase_client_obj(client_cb_id);
        maybe_reclaim_obj(obj);
    }
    send_wl_display_delete_id(client_cb_id);
}

void ProxyConn::maybe_reclaim_obj(ProxyObj* obj) {
    if (!obj) {
        return;
    }
    bool in_client = (obj->client_id != 0u && find_client_obj(obj->client_id) != nullptr);
    bool in_server = (obj->server_id != 0u && find_server_obj(obj->server_id) != nullptr);
    if (!in_client && !in_server) {
        objects_owner_.erase(obj->owner_key);
    }
}

void ProxyConn::release_buffer_from_proxy(ProxyObj* buf_obj) {
    if (!buf_obj || !buf_obj->buffer) {
        return;
    }
    BufferState& b = *buf_obj->buffer;
    b.held_by_proxy = false;
    if (b.client_destroyed) {
        if (!b.held_by_server && b.server_id != 0u) {
            send_wl_buffer_destroy_to_server(b.server_id);
        }
        maybe_reclaim_obj(buf_obj);
        return;
    }
    if (b.client_id != 0u) {
        send_wl_buffer_release(b.client_id);
        ++stats_.early_releases;
    }
}

void ProxyConn::commit_state_to_server(SurfaceState& surf, PendingSurfaceState& state) {
    if (state.has_attach) {
        uint32_t srv_buf = 0u;
        if (state.buffer != nullptr) {
            srv_buf = state.buffer->server_id;
            if (state.buffer->buffer) {
                state.buffer->buffer->held_by_proxy = false;
                state.buffer->buffer->held_by_server = true;
            }
            surf.has_buffer_committed = true;
        } else {
            surf.has_buffer_committed = false;
        }
        uint8_t pkt[20];
        write_u32(pkt + 0u, surf.server_id);
        write_u32(pkt + 4u, (20u << 16u) | 1u);  // wl_surface.attach
        write_u32(pkt + 8u, srv_buf);
        write_i32(pkt + 12u, state.x);
        write_i32(pkt + 16u, state.y);
        server_.queue_message_no_fds(pkt, sizeof(pkt));
    }

    for (const DamageRect& r : state.damages) {
        uint8_t pkt[24];
        write_u32(pkt + 0u, surf.server_id);
        uint32_t op = r.is_buffer_coords ? 9u : 2u;  // damage_buffer(9) or damage(2)
        write_u32(pkt + 4u, (24u << 16u) | op);
        write_i32(pkt + 8u, r.x);
        write_i32(pkt + 12u, r.y);
        write_i32(pkt + 16u, r.w);
        write_i32(pkt + 20u, r.h);
        server_.queue_message_no_fds(pkt, sizeof(pkt));
    }

    // Move client frame callbacks to inflight list.
    for (uint32_t cb_id : state.frame_cbs) {
        surf.inflight_client_cbs.push_back(cb_id);
    }

    // Request a Proxy-owned wl_surface.frame only when the surface has a buffer
    // (compositors never fire wl_surface.frame for unmapped bufferless commits).
    if (!surf.downstream_frame_pending && surf.has_buffer_committed) {
        uint32_t cb_srv_id = alloc_server_id();
        auto cb_obj = std::make_unique<ProxyObj>();
        cb_obj->owner_key = next_owner_key_++;
        cb_obj->client_id = 0u;
        cb_obj->server_id = cb_srv_id;
        cb_obj->iface = lookup_iface("wl_callback");
        cb_obj->callback_surface_server_id = surf.server_id;
        ProxyObj* raw_cb = cb_obj.get();
        objects_owner_.emplace(cb_obj->owner_key, std::move(cb_obj));
        set_server_obj(cb_srv_id, raw_cb);

        uint8_t fpkt[12];
        write_u32(fpkt + 0u, surf.server_id);
        write_u32(fpkt + 4u, (12u << 16u) | 3u);  // wl_surface.frame
        write_u32(fpkt + 8u, cb_srv_id);
        server_.queue_message_no_fds(fpkt, sizeof(fpkt));

        if (!surf.downstream_frame_pending) {
            surf.downstream_frame_pending = true;
            ++downstream_frames_pending_;
        }
        surf.downstream_frame_cb_server_id = cb_srv_id;
    }

    uint8_t cpkt[8];
    write_u32(cpkt + 0u, surf.server_id);
    write_u32(cpkt + 4u, (8u << 16u) | 6u);  // wl_surface.commit
    server_.queue_message_no_fds(cpkt, sizeof(cpkt));

    ++stats_.frames_forwarded;
    state.clear();
}

void ProxyConn::flush_coalesced_to_server(SurfaceState& surf) {
    if (!surf.coalesced.has_attach && surf.coalesced.damages.empty() &&
        surf.coalesced.frame_cbs.empty()) {
        return;
    }
    commit_state_to_server(surf, surf.coalesced);
}

void ProxyConn::destroy_proxy_obj_client_side(ProxyObj* obj) {
    if (!obj) {
        return;
    }
    if (obj->client_id != 0u) {
        erase_client_obj(obj->client_id);
    }
    if (obj->surface) {
        SurfaceState& s = *obj->surface;
        if (s.pending.buffer) {
            release_buffer_from_proxy(s.pending.buffer);
        }
        if (s.coalesced.buffer) {
            release_buffer_from_proxy(s.coalesced.buffer);
        }
        if (s.downstream_frame_pending) {
            s.downstream_frame_pending = false;
            if (downstream_frames_pending_ > 0u) {
                --downstream_frames_pending_;
            }
        }
        s.pending.clear();
        s.coalesced.clear();
        s.inflight_client_cbs.clear();
    }
}

bool ProxyConn::forward_generic(
    Endpoint& dst,
    Endpoint& src,
    const uint8_t* msg,
    size_t len,
    const MessageDesc& desc,
    bool client_to_server,
    ProxyObj* target_obj) {
    uint8_t stack_out[4096];
    std::vector<uint8_t> heap_out;
    uint8_t* out_ptr = stack_out;
    if (len > sizeof(stack_out)) {
        heap_out.resize(len);
        out_ptr = heap_out.data();
    }
    std::memcpy(out_ptr, msg, len);
    uint32_t mapped_target = client_to_server ? target_obj->server_id : target_obj->client_id;
    write_u32(out_ptr, mapped_target);

    std::vector<UniqueFd> out_fds;
    size_t off = 8u;

    for (uint32_t i = 0; i < desc.arg_count; ++i) {
        const ArgDesc& arg = desc.args[i];
        switch (arg.type) {
            case ArgType::Int:
            case ArgType::Uint:
            case ArgType::Fixed: {
                if (off + 4u > len) return false;
                off += 4u;
                break;
            }
            case ArgType::String: {
                if (off + 4u > len) return false;
                uint32_t slen = read_u32(msg + off);
                off += 4u;
                size_t padded = align4(slen);
                if (off + padded > len) return false;
                off += padded;
                break;
            }
            case ArgType::Array: {
                if (off + 4u > len) return false;
                uint32_t alen = read_u32(msg + off);
                off += 4u;
                size_t padded = align4(alen);
                if (off + padded > len) return false;
                off += padded;
                break;
            }
            case ArgType::Fd: {
                if (src.recv_fds.empty()) return false;
                out_fds.push_back(std::move(src.recv_fds.front()));
                src.recv_fds.pop_front();
                break;
            }
            case ArgType::Object: {
                if (off + 4u > len) return false;
                uint32_t oid = read_u32(msg + off);
                if (oid != 0u) {
                    ProxyObj* found = client_to_server ? find_client_obj(oid) : find_server_obj(oid);
                    if (found == nullptr) {
                        return false;
                    }
                    uint32_t mapped = client_to_server ? found->server_id : found->client_id;
                    if (mapped == 0u) {
                        return false;
                    }
                    write_u32(out_ptr + off, mapped);
                }
                off += 4u;
                break;
            }
            case ArgType::NewId: {
                std::string_view iface_name;
                if (arg.interface == nullptr) {
                    if (off + 4u > len) return false;
                    uint32_t slen = read_u32(msg + off);
                    off += 4u;
                    size_t padded = align4(slen);
                    if (slen == 0u || off + padded + 8u > len) return false;
                    iface_name = std::string_view(
                        reinterpret_cast<const char*>(msg + off), slen - 1u);
                    off += padded;
                    off += 4u;  // version
                } else {
                    iface_name = std::string_view(arg.interface);
                }
                if (off + 4u > len) return false;
                uint32_t raw_new_id = read_u32(msg + off);
                if (raw_new_id == 0u) return false;

                auto new_obj = std::make_unique<ProxyObj>();
                new_obj->iface = lookup_iface(iface_name);
                if (client_to_server) {
                    uint32_t srv_id = alloc_server_id();
                    new_obj->client_id = raw_new_id;
                    new_obj->server_id = srv_id;
                    write_u32(out_ptr + off, srv_id);
                } else {
                    uint32_t cli_id = alloc_client_server_id();
                    new_obj->client_id = cli_id;
                    new_obj->server_id = raw_new_id;
                    write_u32(out_ptr + off, cli_id);
                }

                if (iface_name == "wl_surface") {
                    new_obj->surface = std::make_unique<SurfaceState>();
                    new_obj->surface->client_id = new_obj->client_id;
                    new_obj->surface->server_id = new_obj->server_id;
                } else if (iface_name == "wl_buffer") {
                    new_obj->buffer = std::make_unique<BufferState>();
                    new_obj->buffer->client_id = new_obj->client_id;
                    new_obj->buffer->server_id = new_obj->server_id;
                }

                ProxyObj* raw_ptr = new_obj.get();
                raw_ptr->owner_key = next_owner_key_++;
                objects_owner_.emplace(raw_ptr->owner_key, std::move(new_obj));
                set_client_obj(raw_ptr->client_id, raw_ptr);
                set_server_obj(raw_ptr->server_id, raw_ptr);

                // Track special relationships created by this message.
                if (client_to_server && target_obj->iface != nullptr) {
                    std::string_view tname(target_obj->iface->name);
                    std::string_view mname(desc.name);
                    if (tname == "xdg_wm_base" && mname == "get_xdg_surface") {
                        // args: new_id(id), object(surface)
                        uint32_t mapped_surf = read_u32(out_ptr + 12u);
                        raw_ptr->xdg_surface_target_server_id = mapped_surf;
                    } else if (tname == "wl_subcompositor" && mname == "get_subsurface") {
                        // args: new_id(id), object(surface), object(parent)
                        uint32_t mapped_surf = read_u32(out_ptr + 12u);
                        ProxyObj* surf_obj = find_server_obj(mapped_surf);
                        if (surf_obj != nullptr && surf_obj->surface) {
                            surf_obj->surface->is_subsurface = true;
                        }
                    }
                }

                off += 4u;
                break;
            }
        }
    }

    dst.queue_message(out_ptr, len, std::move(out_fds));
    return true;
}

bool ProxyConn::handle_client_message(const uint8_t* msg, size_t len) {
    uint32_t client_id = read_u32(msg);
    uint32_t size_op = read_u32(msg + 4u);
    uint32_t opcode = size_op & 0xFFFFu;

    ProxyObj* obj = find_client_obj(client_id);
    if (obj == nullptr) {
        return false;
    }
    if (!obj->iface || opcode >= obj->iface->request_count) {
        return false;
    }
    const MessageDesc& desc = obj->iface->requests[opcode];
    std::string_view iname(obj->iface->name);

    // 1. Virtual wl_callback (created for coalesced wl_surface.frame)
    if (obj->server_id == 0u && iname == "wl_callback" && opcode == 0u) {
        erase_client_obj(client_id);
        maybe_reclaim_obj(obj);
        send_wl_display_delete_id(client_id);
        return true;
    }

    // 2. wl_buffer.destroy: defer to server if server or proxy still holds buffer
    if (iname == "wl_buffer" && opcode == 0u && obj->buffer) {
        BufferState& b = *obj->buffer;
        b.client_destroyed = true;
        erase_client_obj(client_id);
        send_wl_display_delete_id(client_id);
        if (!b.held_by_server && !b.held_by_proxy) {
            send_wl_buffer_destroy_to_server(b.server_id);
        }
        maybe_reclaim_obj(obj);
        return true;
    }

    // 2.5 wl_display.sync: short-circuit steady-state render roundtrips when
    // downstream frame is pending and no non-frame request requires a server barrier.
    if (iname == "wl_display" && opcode == 0u) {
        if (len < 12u) return false;
        uint32_t cb_cid = read_u32(msg + 8u);
        if (cb_cid == 0u) return false;
        if (!sync_barrier_needed_ && downstream_frames_pending_ > 0u) {
            send_wl_callback_done_and_delete(cb_cid, 0u);
            return true;
        }
        sync_barrier_needed_ = false;
        return forward_generic(server_, client_, msg, len, desc, true, obj);
    }

    // Track whether a non-frame/non-sync request requires the next wl_display.sync
    // to hit the upstream compositor rather than being answered locally.
    const bool is_frame_only_surface_req =
        (iname == "wl_surface" &&
         (opcode == 1u || opcode == 2u || opcode == 3u || opcode == 6u || opcode == 9u));
    if (!is_frame_only_surface_req) {
        sync_barrier_needed_ = true;
    }

    // 3. xdg_surface.ack_configure
    if (iname == "xdg_surface" && opcode == 4u) {
        if (obj->xdg_surface_target_server_id != 0u) {
            ProxyObj* surf_obj = find_server_obj(obj->xdg_surface_target_server_id);
            if (surf_obj != nullptr && surf_obj->surface) {
                surf_obj->surface->ack_configure_pending_commit = true;
            }
        }
        return forward_generic(server_, client_, msg, len, desc, true, obj);
    }

    // 4. wl_surface interception for frame coalescing
    if (iname == "wl_surface" && obj->surface) {
        SurfaceState& surf = *obj->surface;

        if (opcode == 0u) {  // destroy
            destroy_proxy_obj_client_side(obj);
            return forward_generic(server_, client_, msg, len, desc, true, obj);
        }
        if (opcode == 1u) {  // attach(object buffer, int x, int y)
            if (len < 20u) return false;
            uint32_t buf_cid = read_u32(msg + 8u);
            int32_t ax = read_i32(msg + 12u);
            int32_t ay = read_i32(msg + 16u);
            ProxyObj* buf_obj = nullptr;
            if (buf_cid != 0u) {
                buf_obj = find_client_obj(buf_cid);
                if (buf_obj == nullptr) return false;
            }
            if (surf.pending.has_attach && surf.pending.buffer != nullptr &&
                surf.pending.buffer != buf_obj && surf.pending.buffer != surf.coalesced.buffer) {
                release_buffer_from_proxy(surf.pending.buffer);
            }
            surf.pending.has_attach = true;
            surf.pending.buffer = buf_obj;
            surf.pending.x = ax;
            surf.pending.y = ay;
            if (buf_obj && buf_obj->buffer) {
                buf_obj->buffer->held_by_proxy = true;
            }
            return true;
        }
        if (opcode == 2u || opcode == 9u) {  // damage / damage_buffer
            if (len < 24u) return false;
            DamageRect r{
                read_i32(msg + 8u),
                read_i32(msg + 12u),
                read_i32(msg + 16u),
                read_i32(msg + 20u),
                (opcode == 9u)
            };
            append_damage_rects(surf.pending.damages, r);
            return true;
        }
        if (opcode == 3u) {  // frame(new_id callback)
            if (len < 12u) return false;
            uint32_t cb_cid = read_u32(msg + 8u);
            if (cb_cid == 0u) return false;
            auto cb_obj = std::make_unique<ProxyObj>();
            cb_obj->owner_key = next_owner_key_++;
            cb_obj->client_id = cb_cid;
            cb_obj->server_id = 0u;  // virtual until downstream frame fires
            cb_obj->iface = lookup_iface("wl_callback");
            ProxyObj* raw_cb = cb_obj.get();
            objects_owner_.emplace(cb_obj->owner_key, std::move(cb_obj));
            set_client_obj(cb_cid, raw_cb);
            surf.pending.frame_cbs.push_back(cb_cid);
            return true;
        }
        if (opcode == 6u) {  // commit
            ++stats_.frames_received;

            bool unmapping = (surf.pending.has_attach && surf.pending.buffer == nullptr);
            bool first_map = (!surf.has_buffer_committed && surf.pending.has_attach &&
                              surf.pending.buffer != nullptr);
            bool force_passthrough =
                surf.is_subsurface || surf.pending_configure ||
                surf.ack_configure_pending_commit || unmapping || first_map;

            if (force_passthrough) {
                if (unmapping && surf.coalesced.buffer != nullptr) {
                    release_buffer_from_proxy(surf.coalesced.buffer);
                    surf.coalesced.clear();
                } else {
                    flush_coalesced_to_server(surf);
                }
                commit_state_to_server(surf, surf.pending);
                if (surf.ack_configure_pending_commit) {
                    surf.ack_configure_pending_commit = false;
                    surf.pending_configure = false;
                }
                return true;
            }

            if (surf.downstream_frame_pending && surf.pending.has_attach) {
                // Coalesce! Immediately release any superseded coalesced buffer.
                if (surf.coalesced.has_attach && surf.coalesced.buffer != nullptr &&
                    surf.coalesced.buffer != surf.pending.buffer) {
                    release_buffer_from_proxy(surf.coalesced.buffer);
                }
                surf.coalesced.has_attach = true;
                surf.coalesced.buffer = surf.pending.buffer;
                surf.coalesced.x = surf.pending.x;
                surf.coalesced.y = surf.pending.y;
                for (const DamageRect& r : surf.pending.damages) {
                    append_damage_rects(surf.coalesced.damages, r);
                }
                for (uint32_t cb_id : surf.pending.frame_cbs) {
                    surf.coalesced.frame_cbs.push_back(cb_id);
                }
                surf.pending.clear();
                ++stats_.frames_coalesced;
                return true;
            }

            if (surf.downstream_frame_pending && !surf.pending.has_attach) {
                // Frame-only or metadata commit while downstream frame is pending.
                for (const DamageRect& r : surf.pending.damages) {
                    append_damage_rects(surf.coalesced.damages, r);
                }
                for (uint32_t cb_id : surf.pending.frame_cbs) {
                    surf.coalesced.frame_cbs.push_back(cb_id);
                }
                surf.pending.clear();
                return true;
            }

            // Downstream is idle: forward immediately and arm downstream frame callback.
            commit_state_to_server(surf, surf.pending);
            return true;
        }
    }

    bool ok = forward_generic(server_, client_, msg, len, desc, true, obj);
    if (ok && desc.is_destructor) {
        erase_client_obj(client_id);
    }
    return ok;
}

bool ProxyConn::handle_server_message(const uint8_t* msg, size_t len) {
    uint32_t server_id = read_u32(msg);
    uint32_t size_op = read_u32(msg + 4u);
    uint32_t opcode = size_op & 0xFFFFu;

    ProxyObj* obj = find_server_obj(server_id);
    if (obj == nullptr) {
        // Might be an event for an object already destroyed; consume FDs?
        // We don't have its interface if erased, so server_to_obj_ keeps entries until wl_display.delete_id.
        return true;
    }
    if (!obj->iface || opcode >= obj->iface->event_count) {
        return false;
    }
    const MessageDesc& desc = obj->iface->events[opcode];
    std::string_view iname(obj->iface->name);

    // 1. wl_display.delete_id
    if (iname == "wl_display" && opcode == 1u) {
        if (len < 12u) return false;
        uint32_t dead_srv_id = read_u32(msg + 8u);
        ProxyObj* dead_obj = find_server_obj(dead_srv_id);
        if (dead_obj != nullptr) {
            uint32_t dead_cid = dead_obj->client_id;
            erase_server_obj(dead_srv_id);
            if (dead_cid != 0u) {
                if (find_client_obj(dead_cid) == dead_obj) {
                    erase_client_obj(dead_cid);
                    send_wl_display_delete_id(dead_cid);
                }
            }
            maybe_reclaim_obj(dead_obj);
        }
        return true;
    }

    // 2. wl_registry.global: filter wp_linux_drm_syncobj_manager_v1 and unknown interfaces
    if (iname == "wl_registry" && opcode == 0u) {
        if (len < 20u) return false;
        uint32_t slen = read_u32(msg + 12u);
        size_t padded = align4(slen);
        if (slen == 0u || 16u + padded + 4u > len) return false;
        std::string_view gname(reinterpret_cast<const char*>(msg + 16u), slen - 1u);
        if (gname == "wp_linux_drm_syncobj_manager_v1" || lookup_iface(gname) == nullptr) {
            return true;
        }
        return forward_generic(client_, server_, msg, len, desc, false, obj);
    }

    // 3. wl_buffer.release
    if (iname == "wl_buffer" && opcode == 0u && obj->buffer) {
        BufferState& b = *obj->buffer;
        b.held_by_server = false;
        if (b.client_destroyed) {
            send_wl_buffer_destroy_to_server(b.server_id);
            return true;
        }
        if (b.client_id != 0u) {
            send_wl_buffer_release(b.client_id);
        }
        return true;
    }

    // 4. wl_callback.done for Proxy-owned downstream frame callback
    if (iname == "wl_callback" && opcode == 0u && obj->callback_surface_server_id != 0u) {
        if (len < 12u) return false;
        uint32_t cb_data = read_u32(msg + 8u);
        uint32_t surf_srv_id = obj->callback_surface_server_id;
        obj->callback_surface_server_id = 0u;

        ProxyObj* surf_obj = find_server_obj(surf_srv_id);
        if (surf_obj && surf_obj->surface) {
            SurfaceState& surf = *surf_obj->surface;
            if (surf.downstream_frame_pending) {
                surf.downstream_frame_pending = false;
                if (downstream_frames_pending_ > 0u) {
                    --downstream_frames_pending_;
                }
            }
            surf.downstream_frame_cb_server_id = 0u;

            std::vector<uint32_t> cbs = std::move(surf.inflight_client_cbs);
            surf.inflight_client_cbs.clear();
            for (uint32_t cid : cbs) {
                send_wl_callback_done_and_delete(cid, cb_data);
            }

            if (surf.coalesced.has_attach || !surf.coalesced.damages.empty()) {
                flush_coalesced_to_server(surf);
            } else if (!surf.coalesced.frame_cbs.empty()) {
                std::vector<uint32_t> extra_cbs = std::move(surf.coalesced.frame_cbs);
                surf.coalesced.frame_cbs.clear();
                for (uint32_t cid : extra_cbs) {
                    send_wl_callback_done_and_delete(cid, cb_data);
                }
            }
        }
        return true;
    }

    // 5. xdg_surface.configure
    if (iname == "xdg_surface" && opcode == 0u) {
        if (obj->xdg_surface_target_server_id != 0u) {
            ProxyObj* surf_obj = find_server_obj(obj->xdg_surface_target_server_id);
            if (surf_obj != nullptr && surf_obj->surface) {
                surf_obj->surface->pending_configure = true;
            }
        }
    }

    // If client already destroyed this object locally, don't forward events to client.
    if (obj->client_id == 0u || find_client_obj(obj->client_id) == nullptr) {
        // Still drain any FDs in this message!
        size_t fd_count = 0;
        for (uint32_t i = 0; i < desc.arg_count; ++i) {
            if (desc.args[i].type == ArgType::Fd) ++fd_count;
        }
        while (fd_count-- > 0 && !server_.recv_fds.empty()) {
            server_.recv_fds.pop_front();
        }
        return true;
    }

    return forward_generic(client_, server_, msg, len, desc, false, obj);
}

ProxyServer::~ProxyServer() {
    conns_.clear();
    if (listen_fd_ && !listen_path_.empty()) {
        (void)unlink(listen_path_.c_str());
    }
}

bool ProxyServer::init(const std::string& listen_path, const std::string& upstream_path) {
    listen_path_ = listen_path;
    upstream_path_ = upstream_path;

    int ep = epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) {
        return false;
    }
    epoll_fd_.reset(ep);

    int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (efd < 0) {
        return false;
    }
    stop_event_fd_.reset(efd);
    if (!epoll_ctl_add(epoll_fd_.get(), stop_event_fd_.get(), EPOLLIN)) {
        return false;
    }

    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        return false;
    }
    listen_fd_.reset(lfd);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (listen_path_.size() >= sizeof(addr.sun_path)) {
        return false;
    }
    std::memcpy(addr.sun_path, listen_path_.c_str(), listen_path_.size() + 1u);

    (void)unlink(listen_path_.c_str());
    if (bind(listen_fd_.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0) {
        return false;
    }
    if (listen(listen_fd_.get(), 64) < 0) {
        return false;
    }
    if (!epoll_ctl_add(epoll_fd_.get(), listen_fd_.get(), EPOLLIN)) {
        return false;
    }

    return true;
}

void ProxyServer::request_stop() noexcept {
    stop_requested_ = true;
    if (stop_event_fd_) {
        uint64_t one = 1u;
        (void)write(stop_event_fd_.get(), &one, sizeof(one));
    }
}

bool ProxyServer::accept_one() {
    int cfd = accept4(listen_fd_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
        return false;
    }
    UniqueFd client_fd(cfd);

    int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        return true;
    }
    UniqueFd server_fd(sfd);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (upstream_path_.size() >= sizeof(addr.sun_path)) {
        return true;
    }
    std::memcpy(addr.sun_path, upstream_path_.c_str(), upstream_path_.size() + 1u);

    int rc = connect(server_fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        return true;
    }
    (void)set_nonblock_cloexec(client_fd.get());
    (void)set_nonblock_cloexec(server_fd.get());

    auto conn = std::make_unique<ProxyConn>(
        epoll_fd_.get(), std::move(client_fd), std::move(server_fd));
    if (!conn->is_dead()) {
        conns_.push_back(std::move(conn));
    }
    return true;
}

void ProxyServer::remove_dead_conns() {
    conns_.erase(
        std::remove_if(conns_.begin(), conns_.end(),
                       [](const std::unique_ptr<ProxyConn>& c) { return c->is_dead(); }),
        conns_.end());
}

int ProxyServer::run() {
    epoll_event events[64];
    while (!stop_requested_) {
        int n = epoll_wait(epoll_fd_.get(), events, 64, -1);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 1;
        }
        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;
            if (fd == stop_event_fd_.get()) {
                uint64_t val = 0;
                (void)read(stop_event_fd_.get(), &val, sizeof(val));
                stop_requested_ = true;
                break;
            }
            if (fd == listen_fd_.get()) {
                while (accept_one()) {
                }
                continue;
            }
            for (auto& conn : conns_) {
                if (conn->client_fd() == fd || conn->server_fd() == fd) {
                    conn->on_epoll_event(fd, ev);
                    break;
                }
            }
        }
        remove_dead_conns();
    }
    return 0;
}

}  // namespace wl_proxy
