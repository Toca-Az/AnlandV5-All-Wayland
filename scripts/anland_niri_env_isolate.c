#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Thread-safe child-process environment isolation shim for Niri.
 *
 * Niri requires FD_MESA_DEBUG=sysmem to avoid Adreno 830 GMEM tiling corruption
 * when OnePlus Game Assistant overlays render concurrently on /dev/kgsl-3d0.
 * Calling unsetenv() inside Niri after startup is not thread-safe, so instead
 * this shim leaves Niri's own environ untouched and strips FD_MESA_DEBUG= from
 * envp at child spawn/exec boundaries (pidfd_spawnp, posix_spawnp, posix_spawn,
 * execve, execvpe, execvp, execv).
 */

extern char **environ;

static bool should_strip_env_entry(const char *entry)
{
    if (!entry)
        return false;
    return strncmp(entry, "FD_MESA_DEBUG=", 14) == 0 ||
           strncmp(entry, "ANLAND_PRELOAD_ONCE=", 20) == 0;
}

static char **filter_envp(char *const envp[], char ***heap_out)
{
    *heap_out = NULL;
    if (!envp)
        return NULL;

    size_t count = 0;
    bool has_stripped = false;
    for (size_t i = 0; envp[i] != NULL; ++i) {
        if (should_strip_env_entry(envp[i]))
            has_stripped = true;
        else
            ++count;
    }
    if (!has_stripped)
        return (char **)envp;

    char **filtered = (char **)malloc((count + 1) * sizeof(char *));
    if (!filtered)
        return (char **)envp;

    size_t j = 0;
    for (size_t i = 0; envp[i] != NULL; ++i) {
        if (!should_strip_env_entry(envp[i]))
            filtered[j++] = envp[i];
    }
    filtered[j] = NULL;
    *heap_out = filtered;
    return filtered;
}

static void *resolve_next(void **slot, const char *name)
{
    void *fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = dlsym(RTLD_NEXT, name);
        __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

int pidfd_spawnp(int *pidfd,
                 const char *file,
                 const posix_spawn_file_actions_t *facts,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[])
{
    typedef int (*fn_t)(int *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "pidfd_spawnp");
    if (!real_fn) {
        errno = ENOSYS;
        return ENOSYS;
    }

    char **heap_env = NULL;
    char **clean_env = filter_envp(envp, &heap_env);
    int rc = real_fn(pidfd, file, facts, attrp, argv, clean_env);
    free(heap_env);
    return rc;
}

int posix_spawnp(pid_t *pid,
                 const char *file,
                 const posix_spawn_file_actions_t *facts,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[])
{
    typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "posix_spawnp");
    if (!real_fn)
        return ENOSYS;

    char **heap_env = NULL;
    char **clean_env = filter_envp(envp, &heap_env);
    int rc = real_fn(pid, file, facts, attrp, argv, clean_env);
    free(heap_env);
    return rc;
}

int posix_spawn(pid_t *pid,
                const char *path,
                const posix_spawn_file_actions_t *facts,
                const posix_spawnattr_t *attrp,
                char *const argv[],
                char *const envp[])
{
    typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "posix_spawn");
    if (!real_fn)
        return ENOSYS;

    char **heap_env = NULL;
    char **clean_env = filter_envp(envp, &heap_env);
    int rc = real_fn(pid, path, facts, attrp, argv, clean_env);
    free(heap_env);
    return rc;
}

int execve(const char *pathname, char *const argv[], char *const envp[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "execve");
    if (!real_fn) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char **clean_env = filter_envp(envp, &heap_env);
    int rc = real_fn(pathname, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    errno = saved_errno;
    return rc;
}

int execvpe(const char *file, char *const argv[], char *const envp[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "execvpe");
    if (!real_fn) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char **clean_env = filter_envp(envp, &heap_env);
    int rc = real_fn(file, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    errno = saved_errno;
    return rc;
}

int execvp(const char *file, char *const argv[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_execvpe = (fn_t)resolve_next(&slot, "execvpe");
    if (!real_execvpe) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char **clean_env = filter_envp(environ, &heap_env);
    int rc = real_execvpe(file, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    errno = saved_errno;
    return rc;
}

int execv(const char *pathname, char *const argv[])
{
    return execve(pathname, argv, environ);
}
