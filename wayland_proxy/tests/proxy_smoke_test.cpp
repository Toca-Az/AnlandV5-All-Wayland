#include "proxy_core.hpp"
#include "protocol_table.hpp"

#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::abort();                                                         \
        }                                                                         \
    } while (0)

namespace {

uint32_t read_u32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

void append_u32(std::vector<uint8_t>& out, uint32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    out.insert(out.end(), b, b + 4);
}

void append_str(std::vector<uint8_t>& out, const char* s) {
    uint32_t slen = static_cast<uint32_t>(std::strlen(s) + 1u);
    append_u32(out, slen);
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(s),
               reinterpret_cast<const uint8_t*>(s) + slen);
    while (out.size() % 4u != 0u) {
        out.push_back(0);
    }
}

void send_msg(int fd, const std::vector<uint8_t>& bytes, int attach_fd = -1) {
    iovec iov{};
    iov.iov_base = const_cast<uint8_t*>(bytes.data());
    iov.iov_len = bytes.size();

    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    alignas(cmsghdr) uint8_t cmsg_buf[CMSG_SPACE(sizeof(int))];
    if (attach_fd >= 0) {
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);
        cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(cmsg), &attach_fd, sizeof(int));
    }
    ssize_t n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    CHECK(n == static_cast<ssize_t>(bytes.size()));
}

struct WireMsg {
    uint32_t obj_id = 0;
    uint16_t opcode = 0;
    std::vector<uint8_t> payload;
    std::vector<int> fds;
};

void pump(int ep_fd, wl_proxy::ProxyConn& conn) {
    epoll_event evs[16];
    for (int iter = 0; iter < 10; ++iter) {
        int n = epoll_wait(ep_fd, evs, 16, 0);
        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n; ++i) {
            conn.on_epoll_event(evs[i].data.fd, evs[i].events);
        }
    }
}

struct DrainResult {
    std::vector<WireMsg> msgs;
    std::vector<int> fds;
};

DrainResult drain_msgs(int fd) {
    std::vector<uint8_t> buf;
    std::vector<int> fds;
    uint8_t tmp[8192];
    alignas(cmsghdr) uint8_t cmsg_buf[CMSG_SPACE(sizeof(int) * 32)];
    for (;;) {
        iovec iov{};
        iov.iov_base = tmp;
        iov.iov_len = sizeof(tmp);
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);
        ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n <= 0) {
            break;
        }
        for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                size_t cnt = (static_cast<size_t>(c->cmsg_len) - CMSG_LEN(0)) / sizeof(int);
                const int* p = reinterpret_cast<const int*>(CMSG_DATA(c));
                for (size_t i = 0; i < cnt; ++i) {
                    fds.push_back(p[i]);
                }
            }
        }
        buf.insert(buf.end(), tmp, tmp + n);
    }

    DrainResult res;
    size_t off = 0;
    while (off + 8u <= buf.size()) {
        uint32_t oid = read_u32(buf.data() + off);
        uint32_t sz_op = read_u32(buf.data() + off + 4u);
        uint32_t sz = sz_op >> 16u;
        uint16_t op = static_cast<uint16_t>(sz_op & 0xFFFFu);
        CHECK(off + sz <= buf.size());
        WireMsg wm;
        wm.obj_id = oid;
        wm.opcode = op;
        wm.payload.assign(buf.data() + off, buf.data() + off + sz);
        res.msgs.push_back(std::move(wm));
        off += sz;
    }
    res.fds = std::move(fds);
    return res;
}

int count_open_fds() {
    DIR* d = opendir("/proc/self/fd");
    CHECK(d != nullptr);
    int cnt = 0;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != '.') {
            ++cnt;
        }
    }
    closedir(d);
    return cnt;
}

}  // namespace

