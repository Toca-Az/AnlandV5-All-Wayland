#include "proxy_core.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--runtime-dir DIR] [--upstream NAME] [--listen NAME]\n",
                 argv0);
}

}  // namespace

int main(int argc, char** argv) {
    std::string runtime_dir;
    if (const char* env_rt = std::getenv("XDG_RUNTIME_DIR")) {
        runtime_dir = env_rt;
    } else {
        runtime_dir = "/run/user/1000";
    }
    std::string upstream_name = "wayland-1";
    std::string listen_name = "wayland-proxy";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--runtime-dir" && i + 1 < argc) {
            runtime_dir = argv[++i];
        } else if (arg == "--upstream" && i + 1 < argc) {
            upstream_name = argv[++i];
        } else if (arg == "--listen" && i + 1 < argc) {
            listen_name = argv[++i];
        } else if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }

    (void)std::signal(SIGPIPE, SIG_IGN);

    std::string upstream_path =
        (upstream_name.find('/') != std::string::npos)
            ? upstream_name
            : (runtime_dir + "/" + upstream_name);
    std::string listen_path =
        (listen_name.find('/') != std::string::npos)
            ? listen_name
            : (runtime_dir + "/" + listen_name);

    wl_proxy::ProxyServer server;
    if (!server.init(listen_path, upstream_path)) {
        std::fprintf(stderr, "anland-wayland-proxy: failed to init (%s -> %s)\n",
                     listen_path.c_str(), upstream_path.c_str());
        return 1;
    }

    std::fprintf(stderr, "anland-wayland-proxy: listening on %s -> %s\n",
                 listen_path.c_str(), upstream_path.c_str());
    return server.run();
}
