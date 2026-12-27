// SPDX-License-Identifier: GPL-2.0-or-later
// gnm-prepare: compiles a pack of Metal texts into a title's library store, then the pipelines of a
// pipelines.rec into its pipeline archive (ps4_gnm_prepare.h), so that the game finds them compiled.
//   gnm-prepare --title-dir <.../Caches/PS4Recomp/<title>> [--pack <file>] [--pipelines <file>] [--jobs N]
//               [--limit N] [--budget-mb N]
// Progress lines on stdout: "prepare|pipelines <done> <total> <already there> <built> <failed> <seconds>".
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "ps4_gnm_compile_options.h"
#include "ps4_gnm_library_store.h"
#include "ps4_gnm_pipeline_archive.h"
#include "ps4_gnm_pipeline_state.h"
#include "ps4_gnm_prepare.h"

int main(int argc, char** argv) {
    std::string dir, pack, pipelines;
    unsigned jobs = 2;
    size_t limit = 0;
    unsigned long long budget = 4096;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--title-dir")) dir = argv[i + 1];
        else if (!strcmp(argv[i], "--pack")) pack = argv[i + 1];
        else if (!strcmp(argv[i], "--pipelines")) pipelines = argv[i + 1];
        else if (!strcmp(argv[i], "--jobs")) jobs = (unsigned)atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--limit")) limit = (size_t)atoll(argv[i + 1]);
        else if (!strcmp(argv[i], "--budget-mb")) budget = strtoull(argv[i + 1], nullptr, 10);
        else return fprintf(stderr, "unknown option %s\n", argv[i]), 2;
    }
    if (dir.empty() || (pack.empty() && pipelines.empty()))
        return fprintf(stderr, "usage: gnm-prepare --title-dir D [--pack F] [--pipelines F] [--jobs N]\n"), 2;
    @autoreleasepool {
        std::vector<uint8_t> bytes, rec;
        if (!pack.empty() && !ps4gnm_prepare::ReadFile(pack, &bytes)) return perror(pack.c_str()), 1;
        if (!pipelines.empty() && !ps4gnm_prepare::ReadFile(pipelines, &rec)) return perror(pipelines.c_str()), 1;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return fprintf(stderr, "no Metal device\n"), 1;
        if (!ps4gnm_lib_store::Open(dev, dir, ps4gnm::ShaderCompileOptions(), (uint64_t)budget << 20)) return 1;
        const double t0 = CFAbsoluteTimeGetCurrent();
        auto line = [&](const char* what, const ps4gnm_prepare::Progress& p) {
            printf("%s %zu %zu %zu %zu %zu %.0f\n", what, p.done, p.total, p.present, p.stored, p.failed,
                   CFAbsoluteTimeGetCurrent() - t0);
            fflush(stdout);
        };
        size_t failed = 0;
        if (!pack.empty())
            failed += ps4gnm_prepare::Run(dev, bytes, jobs, limit, [&](const ps4gnm_prepare::Progress& p) { line("prepare", p); }).failed;
        if (!pipelines.empty()) {
            const std::string msl = dir + "/msl";
            [[NSFileManager defaultManager] createDirectoryAtPath:@(msl.c_str()) withIntermediateDirectories:YES
                                                       attributes:nil error:nil];
            setenv("PS4_GNM_PSO_BULK", "1", 0); // what earlier preparations wrote counts as present
            if (!ps4gnm_pso_archive::Open(dev, msl, (uint64_t)budget << 20) || ps4gnm_pso_archive::LookupOnly())
                return fprintf(stderr, "cannot write the pipeline archive in %s\n", msl.c_str()), 1;
            ps4gnm_pso_archive::WritePrepared(); // predicted, not used: the game leaves them on disk until it asks
            std::vector<uint64_t> built;
            failed += ps4gnm_prepare::RunPipelines(dev, ps4gnm_pipeline_state::Records(rec.data(), rec.size()), jobs,
                                                   [&](const ps4gnm_prepare::Progress& p) { line("pipelines", p); }, &built).failed;
            // the renderer builds a pipeline of this list in the frame (from the archive) instead of in the background
            if (FILE* f = fopen((msl + "/pipelines.bin").c_str(), "ab")) {
                fwrite(built.data(), sizeof(uint64_t), built.size(), f);
                fclose(f);
            }
        }
        ps4gnm_lib_store::PrintStats();
        return failed ? 3 : 0;
    }
}