int main() {
    // 1. Verify XML table lookup
    CHECK(wl_proxy::find_interface("wl_display", wl_proxy::generated::kInterfaces,
                                    wl_proxy::generated::kInterfaceCount) != nullptr);
    CHECK(wl_proxy::find_interface("wl_surface", wl_proxy::generated::kInterfaces,
                                    wl_proxy::generated::kInterfaceCount) != nullptr);
    CHECK(wl_proxy::find_interface("zwp_linux_dmabuf_v1", wl_proxy::generated::kInterfaces,
                                    wl_proxy::generated::kInterfaceCount) != nullptr);

    int initial_fds = count_open_fds();

    {
        int ep = epoll_create1(EPOLL_CLOEXEC);
        CHECK(ep >= 0);

        int cli_pair[2] = {-1, -1};
        int srv_pair[2] = {-1, -1};
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, cli_pair) == 0);
        CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, srv_pair) == 0);

        wl_proxy::ProxyConn conn(ep, wl_proxy::UniqueFd(cli_pair[0]),
                                 wl_proxy::UniqueFd(srv_pair[0]));
        int client_end = cli_pair[1];
        int server_end = srv_pair[1];

        // Client: wl_display.get_registry(id=2)
        {
            std::vector<uint8_t> m;
            append_u32(m, 1u);
            append_u32(m, (12u << 16u) | 1u);
            append_u32(m, 2u);
            send_msg(client_end, m);
        }
        pump(ep, conn);
        auto srv_res = drain_msgs(server_end);
        auto& srv_msgs = srv_res.msgs;
        CHECK(srv_msgs.size() == 1u);
        CHECK(srv_msgs[0].obj_id == 1u && srv_msgs[0].opcode == 1u);
        uint32_t srv_reg_id = read_u32(srv_msgs[0].payload.data() + 8u);

        // Server sends 3 globals: wl_compositor, wp_linux_drm_syncobj_manager_v1 (filtered), unknown (filtered)
        auto send_global = [&](uint32_t name, const char* iface, uint32_t ver) {
            std::vector<uint8_t> m;
            append_u32(m, srv_reg_id);
            append_u32(m, 0u);  // patch size
            append_u32(m, name);
            append_str(m, iface);
            append_u32(m, ver);
            uint32_t sz = static_cast<uint32_t>(m.size());
            std::memcpy(m.data() + 4u, &sz, 4);
            uint32_t sz_op = (sz << 16u) | 0u;
            std::memcpy(m.data() + 4u, &sz_op, 4);
            send_msg(server_end, m);
        };
        send_global(1u, "wl_compositor", 6u);
        send_global(2u, "wp_linux_drm_syncobj_manager_v1", 1u);
        send_global(3u, "custom_unknown_proto_v1", 1u);
        send_global(4u, "wl_shm", 1u);
        pump(ep, conn);

        auto cli_res = drain_msgs(client_end);
        auto& cli_msgs = cli_res.msgs;
        CHECK(cli_msgs.size() == 2u);  // only wl_compositor and wl_shm

        // Client binds wl_compositor (id=3) and wl_shm (id=4)
        auto send_bind = [&](uint32_t name, const char* iface, uint32_t ver, uint32_t new_id) {
            std::vector<uint8_t> m;
            append_u32(m, 2u);
            append_u32(m, 0u);
            append_u32(m, name);
            append_str(m, iface);
            append_u32(m, ver);
            append_u32(m, new_id);
            uint32_t sz_op = (static_cast<uint32_t>(m.size()) << 16u) | 0u;
            std::memcpy(m.data() + 4u, &sz_op, 4);
            send_msg(client_end, m);
        };
        send_bind(1u, "wl_compositor", 6u, 3u);
        send_bind(4u, "wl_shm", 1u, 4u);

        // Client creates wl_surface (id=5)
        {
            std::vector<uint8_t> m;
            append_u32(m, 3u);
            append_u32(m, (12u << 16u) | 0u);
            append_u32(m, 5u);
            send_msg(client_end, m);
        }

        // Client creates wl_shm_pool (id=6) with a pipe fd to test SCM_RIGHTS
        int pfd[2] = {-1, -1};
        CHECK(pipe2(pfd, O_CLOEXEC) == 0);
        {
            std::vector<uint8_t> m;
            append_u32(m, 4u);
            append_u32(m, (16u << 16u) | 0u);  // wl_shm.create_pool(new_id, fd, size)
            append_u32(m, 6u);
            append_u32(m, 4096u);
            send_msg(client_end, m, pfd[0]);
        }
        (void)close(pfd[0]);
        (void)close(pfd[1]);

        // Create 3 wl_buffers: 7, 8, 9
        for (uint32_t bid = 7u; bid <= 9u; ++bid) {
            std::vector<uint8_t> m;
            append_u32(m, 6u);
            append_u32(m, (32u << 16u) | 0u);  // create_buffer
            append_u32(m, bid);
            append_u32(m, 0u);
            append_u32(m, 16u);
            append_u32(m, 16u);
            append_u32(m, 64u);
            append_u32(m, 0u);
            send_msg(client_end, m);
        }

        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        // bind(2) + create_surface(1) + create_pool(1 with fd) + create_buffer(3) = 7
        CHECK(srv_msgs.size() == 7u);
        CHECK(srv_res.fds.size() == 1u);
        for (int f : srv_res.fds) {
            (void)close(f);
        }

        uint32_t srv_buf1 = read_u32(srv_msgs[4].payload.data() + 8u);

        auto commit_buf = [&](uint32_t bid) {
            std::vector<uint8_t> a;
            append_u32(a, 5u);
            append_u32(a, (20u << 16u) | 1u);  // wl_surface.attach
            append_u32(a, bid);
            append_u32(a, 0u);
            append_u32(a, 0u);
            send_msg(client_end, a);

            std::vector<uint8_t> c;
            append_u32(c, 5u);
            append_u32(c, (8u << 16u) | 6u);  // wl_surface.commit
            send_msg(client_end, c);
        };

        // Frame 1: buf 7 -> forwarded immediately + proxy frame cb
        commit_buf(7u);
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        // Expect attach + frame + commit
        CHECK(srv_msgs.size() == 3u);
        CHECK(srv_msgs[1].opcode == 3u);  // wl_surface.frame
        uint32_t proxy_cb_srv = read_u32(srv_msgs[1].payload.data() + 8u);

        // Frame 2 & 3 while downstream frame is pending -> coalesced, buf 8 released early!
        commit_buf(8u);
        commit_buf(9u);
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.empty());  // nothing sent downstream!

        cli_res = drain_msgs(client_end);
        CHECK(cli_msgs.size() == 1u);
        CHECK(cli_msgs[0].obj_id == 8u && cli_msgs[0].opcode == 0u);  // early wl_buffer.release(8)

        // Now server fires wl_callback.done on proxy_cb_srv -> buf 9 flushed downstream!
        {
            std::vector<uint8_t> d;
            append_u32(d, proxy_cb_srv);
            append_u32(d, (12u << 16u) | 0u);
            append_u32(d, 100u);
            send_msg(server_end, d);
        }
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.size() == 3u);  // attach(buf9) + new frame + commit

        // Test deferred wl_buffer.destroy while server holds buf1 (client id 7)
        {
            std::vector<uint8_t> d;
            append_u32(d, 7u);
            append_u32(d, (8u << 16u) | 0u);
            send_msg(client_end, d);
        }
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.empty());  // deferred!
        cli_res = drain_msgs(client_end);
        CHECK(cli_msgs.size() == 1u);
        CHECK(cli_msgs[0].obj_id == 1u && cli_msgs[0].opcode == 1u);  // delete_id(7)

        // Server releases srv_buf1 -> proxy forwards destroy(srv_buf1) to server
        {
            std::vector<uint8_t> r;
            append_u32(r, srv_buf1);
            append_u32(r, (8u << 16u) | 0u);
            send_msg(server_end, r);
        }
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.size() == 1u);
        CHECK(srv_msgs[0].obj_id == srv_buf1 && srv_msgs[0].opcode == 0u);
        cli_res = drain_msgs(client_end);
        CHECK(cli_msgs.empty());  // client did not receive release for destroyed buffer

        // Test wl_display.sync barrier vs steady-state short-circuit:
        // First sync after non-frame requests (create_buffer/destroy) must forward to server.
        {
            std::vector<uint8_t> s;
            append_u32(s, 1u);
            append_u32(s, (12u << 16u) | 0u);  // wl_display.sync
            append_u32(s, 50u);
            send_msg(client_end, s);
        }
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.size() == 1u);
        CHECK(srv_msgs[0].obj_id == 1u && srv_msgs[0].opcode == 0u);

        // Steady-state frame commit + wl_display.sync must short-circuit locally.
        commit_buf(8u);
        {
            std::vector<uint8_t> s;
            append_u32(s, 1u);
            append_u32(s, (12u << 16u) | 0u);  // wl_display.sync
            append_u32(s, 51u);
            send_msg(client_end, s);
        }
        pump(ep, conn);
        srv_res = drain_msgs(server_end);
        CHECK(srv_msgs.empty());  // coalesced commit + local sync: nothing sent to server
        cli_res = drain_msgs(client_end);
        CHECK(cli_msgs.size() == 2u);
        CHECK(cli_msgs[0].obj_id == 51u && cli_msgs[0].opcode == 0u);  // wl_callback.done
        CHECK(cli_msgs[1].obj_id == 1u && cli_msgs[1].opcode == 1u);   // wl_display.delete_id

        // Stress 10,000 coalesced frames
        for (int i = 0; i < 10000; ++i) {
            commit_buf(8u);
            commit_buf(9u);
            if ((i & 63) == 63) {
                pump(ep, conn);
                (void)drain_msgs(client_end);
            }
        }
        pump(ep, conn);
        (void)drain_msgs(client_end);
        CHECK(conn.stats().frames_coalesced >= 20000u);
        CHECK(conn.stats().early_releases >= 20000u);

        (void)close(client_end);
        (void)close(server_end);
        (void)close(ep);
    }

    int final_fds = count_open_fds();
    CHECK(final_fds == initial_fds);
    std::printf("proxy_smoke_test: ALL PASSED (fds=%d -> %d)\n", initial_fds, final_fds);
    return 0;
}
