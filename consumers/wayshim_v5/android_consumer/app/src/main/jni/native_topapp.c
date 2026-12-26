#define _GNU_SOURCE
#include "native_consumer_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------- Foreground scheduling (direct PID via libsettopapp.so) ---------- */

bool safe_stops_spec(const char *spec)
{
    if (!spec)
        return true;
    for (const unsigned char *p = (const unsigned char *)spec; *p; p++) {
        if (!(isalnum(*p) || *p == '.' || *p == '_' || *p == '-' || *p == ':')) {
            return false;
        }
    }
    return true;
}

static bool safe_helper_path(const char *path)
{
    if (!path || path[0] != '/')
        return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (!(isalnum(*p) || *p == '/' || *p == '.' || *p == '_'
              || *p == '-' || *p == '+' || *p == '=' || *p == ':'
              || *p == '~')) {
            return false;
        }
    }
    return true;
}

static pid_t run_su_capture_pid(const char *cmd)
{
    int link[2];
    if (pipe(link) < 0) {
        LOGE("settopapp: pipe failed: %s", strerror(errno));
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        LOGE("settopapp: fork failed: %s", strerror(errno));
        close(link[0]);
        close(link[1]);
        return -1;
    }
    if (pid == 0) {
        close(link[0]);
        dup2(link[1], STDOUT_FILENO);
        close(link[1]);
        int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("su", "su", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(link[1]);

    char line[32];
    ssize_t n = read(link[0], line, sizeof(line) - 1);
    close(link[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (n <= 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        LOGE("settopapp: helper failed (status=%d, read=%zd)", status, n);
        return -1;
    }
    line[n] = '\0';
    int got = atoi(line);
    return got > 0 ? (pid_t)got : -1;
}

void topapp_restore_tree(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    pid_t root = s->topapp_root_pid;
    s->topapp_root_pid = 0;
    pthread_mutex_unlock(&s->topapp_lock);

    if (root <= 0 || !safe_helper_path(s->topapp_run_path))
        return;

    char cmd[sizeof(s->topapp_run_path) + 32];
    snprintf(cmd, sizeof(cmd), "%s %d restore", s->topapp_run_path, (int)root);
    if (run_su_capture_pid(cmd) > 0)
        LOGI("settopapp: tree root %d restored", (int)root);
}

static pid_t topapp_promote_direct_pid(struct consumer_state *s, pid_t client_pid)
{
    if (client_pid <= 0 || !safe_helper_path(s->topapp_run_path))
        return -1;
    char cmd[sizeof(s->topapp_run_path) + sizeof(s->topapp_run_stops) + 48];
    if (s->topapp_run_stops[0] != '\0' && safe_stops_spec(s->topapp_run_stops)) {
        snprintf(cmd, sizeof(cmd), "%s pid=%d stops=%s",
                 s->topapp_run_path, (int)client_pid, s->topapp_run_stops);
    } else {
        snprintf(cmd, sizeof(cmd), "%s pid=%d",
                 s->topapp_run_path, (int)client_pid);
    }
    pid_t root = run_su_capture_pid(cmd);
    if (root > 0)
        LOGI("settopapp: direct pid %d -> tree root %d promoted to top-app",
             (int)client_pid, (int)root);
    return root;
}

static void *wc_topapp_worker_func(void *arg)
{
    struct consumer_state *s = (struct consumer_state *)arg;
    for (;;) {
        pthread_mutex_lock(&s->topapp_lock);
        while (!s->topapp_cmd_pending && !s->topapp_thread_stop) {
            pthread_cond_wait(&s->topapp_cv, &s->topapp_lock);
        }
        bool should_stop = s->topapp_thread_stop;
        pid_t desired = s->topapp_desired_pid;
        s->topapp_cmd_pending = false;
        pthread_mutex_unlock(&s->topapp_lock);

        if (should_stop) {
            topapp_restore_tree(s);
            break;
        }

        topapp_restore_tree(s);

        if (desired > 0 && s->topapp_run_enable && s->topapp_run_path[0] != '\0') {
            pid_t root = topapp_promote_direct_pid(s, desired);
            if (root > 0) {
                pthread_mutex_lock(&s->topapp_lock);
                if (s->topapp_thread_stop || s->topapp_desired_pid <= 0) {
                    s->topapp_root_pid = root;
                    pthread_mutex_unlock(&s->topapp_lock);
                    topapp_restore_tree(s);
                } else {
                    s->topapp_root_pid = root;
                    pthread_mutex_unlock(&s->topapp_lock);
                }
            }
        }
    }
    return NULL;
}

void wc_topapp_request_pid(struct consumer_state *s, pid_t client_pid)
{
    if (!s)
        return;
    pthread_mutex_lock(&s->topapp_lock);
    if (s->topapp_thread_running) {
        s->topapp_desired_pid = client_pid;
        s->topapp_cmd_pending = true;
        pthread_cond_signal(&s->topapp_cv);
    }
    pthread_mutex_unlock(&s->topapp_lock);
}

void wc_topapp_worker_start(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    if (s->topapp_thread_running) {
        pthread_mutex_unlock(&s->topapp_lock);
        return;
    }
    s->topapp_thread_stop = false;
    s->topapp_cmd_pending = false;
    s->topapp_desired_pid = 0;
    if (pthread_create(&s->topapp_thread, NULL, wc_topapp_worker_func, s) == 0) {
        s->topapp_thread_running = true;
    }
    pthread_mutex_unlock(&s->topapp_lock);
}

void wc_topapp_worker_stop(struct consumer_state *s)
{
    pthread_mutex_lock(&s->topapp_lock);
    if (!s->topapp_thread_running) {
        pthread_mutex_unlock(&s->topapp_lock);
        return;
    }
    s->topapp_thread_stop = true;
    s->topapp_desired_pid = 0;
    s->topapp_cmd_pending = true;
    pthread_cond_signal(&s->topapp_cv);
    pthread_mutex_unlock(&s->topapp_lock);

    pthread_join(s->topapp_thread, NULL);

    pthread_mutex_lock(&s->topapp_lock);
    s->topapp_thread_running = false;
    pthread_mutex_unlock(&s->topapp_lock);
}
