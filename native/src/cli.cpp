// lumen-cli: runs lumen_core from Termux, on the same sources as the app's liblumen.so.
//   lumen-cli probe
//   lumen-cli bench [width height [iters]]     (default 4000 3000 10: the main camera's RAW size)
//   lumen-cli pool [count bytes [dir]]          (default 8 15000000 $TMPDIR: 8 RAW10 frames)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lumen_core.h"

static int usage() {
    fprintf(stderr, "usage: lumen-cli probe | bench [width height [iters]] | pool [count bytes [dir]]\n");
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
    } else if (!strcmp(argv[1], "pool")) {
        int count = argc > 3 ? atoi(argv[2]) : 8;
        long bytes = argc > 3 ? atol(argv[3]) : 15000000;
        const char* dir = argc > 4 ? argv[4] : getenv("TMPDIR");
        out = lumen_pool_bench(count, static_cast<size_t>(bytes), dir);
    } else {
        return usage();
    }
    fputs(out ? out : "out of memory\n", stdout);
    bool bad = !out || strstr(out, "MISMATCH") || strstr(out, "failed") || strstr(out, "not loadable");
    lumen_free(out);
    return bad ? 1 : 0;
}
