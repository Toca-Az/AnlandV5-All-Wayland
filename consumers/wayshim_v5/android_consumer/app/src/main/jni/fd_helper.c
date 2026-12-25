/*
 * fdhelper — root helper for probing socket existence in root-only directories.
 *
 *   usage: libfdhelper.so <daemon_socket_path> test
 *
 *   exit 0 -> path exists and is a unix-domain socket
 *   exit 1 -> anything else (missing / wrong type / unreadable)
 */
#include <android/log.h>
#include <string.h>
#include <sys/stat.h>

#define TAG "WayshimFdHelper"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

int main(int argc, char **argv)
{
    if (argc < 3 || strcmp(argv[2], "test") != 0) {
        return 1;
    }

    const char *daemon_sock = argv[1];
    struct stat st;
    if (stat(daemon_sock, &st) == 0 && S_ISSOCK(st.st_mode)) {
        LOGI("test: '%s' is a socket", daemon_sock);
        return 0;
    }
    LOGI("test: '%s' is not a socket", daemon_sock);
    return 1;
}
