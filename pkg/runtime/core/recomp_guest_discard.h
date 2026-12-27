// PS4_GUEST_DISCARD=1 (default off): guest pages the game gives up leave the process footprint at once. The
// private pages of guest [addr, addr + len) are replaced by untouched (zero) ones (recomp_vm_drop_pages,
// recomp_vm_release.h; only whole host pages inside the range) instead of madvise(MADV_DONTNEED/MADV_FREE), which on
// macOS keeps them counted until memory pressure. The renderer is told (its no-copy buffers over the range hold the
// old pages). Sites: RECOMP_DISCARD_MUNMAP (munmap / VM free), _DECOMMIT (memory pool decommit), _FLEXIBLE
// (sceKernelReleaseFlexibleMemory on part of a mapping), _MADV_FREE (the guest's madvise(MADV_FREE)).
// recomp_guest_discard returns 1 when it handled the range, 0 when the word is off (the caller then does what it did
// before). Kept out of recomp_runtime.h so the recompiled code does not depend on it.
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
struct GuestContext;
enum { RECOMP_DISCARD_MUNMAP = 0, RECOMP_DISCARD_DECOMMIT, RECOMP_DISCARD_FLEXIBLE, RECOMP_DISCARD_MADV_FREE, RECOMP_DISCARD_SITES };
int recomp_guest_discard(struct GuestContext *ctx, uint64_t addr, uint64_t len, int site);
int recomp_guest_discard_on(void);
// Totals since start per site: calls, and bytes whose pages were given back.
void recomp_guest_discard_stats(uint64_t calls[RECOMP_DISCARD_SITES], uint64_t bytes[RECOMP_DISCARD_SITES]);
// The word's rule (tests): "1" on, anything else (NULL included) off.
static inline int recomp_guest_discard_word(const char *w) { return (w && w[0] == '1' && w[1] == 0) ? 1 : 0; }
#ifdef __cplusplus
}
#endif
