// lumen-cli: runs lumen_core from Termux, on the same sources as the app's liblumen.so.
//   lumen-cli probe
//   lumen-cli bench [width height [iters]]     (default 4000 3000 10: the main camera's RAW size)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lumen_core.h"

static int usage() {
    fprintf(stderr, "usage: lumen-cli probe | bench [width height [iters]]\n");
    return 2;
}

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    char* out = nullptr;
    if (!strcmp(argv[1], "probe")) {
        out = lumen_cl_probe();
    } else if (!strcmp(argv[1], "bench")) {
        int w = argc > 3 ? atoi(argv[2]) : 4000, h = argc > 3 ? atoi(argv[3]) : 3000;
        int iters = argc > 4 ? atoi(argv[4]) : 10;
        out = lumen_bin_bench(w, h, iters);
    } else {
        return usage();
    }
    fputs(out ? out : "out of memory\n", stdout);
    bool bad = !out || strstr(out, "MISMATCH");
    lumen_free(out);
    return bad ? 1 : 0;
}
