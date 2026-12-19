#define _GNU_SOURCE
#include <stdlib.h>

/*
 * Steam's steamwebhelper.sh exports LIBGL_KOPPER_DISABLE=true (and is
 * restored by Steam self-updates). With Xwayland DRI3 enabled, Zink
 * requires Kopper enabled to use DRI3 swapchains instead of falling back
 * to llvmpipe. Preload this shim in /usr/local/bin/steam to clear it.
 */
__attribute__((constructor))
static void anland_steam_env_init(void) {
    unsetenv("LIBGL_KOPPER_DISABLE");
}
