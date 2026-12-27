#pragma once
/* ABI between the APK shell and a player-built library (libdmc5game.so
 * or the libdmc5apptest.so probe, both built on the phone by
 * tools/build_app_lib.sh). The library carries its own runtime copy;
 * only these plain C types cross the boundary. */
#include <stdint.h>
#define DMC5_APP_ABI 1
typedef struct Dmc5AppParams {
    uint32_t abi;            /* DMC5_APP_ABI */
    void *native_window;     /* ANativeWindow*, caller keeps a reference */
    const char *dxvk_dir;    /* dir with libdxvk_*.so and libSDL3.so */
    const char *files_dir;   /* writable: saves, guest_fs, DXVK logs */
    const char *game_dir;    /* player's own game folder (may be NULL) */
    const char *log_path;    /* stdout/stderr go here (may be NULL) */
} Dmc5AppParams;
/* Runs on the calling thread until the game returns or exits.
 * 0 = finished, negative = setup failure (reason is in the log). */
typedef int (*Dmc5AppRunFn)(const Dmc5AppParams *);
#define DMC5_APP_RUN_SYMBOL "dmc5_app_run"
