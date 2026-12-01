// Self-test for hle.c side_file(): a binary built into another folder (build/side_file_test/) still finds the files
// the runtime ships next to build/as64mac, through the build folder compiled in (AS64MAC_BUILD_DIR).
//   mkdir -p build/side_file_test && MAIN=runtime/side_file_test.c OUT=build/side_file_test/t sh tools/build_launcher.sh && build/side_file_test/t
#include <stdio.h>
#include <string.h>

#include "hle.h"

int main(void) {
    static const char *names[] = {"steam/libsteam_api.dylib", "d3dc_helper", "syms.tsv"};
    int bad = 0;
    char p[1100];
    for (int i = 0; i < 3; i++) {
        int ok = side_file(names[i], p, sizeof p);
        printf("%s %s -> %s\n", ok ? "ok  " : "FAIL", names[i], p);
        bad += !ok;
    }
    bad += side_file("no_such_file", p, sizeof p) != 0;  // a missing file reports 0
    puts(bad ? "FAILED" : "all passed");
    return bad != 0;
}
