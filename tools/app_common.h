/* Shared by the two app libraries: ABI check, log redirect, bridge setup. */
#pragma once
#include "dmc5rt/app_entry.h"
#include "dmc5rt/com_bridge.h"
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

static inline int app_prepare(const Dmc5AppParams *p) {
    if (!p || p->abi != DMC5_APP_ABI || !p->files_dir || !p->dxvk_dir) return -1;
    if (p->log_path) {
        // Keep the previous run: truncating in place destroyed the
        // crash log when the app was reopened and START pressed
        // again before exporting (2026-12-29 app-closed report).
        std::string prev = std::string(p->log_path) + ".prev";
        rename(p->log_path, prev.c_str());
        int fd = open(p->log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            dup2(fd, 1); dup2(fd, 2); close(fd);
            setvbuf(stdout, nullptr, _IOLBF, 0);
            setvbuf(stderr, nullptr, _IONBF, 0);
        }
    }
    fprintf(stderr,
            "checkpoint app start game_dir=%s files_dir=%s log=%s\n",
            p->game_dir ? p->game_dir : "(none)", p->files_dir,
            p->log_path ? p->log_path : "(none)");
    fflush(stderr);
    std::string files = p->files_dir;
    mkdir((files + "/guest_fs").c_str(), 0700);
    mkdir((files + "/saves").c_str(), 0700);
    setenv("DMC5RT_GUEST_ROOT", (files + "/guest_fs").c_str(), 1);
    setenv("DMC5RT_SAVE_DIR", (files + "/saves").c_str(), 1);
    if (chdir(p->files_dir) != 0) fprintf(stderr, "checkpoint app chdir FAIL\n");
    auto s = dmc5rt::dxvk_shell_setup(dmc5rt::DxvkShellMode::Force, p->dxvk_dir,
                                      p->files_dir, p->native_window);
    fprintf(stderr, "checkpoint app dxvk enabled=%d reason=%s\n",
            s.enabled ? 1 : 0, s.reason);
    return s.enabled ? 0 : -2;
}
