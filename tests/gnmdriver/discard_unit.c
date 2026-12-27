// Host test of PS4_GUEST_DISCARD (pkg/runtime/core/recomp_guest_discard.h): the word, and the page mechanism it uses
// (recomp_vm_drop_pages): pages the guest gives up leave the footprint at once and read as zero, only whole 16 KiB
// pages inside the range go, neighbours keep their bytes; madvise(MADV_FREE), the old path, keeps them counted.
// Synthetic data. Build and run: tools/discard_unit.sh.
#include "recomp_vm_release.h"
#include "recomp_guest_discard.h"

#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                     \
        }                                                                \
    } while (0)
#define M (1ULL << 20)

static uint64_t footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) == KERN_SUCCESS);
    return info.phys_footprint;
}
static int all(const uint8_t *p, uint64_t n, uint8_t v) {
    for (uint64_t i = 0; i < n; ++i)
        if (p[i] != v) return 0;
    return 1;
}

int main(void) {
    CHECK(recomp_guest_discard_word("1") == 1);
    CHECK(!recomp_guest_discard_word(NULL) && !recomp_guest_discard_word("") && !recomp_guest_discard_word("0") &&
          !recomp_guest_discard_word("11") && !recomp_guest_discard_word("on"));

    const uint64_t len = 64 * M;
    uint8_t *a = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    uint8_t *b = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED);
    memset(a, 0xA5, len);
    memset(b, 0x5A, len);
    const uint64_t f0 = footprint();
    // old path: MADV_FREE leaves them in the footprint (until memory pressure)
    madvise(b, len, MADV_FREE);
    const uint64_t f1 = footprint();
    CHECK(f0 - f1 < 8 * M);
    // new path: a range that is not page aligned at either end: only the whole pages inside go
    const uint64_t lo = 8 * M + 100, hi = 40 * M + 100;
    const uint64_t back = recomp_vm_drop_pages(a + lo, hi - lo);
    const uint64_t f2 = footprint();
    CHECK(back == 32 * M - RECOMP_VM_PAGE);           // [8 MiB + 16 KiB, 40 MiB)
    CHECK(f1 - f2 >= 30 * M);                          // out of the footprint at once
    CHECK(all(a, 8 * M + RECOMP_VM_PAGE, 0xA5));       // the partial page before the range keeps its bytes
    CHECK(all(a + 8 * M + RECOMP_VM_PAGE, 32 * M - RECOMP_VM_PAGE, 0)); // the pages given up read as zero
    CHECK(all(a + 40 * M, len - 40 * M, 0xA5));        // the partial page at the end and after: kept
    // read-only pages are left alone (the guest protected them)
    CHECK(mprotect(a + 48 * M, 4 * M, PROT_READ) == 0);
    CHECK(recomp_vm_drop_pages(a + 48 * M, 4 * M) == 0 && all(a + 48 * M, 4 * M, 0xA5));
    printf("discard_unit: OK (MADV_FREE gave back %llu MiB, drop %llu MiB)\n", (unsigned long long)((f0 - f1) / M),
           (unsigned long long)((f1 - f2) / M));
    return 0;
}
