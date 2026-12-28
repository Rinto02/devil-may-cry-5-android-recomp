// Host stand-in for the APK shell: dlopen an app library and run it.
#include "dmc5rt/app_entry.h"
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "dlopen: %s\n", dlerror()); return 3; }
    auto run = (Dmc5AppRunFn)dlsym(h, DMC5_APP_RUN_SYMBOL);
    if (!run) return 4;
    Dmc5AppParams p = {DMC5_APP_ABI, (void *)1, argv[2], "/tmp", nullptr, nullptr};
    int rc = run(&p) ? 1 : 0;
    fflush(nullptr);
    _exit(rc);  // driver threads still running: skip exit handlers
}
