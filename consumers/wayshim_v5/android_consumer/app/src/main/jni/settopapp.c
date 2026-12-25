/*
 * settopapp — root helper for foreground scheduling.
 *
 * Moves a producer's session process tree into Android's "top-app" cpuset/cpuctl
 * cgroups, or restores a previously promoted tree back to the root cgroups.
 *
 * Usages:
 *   libsettopapp.so pid=<host_pid> [stops=n1:n2:...]
 *   libsettopapp.so <pid> restore
 */
#define _GNU_SOURCE
#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define TAG "WayshimSetTopApp"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

/* Tree capacity: a desktop session (compositor + shell + helpers) is a few
 * dozen processes; allow generous headroom for Wayland clients. */
#define MAX_PIDS 512

static int write_file(const char *path, const char *content)
{
    /* O_APPEND so repeated pid writes accumulate in the file (real cgroupfs
     * treats each write as a command and ignores the offset, but the flag
     * makes the helper's behaviour identical against a plain file too). */
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t len = (ssize_t)strlen(content);
    ssize_t n = write(fd, content, (size_t)len);
    close(fd);
    return (n == len) ? 0 : -1;
}

/* Append "pid\n" to a cgroup.procs file. */
static int write_cgroup_proc(const char *group_procs, pid_t pid)
{
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    return write_file(group_procs, buf) == 0 && len > 0 ? 0 : -1;
}

/* True if pid is already in pids[0..n). */
static bool pid_seen(const pid_t *pids, int n, pid_t pid)
{
    for (int i = 0; i < n; i++)
        if (pids[i] == pid)
            return true;
    return false;
}

/* Depth-first walk of the process tree rooted at root, collecting every pid
 * (root included) exactly once. `proc_root` is the procfs prefix ("/proc" for
 * host pids, "/proc/<anchor>/root/proc" once we setns()ed into the container's
 * PID namespace, whose pid COLUMN of /proc is that namespace's while the
 * mount namespace -- and with it the cgroup paths -- stays the host's). The
 * tree is snapshotted before any cgroup write: a child that dies or reparents
 * mid-walk is skipped here but is not left boosted either (its cgroup
 * membership dies with it). Returns the count, or -1 if the table overflowed. */
static int collect_tree(const char *proc_root, pid_t root, pid_t *pids, int max_pids)
{
    int n = 0;
    int stack[MAX_PIDS];
    int top = 0;
    stack[top++] = root;

    while (top > 0) {
        pid_t cur = stack[--top];
        if (pid_seen(pids, n, cur))
            continue;
        pids[n++] = cur;
        if (n >= max_pids)
            return -1;

        /* children of every thread of cur; dedup against both the collected
         * table and the pending stack entries, else a grandchild gets pushed
         * twice and the second pop is (correctly, but wastefully) skipped */
        char tpath[160];
        snprintf(tpath, sizeof(tpath), "%s/%d/task", proc_root, (int)cur);
        DIR *d = opendir(tpath);
        if (!d)
            continue;
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] < '0' || de->d_name[0] > '9')
                continue;
            char cpath[256];
            snprintf(cpath, sizeof(cpath), "%s/%d/task/%s/children",
                     proc_root, (int)cur, de->d_name);
            FILE *f = fopen(cpath, "r");
            if (!f)
                continue;
            int child;
            while (fscanf(f, "%d", &child) == 1) {
                if (child <= 0 || pid_seen(pids, n, (pid_t)child))
                    continue;
                if (n >= max_pids || top >= MAX_PIDS) {
                    fclose(f);
                    closedir(d);
                    return -1;
                }
                stack[top++] = (pid_t)child;
            }
            fclose(f);
        }
        closedir(d);
    }
    return n;
}

/* Read /proc/<pid>/stat and return the parent pid (field 4). The comm field
 * (2nd) is parenthesised and may contain spaces or parens itself, so locate
 * the LAST ')' first and parse after it. Returns 0 on failure. */
static pid_t get_ppid(const char *proc_root, pid_t pid)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/%d/stat", proc_root, (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return 0;

    char line[512];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return 0;
    }
    fclose(f);

    char *rp = strrchr(line, ')');
    if (!rp)
        return 0;
    /* fields after comm: state ppid ... */
    char state_c = 0;
    int ppid = 0;
    if (sscanf(rp + 1, " %c %d", &state_c, &ppid) != 2)
        return 0;
    return (pid_t)ppid;
}

/* Names that mark the TOP of the producer session: container init processes /
 * Android framework roots / the su chain. The walk stops ON one of these and
 * uses IT as the tree root, so every process it spawned -- the compositor AND
 * the apps it activated (KDE launches konsole etc. as direct children of
 * `systemd --user`, not of the compositor) -- is included in the move. Writing the
 * init's own pid into a cgroup file is harmless: it stays put (its cgroup is
 * pinned/immutable or it just moves with the tree, which is exactly what we
 * want for the session manager).
 *
 * Overridable by the caller: `settopapp <inode> stops=name1:name2:...`
 * (":"-separated comm names). A custom list REPLACES the default; include
 * whatever you need from it explicitly. */
static const char *const default_stop_names[] = {
    "init", "systemd",
    "zygote", "zygote64", "app_process",
    "magisk", "magiskd", "su", "daemonsu", "supersu",
    NULL
};

/* Active stop-name list: points at default_stop_names, or at the parsed
 * custom list set once in main() before any lookup. Read-only afterwards. */
static const char *const *stop_names = default_stop_names;

/* Parse "a:b:c" into a NULL-terminated malloc'd vector. Returns NULL on
 * failure (caller falls back to the default list). Empty segments between
 * separators are skipped. */
