// SPDX-License-Identifier: GPL-2.0-or-later
// Plays synthetic scenes through the real GNM driver with its caches on, and tells what had to be compiled
// (ps4_gnm_compile_gate). One process a scene, as a session of a game; tools/gnm_cache_unit.sh runs it with
// the driver's test rig (tests/gnmdriver/gpu: rig.h, cases.mm).
//   cache_play <quit|kill|now> <case> <times>     quit: saves as a quit does; kill: SIGKILL after the last frame;
//                                                  now: SIGKILL as soon as it was drawn once
#include "rig.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

extern "C" uint64_t ps4_gnm_compile_gate(char* out, size_t n);
extern "C" void ps4_gnm_pso_archive_save_for_quit(double timeout_s);

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    alarm(60);
    for (const Case& c : Cases()) {
        if (strcmp(c.name, argv[2])) continue;
        @autoreleasepool {
            for (int i = 0; i < atoi(argv[3]); ++i) {
                c.fn();
                Idle();
                if (!strcmp(argv[1], "now")) kill(getpid(), SIGKILL);
                usleep(60000); // what was left out of the picture is there the next time
            }
            char b[512];
            ps4_gnm_compile_gate(b, sizeof(b));
            printf("%s %s\n", argv[2], b);
            fflush(stdout);
            if (!strcmp(argv[1], "kill")) kill(getpid(), SIGKILL);
            ps4_gnm_pso_archive_save_for_quit(20);
        }
        _exit(0);
    }
    return 2;
}
