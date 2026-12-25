#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "socket_utils.h"

static int g_failures = 0;

#define CHECK(cond, label) do { \
    if (cond) { \
        printf("ok   %s\n", (label)); \
    } else { \
        printf("FAIL %s (line %d)\n", (label), __LINE__); \
        g_failures++; \
    } \
} while (0)

static void test_open_unix_listener(void)
{
    CHECK(open_unix_listener(NULL, SOCK_STREAM, "Test") == -1,
          "open_unix_listener rejects NULL path");
    CHECK(open_unix_listener("", SOCK_STREAM, "Test") == -1,
          "open_unix_listener rejects empty path");

    char long_path[128];
    memset(long_path, 'a', sizeof(long_path) - 1);
    long_path[0] = '/';
    long_path[sizeof(long_path) - 1] = '\0';
    CHECK(open_unix_listener(long_path, SOCK_STREAM, NULL) == -1,
          "open_unix_listener rejects path >= sun_path");

    char dir_tmpl[] = "/tmp/wayshim_sock_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != NULL, "mkdtemp succeeds");
    if (!dir)
        return;

    char sock_path[108];
    snprintf(sock_path, sizeof(sock_path), "%s/test.sock", dir);

    int lfd = open_unix_listener(sock_path, SOCK_STREAM, "Test");
    CHECK(lfd >= 0, "open_unix_listener creates listener");
    if (lfd >= 0) {
        int fl = fcntl(lfd, F_GETFL);
        int fdfl = fcntl(lfd, F_GETFD);
        CHECK((fl & O_NONBLOCK) != 0 && (fdfl & FD_CLOEXEC) != 0,
              "listener has O_NONBLOCK and FD_CLOEXEC");

        int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
        CHECK(cfd >= 0 && connect(cfd, (struct sockaddr *)&addr, sizeof(addr)) == 0,
              "client connects to listener");
        if (cfd >= 0)
            close(cfd);

        int afd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        CHECK(afd >= 0, "listener accepts client");
        if (afd >= 0)
            close(afd);
        close(lfd);
    }

    /* Re-opening same path unlinks stale socket and succeeds */
    int lfd2 = open_unix_listener(sock_path, SOCK_STREAM, "Test");
    CHECK(lfd2 >= 0, "open_unix_listener replaces existing socket path");
    if (lfd2 >= 0)
        close(lfd2);

    unlink(sock_path);
    rmdir(dir);
}

static void test_send_all(void)
{
    int sp[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0, "socketpair for send_all");

    CHECK(send_all(sp[0], "", 0) == 0, "send_all with len=0 succeeds");

    const char msg[] = "hello-wayshim-socket-utils";
    CHECK(send_all(sp[0], msg, sizeof(msg)) == 0, "send_all sends message");
    char buf[64] = {0};
    CHECK(recv(sp[1], buf, sizeof(msg), MSG_WAITALL) == (ssize_t)sizeof(msg)
          && memcmp(buf, msg, sizeof(msg)) == 0,
          "recv matches send_all payload");

    /* Closed peer returns -1 */
    close(sp[1]);
    CHECK(send_all(sp[0], msg, sizeof(msg)) == -1,
          "send_all returns -1 on closed peer");
    close(sp[0]);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    test_open_unix_listener();
    test_send_all();
    return g_failures ? 1 : 0;
}