static const char *const *parse_stop_names(const char *spec)
{
    size_t cap = 8, n = 0;
    const char **v = malloc(cap * sizeof(char *));
    if (!v)
        return NULL;

    const char *p = spec;
    while (*p) {
        const char *sep = strchr(p, ':');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        if (len > 0) {
            char *name = strndup(p, len);
            if (!name)
                break;
            if (n + 1 >= cap) {
                const char **nv = realloc(v, (cap *= 2) * sizeof(char *));
                if (!nv)
                    break;
                v = nv;
            }
            v[n++] = name;
        }
        if (!sep)
            break;
        p = sep + 1;
    }
    if (n == 0) {
        free(v);
        return NULL;
    }
    v[n] = NULL;
    return v;
}

/* True when `pid` itself carries one of the stop names (comm, 15 chars max). */
static bool is_stop_name(const char *proc_root, pid_t pid)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/%d/comm", proc_root, (int)pid);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    char comm[24];
    bool hit = false;
    if (fgets(comm, sizeof(comm), f)) {
        char *nl = strchr(comm, '\n');
        if (nl) *nl = '\0';
        for (const char *const *p = stop_names; *p; p++)
            if (strcmp(comm, *p) == 0) { hit = true; break; }
    }
    fclose(f);
    return hit;
}

/* Read `/proc/<pid>/ns/pid` symlink target (e.g. "pid:[4026531836]").
 * Returns true on success. */
static bool read_pid_ns(const char *proc_root, pid_t pid, char *buf, size_t len)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/%d/ns/pid", proc_root, (int)pid);
    ssize_t n = readlink(path, buf, len - 1);
    if (n <= 0 || (size_t)n >= len)
        return false;
    buf[n] = '\0';
    return true;
}

/* Walk up from `pid` to the session's init process (stopping when crossing out
 * of the origin PID namespace, or on a stop name / pid 1's direct child) and
 * return THAT as the tree root, so the whole desktop session -- compositor plus
 * every app the session manager spawned -- is one tree. Guards against loops
 * (broken /proc) with a depth cap. */
static pid_t find_tree_root(const char *proc_root, pid_t pid)
{
    char origin_ns[64];
    bool has_origin_ns = read_pid_ns(proc_root, pid, origin_ns, sizeof(origin_ns));

    pid_t cur = pid;
    for (int depth = 0; depth < 32; depth++) {
        if (is_stop_name(proc_root, cur))
            return cur;
        pid_t ppid = get_ppid(proc_root, cur);
        if (ppid <= 1)
            return cur;   /* orphaned / reparented: this is the best root */
        if (has_origin_ns) {
            char ppid_ns[64];
            if (read_pid_ns(proc_root, ppid, ppid_ns, sizeof(ppid_ns)) &&
                strcmp(origin_ns, ppid_ns) != 0) {
                return cur; /* crossed out of container PID namespace */
            }
        }
        cur = ppid;
    }
    return cur;
}

static int move_tree(const char *proc_root, pid_t root,
                     const char *cpu_procs, const char *cpuset_procs,
                     const char *what)
{
    pid_t pids[MAX_PIDS];
    int n = collect_tree(proc_root, root, pids, MAX_PIDS);
    if (n <= 0) {
        LOGE("%s: collect_tree(%d) failed (%d)", what, (int)root, n);
        return -1;
    }
    LOGI("%s: %d processes from root %d", what, n, (int)root);

    int moved = 0;
    for (int i = 0; i < n; i++) {
        int ok = 0;
        if (write_cgroup_proc(cpu_procs, pids[i]) == 0)
            ok++;
        if (write_cgroup_proc(cpuset_procs, pids[i]) == 0)
            ok++;
        if (ok > 0)
            moved++;
        else
            LOGI("%s: pid %d skipped (dead?)", what, (int)pids[i]);
    }

    LOGI("%s: moved %d/%d processes", what, moved, n);
    return moved > 0 ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        LOGE("usage: %s pid=<host_pid> [stops=n1:n2:...]", argv[0]);
        LOGE("       %s <pid> restore", argv[0]);
        return 1;
    }

    for (int i = 2; i < argc; i++) {
        if (strncmp(argv[i], "stops=", 6) == 0) {
            const char *const *custom = parse_stop_names(argv[i] + 6);
            if (custom)
                stop_names = custom;
            else
                LOGE("bad stops= spec '%s', using defaults", argv[i] + 6);
        }
    }

    if (argc >= 3 && strcmp(argv[2], "restore") == 0) {
        pid_t root = (pid_t)atoi(argv[1]);
        if (root <= 0) {
            LOGE("restore: bad pid '%s'", argv[1]);
            return 1;
        }
        int rc = move_tree("/proc", root, "/dev/cpuctl/cgroup.procs",
                           "/dev/cpuset/cgroup.procs", "restore");
        if (rc < 0)
            return 2;
        printf("%d\n", (int)root);
        return 0;
    }

    if (strncmp(argv[1], "pid=", 4) != 0) {
        LOGE("usage: %s pid=<host_pid> [stops=n1:n2:...]", argv[0]);
        return 1;
    }
    pid_t direct_pid = (pid_t)atoi(argv[1] + 4);
    if (direct_pid <= 0) {
        LOGE("bad direct pid '%s'", argv[1]);
        return 1;
    }
    pid_t root = find_tree_root("/proc", direct_pid);
    LOGI("direct producer pid %d, tree root %d", (int)direct_pid, (int)root);
    if (!root)
        return 4;

    if (move_tree("/proc", root, "/dev/cpuctl/top-app/cgroup.procs",
                  "/dev/cpuset/top-app/cgroup.procs", "top-app") < 0)
        return 5;

    printf("%d\n", (int)root);
    return 0;
}
