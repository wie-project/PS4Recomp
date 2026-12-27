// memhog: make this Mac behave like a smaller one (no root). Allocates shared MTLBuffers totalling --gb GiB, fills them
// once with incompressible data, makes them GPU-resident (one blit pass) and mlock()s them so macOS can neither compress
// nor swap them. Holds until one of: SIGTERM/SIGINT/SIGHUP, --parent PID gone, --max-s seconds, --stop FILE exists,
// free disk below --disk-floor-gb (swap grows on the same volume), or swap used above --swap-cap-gb.
// Writes "READY <gib>" to stdout once everything is held, "RELEASED <reason>" on exit.
// Build: clang -O2 -fobjc-arc -framework Metal -framework Foundation memhog.m -o memhog
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static double free_disk_gb(void) {
    struct statfs st;
    if (statfs("/System/Volumes/Data", &st) != 0) return 1e9;
    return (double)st.f_bavail * (double)st.f_bsize / 1073741824.0;
}
static double swap_used_gb(void) {
    struct xsw_usage u; size_t n = sizeof(u);
    if (sysctlbyname("vm.swapusage", &u, &n, NULL, 0) != 0) return 0;
    return (double)u.xsu_used / 1073741824.0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        double gb = 16, disk_floor = 10, swap_cap = 12; long max_s = 600; pid_t parent = 0; const char *stop = NULL;
        int chunk_mb = 256, do_mlock = 1;
        for (int i = 1; i < argc; i++) {
            const char *a = argv[i]; const char *v = i + 1 < argc ? argv[i + 1] : NULL;
            if (!strcmp(a, "--gb") && v) { gb = atof(v); i++; }
            else if (!strcmp(a, "--max-s") && v) { max_s = atol(v); i++; }
            else if (!strcmp(a, "--parent") && v) { parent = (pid_t)atol(v); i++; }
            else if (!strcmp(a, "--stop") && v) { stop = v; i++; }
            else if (!strcmp(a, "--disk-floor-gb") && v) { disk_floor = atof(v); i++; }
            else if (!strcmp(a, "--swap-cap-gb") && v) { swap_cap = atof(v); i++; }
            else if (!strcmp(a, "--chunk-mb") && v) { chunk_mb = atoi(v); i++; }
            else if (!strcmp(a, "--no-mlock")) { do_mlock = 0; }
            else { fprintf(stderr, "usage: memhog --gb N [--max-s S] [--parent PID] [--stop FILE] [--disk-floor-gb G] [--swap-cap-gb G] [--no-mlock]\n"); return 2; }
        }
        if (gb <= 0 || gb > 20 || max_s <= 0 || max_s > 1800) { fprintf(stderr, "memhog: refused (gb %.1f in (0,20], max-s %ld in (0,1800])\n", gb, max_s); return 2; }
        signal(SIGTERM, on_sig); signal(SIGINT, on_sig); signal(SIGHUP, on_sig); signal(SIGPIPE, SIG_IGN);
        alarm((unsigned)max_s + 30);  // hard backstop: SIGALRM default action kills us even if the loop stalls
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "memhog: no Metal device\n"); return 3; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSMutableArray<id<MTLBuffer>> *bufs = [NSMutableArray array];
        size_t chunk = (size_t)chunk_mb << 20, want = (size_t)(gb * 1073741824.0), have = 0; size_t locked = 0;
        time_t t0 = time(NULL); const char *why = "signal";
        uint64_t x = 0x9E3779B97F4A7C15ull ^ (uint64_t)getpid();
        while (have < want && !g_stop) {
            size_t n = want - have < chunk ? want - have : chunk;
            id<MTLBuffer> b = [dev newBufferWithLength:n options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
            if (!b) { fprintf(stderr, "memhog: allocation failed at %.2f GiB\n", have / 1073741824.0); break; }
            uint64_t *p = (uint64_t *)b.contents; size_t words = n / 8;
            for (size_t k = 0; k < words; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; p[k] = x; }  // incompressible
            if (do_mlock && mlock(b.contents, n) == 0) locked += n;
            [bufs addObject:b]; have += n;
            if (parent > 0 && kill(parent, 0) != 0) { why = "parent-gone"; g_stop = 1; }
            if (free_disk_gb() < disk_floor) { why = "disk-floor"; g_stop = 1; }
        }
        if (!g_stop) {  // one GPU pass so the buffers are GPU-resident like a game's (read-only touch: copy 4 bytes each)
            id<MTLBuffer> sink = [dev newBufferWithLength:16384 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            for (id<MTLBuffer> b in bufs) [be copyFromBuffer:b sourceOffset:b.length - 4 toBuffer:sink destinationOffset:0 size:4];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            printf("READY %.2f GiB in %lu buffers, mlocked %.2f GiB, %ld s\n", have / 1073741824.0, (unsigned long)bufs.count,
                   locked / 1073741824.0, (long)(time(NULL) - t0));
            fflush(stdout);
        }
        while (!g_stop) {
            usleep(500000);
            if (parent > 0 && kill(parent, 0) != 0) { why = "parent-gone"; break; }
            if (stop && access(stop, F_OK) == 0) { why = "stop-file"; break; }
            if (time(NULL) - t0 >= max_s) { why = "max-s"; break; }
            if (free_disk_gb() < disk_floor) { why = "disk-floor"; break; }
            if (swap_used_gb() > swap_cap) { why = "swap-cap"; break; }
        }
        for (id<MTLBuffer> b in bufs) munlock(b.contents, b.length);
        [bufs removeAllObjects];
        printf("RELEASED %s after %ld s\n", why, (long)(time(NULL) - t0)); fflush(stdout);
    }
    return 0;
}
