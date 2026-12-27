// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the packet writers of ps4_gnmdriver.c. The guest's command buffer class calls each with the space
// it has reserved and reads the answer: 0, the packets are there and its pointer moves on by that space; anything
// else, they are not, and the next packet goes to the same place. (The two that set up the hardware answer the
// number of dwords they wrote.) A writer with another answer has its packet overwritten without a word.
#include "ps4_gnmdriver.h"
#include "ps4_gnm_metal.h"
#include "ps4_equeue.h"
#include "ps4_videoout.h"
#include "ps4_kernel_sys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x, ...) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #x); \
  fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

// What ps4_gnmdriver.c links against and the writers do not use.
int32_t sceKernelIsNeoMode(void) { return 0; }
bool ps4_equeue_exists(OrbisKernelEqueue eq) { return false; }
int ps4_equeue_add_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, uint16_t flags, uint32_t fflags,
                         int64_t data, uint64_t udata) { abort(); }
bool ps4_equeue_remove_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter) { abort(); }
bool ps4_equeue_trigger_event(OrbisKernelEqueue eq, uint64_t ident, int16_t filter, int64_t data) { abort(); }
int32_t ps4_gnm_metal_process_command_buffers(GuestContext *ctx, uint32_t count, const uint64_t *dcb_gpu_addrs,
                                              const uint32_t *dcb_sizes_in_bytes, const uint64_t *ccb_gpu_addrs,
                                              const uint32_t *ccb_sizes_in_bytes) { abort(); }
int32_t ps4_gnm_metal_process_compute_packets(GuestContext *ctx, const uint32_t *words, uint32_t size_dw,
                                              uint32_t pipe_id, uint32_t queue_slot, uint32_t *read_ptr,
                                              uint32_t ring_size_dw, uint32_t read_base_dw) { abort(); }
void ps4_gnm_metal_reset_compute_queue(uint32_t queue_slot) { abort(); }
void ps4_gnm_metal_destroy(void) { abort(); }
int32_t ps4_videoout_submit_flip(GuestContext *ctx, int32_t handle, int32_t bufferIndex, uint32_t flipMode,
                                 int64_t flipArg, int eop_reason) { abort(); }
int32_t sceVideoOutGetBufferLabelAddress(GuestContext *ctx, int32_t handle, uint64_t *label_addr) {
  *label_addr = 0x40000000ull;
  return 0;
}
uint64_t recomp_vm_alloc_named_aligned(GuestContext *ctx, size_t size, size_t alignment, int prot, int flags,
                                       const char *name) { abort(); }

enum { kSize = 512, kCanary = 0x5CA1AB1E };
static const uint32_t regs[16] = {0x1234, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14};
static GuestContext ctx;

// The dwords of a marker packet as the guest works them out.
static uint32_t marker_size(const char *m) {
  const size_t n = strlen(m);
  return (uint32_t)(((n + 8) >> 2) + ((n + 0xc) >> 3) * 2) + 2;
}

static int64_t w_draw_index(uint32_t *c, uint32_t n) { return sceGnmDrawIndex(c, n, 3, 0x1000, 0, 0); }
static int64_t w_draw_auto(uint32_t *c, uint32_t n) { return sceGnmDrawIndexAuto(c, n, 3, 0); }
static int64_t w_draw_offset(uint32_t *c, uint32_t n) { return sceGnmDrawIndexOffset(c, n, 0, 3, 0); }
static int64_t w_draw_ix_ind(uint32_t *c, uint32_t n) { return sceGnmDrawIndexIndirect(c, n, 0, 2, 2, 3, 0); }
static int64_t w_draw_ind(uint32_t *c, uint32_t n) { return sceGnmDrawIndirect(c, n, 0, 2, 2, 3, 0); }
static int64_t w_draw_ix_multi(uint32_t *c, uint32_t n) { return sceGnmDrawIndexIndirectMulti(c, n, 0, 4, 2, 2, 3, 0); }
static int64_t w_draw_count(uint32_t *c, uint32_t n) { return sceGnmDrawIndexIndirectCountMulti(c, n, 0, 4, 0x1000, 2, 2, 3, 0); }
static int64_t w_dispatch(uint32_t *c, uint32_t n) { return sceGnmDispatchDirect(c, n, 8, 8, 1, 0); }
static int64_t w_dispatch_ind(uint32_t *c, uint32_t n) { return sceGnmDispatchIndirect(c, n, 0x40, 0); }
static int64_t w_dispatch_mec(uint32_t *c, uint32_t n) { return sceGnmDispatchIndirectOnMec(c, n, 0x1000, 0); }
static int64_t w_vs(uint32_t *c, uint32_t n) { return sceGnmSetVsShader(c, n, regs, 0); }
static int64_t w_vs_up(uint32_t *c, uint32_t n) { return sceGnmUpdateVsShader(c, n, regs, 0); }
static int64_t w_ps(uint32_t *c, uint32_t n) { return sceGnmSetPsShader(c, n, regs); }
static int64_t w_ps_none(uint32_t *c, uint32_t n) { return sceGnmSetPsShader(c, n, NULL); }
static int64_t w_ps350(uint32_t *c, uint32_t n) { return sceGnmSetPsShader350(c, n, regs); }
static int64_t w_ps350_none(uint32_t *c, uint32_t n) { return sceGnmSetPsShader350(c, n, NULL); }
static int64_t w_ps350_up(uint32_t *c, uint32_t n) { return sceGnmUpdatePsShader350(c, n, regs); }
static int64_t w_gs(uint32_t *c, uint32_t n) { return sceGnmSetGsShader(c, n, regs); }
static int64_t w_gs_up(uint32_t *c, uint32_t n) { return sceGnmUpdateGsShader(c, n, regs); }
static int64_t w_hs(uint32_t *c, uint32_t n) { return sceGnmSetHsShader(c, n, regs, 0); }
static int64_t w_hs_up(uint32_t *c, uint32_t n) { return sceGnmUpdateHsShader(c, n, regs, 0); }
static int64_t w_es(uint32_t *c, uint32_t n) { return sceGnmSetEsShader(c, n, regs, 0); }
static int64_t w_ls(uint32_t *c, uint32_t n) { return sceGnmSetLsShader(c, n, regs, 0); }
static int64_t w_cs(uint32_t *c, uint32_t n) { return sceGnmSetCsShader(c, n, regs); }
static int64_t w_cs_mod(uint32_t *c, uint32_t n) { return sceGnmSetCsShaderWithModifier(c, n, regs, 0); }
static int64_t w_vgt_reset(uint32_t *c, uint32_t n) { return sceGnmResetVgtControl(c, n); }
static int64_t w_vgt(uint32_t *c, uint32_t n) { return sceGnmSetVgtControl(c, n, 1); }
static int64_t w_gs_rings(uint32_t *c, uint32_t n) { return sceGnmSetGsRingSizes(c, n, 1); }
static int64_t w_wave(uint32_t *c, uint32_t n) { return sceGnmSetWaveLimitMultipliers(c, n, 1); }
static int64_t w_dingdong(uint32_t *c, uint32_t n) { return sceGnmInsertDingDongMarker(c, n); }
static int64_t w_pop(uint32_t *c, uint32_t n) { return sceGnmInsertPopMarker(c, n); }
static int64_t w_push(uint32_t *c, uint32_t n) { return sceGnmInsertPushMarker(c, n, "PrepareA"); }
static int64_t w_push_odd(uint32_t *c, uint32_t n) { return sceGnmInsertPushMarker(c, n, "PrepareAll"); }
static int64_t w_set(uint32_t *c, uint32_t n) { return sceGnmInsertSetMarker(c, n, "Here"); }
static int64_t w_flip(uint32_t *c, uint32_t n) { return sceGnmInsertWaitFlipDone(&ctx, c, n, 1, 0); }
static int64_t w_wait(uint32_t *c, uint32_t n) { return sceGnmComputeWaitOnAddress(c, n, 0x1000, ~0u, 3, 1); }
static int64_t w_draw_init(uint32_t *c, uint32_t n) { return sceGnmDrawInitDefaultHardwareState350(c, n); }
static int64_t w_disp_init(uint32_t *c, uint32_t n) { return sceGnmDispatchInitDefaultHardwareState(c, n); }

typedef struct {
  const char *name;
  int64_t (*write)(uint32_t *cmdbuf, uint32_t size);
  uint32_t size;    // the dwords the guest reserves and moves on by
  bool says_size;   // answers the dwords written (the two that set up the hardware)
} Writer;

static const Writer *writers(size_t *n) {
  static Writer w[] = {
      {"DrawIndex", w_draw_index, 10, false}, {"DrawIndexAuto", w_draw_auto, 7, false},
      {"DrawIndexOffset", w_draw_offset, 9, false}, {"DrawIndexIndirect", w_draw_ix_ind, 9, false},
      {"DrawIndirect", w_draw_ind, 9, false}, {"DrawIndexIndirectMulti", w_draw_ix_multi, 11, false},
      {"DrawIndexIndirectCountMulti", w_draw_count, 16, false}, {"DispatchDirect", w_dispatch, 9, false},
      {"DispatchIndirect", w_dispatch_ind, 7, false}, {"DispatchIndirectOnMec", w_dispatch_mec, 8, false},
      {"SetVsShader", w_vs, 0x1d, false}, {"UpdateVsShader", w_vs_up, 0x1d, false}, {"SetPsShader", w_ps, 0x28, false},
      {"SetPsShader(none)", w_ps_none, 0x28, false}, {"SetPsShader350", w_ps350, 0x28, false},
      {"SetPsShader350(none)", w_ps350_none, 0x28, false}, {"UpdatePsShader350", w_ps350_up, 0x28, false},
      {"SetGsShader", w_gs, 0x1d, false}, {"UpdateGsShader", w_gs_up, 0x1d, false}, {"SetHsShader", w_hs, 0x1e, false},
      {"UpdateHsShader", w_hs_up, 0x1e, false}, {"SetEsShader", w_es, 0x14, false}, {"SetLsShader", w_ls, 0x17, false},
      {"SetCsShader", w_cs, 0x19, false}, {"SetCsShaderWithModifier", w_cs_mod, 0x19, false},
      {"ResetVgtControl", w_vgt_reset, 3, false}, {"SetVgtControl", w_vgt, 3, false},
      {"SetGsRingSizes", w_gs_rings, 3, false}, {"SetWaveLimitMultipliers", w_wave, 3, false},
      {"InsertDingDongMarker", w_dingdong, 4, false}, {"InsertPopMarker", w_pop, 6, false},
      {"InsertPushMarker", w_push, 0, false}, {"InsertPushMarker(odd)", w_push_odd, 0, false},
      {"InsertSetMarker", w_set, 0, false}, {"InsertWaitFlipDone", w_flip, 7, false},
      {"ComputeWaitOnAddress", w_wait, 14, false}, {"DrawInitDefaultHardwareState350", w_draw_init, 0x100, true},
      {"DispatchInitDefaultHardwareState", w_disp_init, 0x100, true},
  };
  *n = sizeof(w) / sizeof(w[0]);
  for (size_t i = 0; i < *n; i++) {
    if (w[i].write == w_push) w[i].size = marker_size("PrepareA");
    if (w[i].write == w_push_odd) w[i].size = marker_size("PrepareAll");
    if (w[i].write == w_set) w[i].size = marker_size("Here");
  }
  return w;
}

// Every writer, into a buffer of canaries: the answer the guest takes for success, whole type 3 packets that end
// exactly where the guest goes on, nothing behind them.
static void case_writers(void) {
  size_t n;
  const Writer *w = writers(&n);
  for (size_t i = 0; i < n; i++) {
    uint32_t buf[kSize];
    for (int k = 0; k < kSize; k++) buf[k] = kCanary;
    const int64_t r = w[i].write(buf, w[i].size);
    CHECK(r == (w[i].says_size ? (int64_t)w[i].size : 0), "%s answers %lld", w[i].name, (long long)r);
    uint32_t at = 0;
    while (at < w[i].size) {
      CHECK(buf[at] >> 30 == 3, "%s: no packet at dword %u (0x%08x)", w[i].name, at, buf[at]);
      at += ((buf[at] >> 16) & 0x3FFF) + 2;
    }
    CHECK(at == w[i].size, "%s: packets end at dword %u, not %u", w[i].name, at, w[i].size);
    for (uint32_t k = w[i].size; k < kSize; k++) CHECK(buf[k] == kCanary, "%s wrote behind its %u dwords", w[i].name, w[i].size);
  }
}

// A compute list as the guest builds it: wait for graphics, then dispatch. Both must be in it, in that order.
static void case_compute_wait(void) {
  uint32_t list[64] = {0}, *p = list;
  if (!sceGnmComputeWaitOnAddress(p, 14, 0x123456780ull, 0xFFFFFFFFu, 3, 1)) p += 14;
  if (!sceGnmDispatchDirect(p, 9, 8, 8, 1, 0)) p += 9;
  int wait = -1, dispatch = -1, at = 0;
  for (int k = 0; k < p - list; k += (int)((list[k] >> 16) & 0x3FFF) + 2, at++) {
    const uint32_t op = (list[k] >> 8) & 0xFF;
    if (op == 0x3C) {
      wait = at;
      CHECK((list[k + 1] & 0x17) == 0x13, "memory, equal");
      CHECK(list[k + 2] == 0x23456780u && list[k + 3] == 1, "address");
      CHECK(list[k + 4] == 1 && list[k + 5] == 0xFFFFFFFFu, "reference and mask");
    }
    if (op == 0x15) dispatch = at;
  }
  CHECK(wait >= 0, "the wait is not in the list");
  CHECK(dispatch > wait, "the dispatch is not behind the wait");
}

// Without the space it needs a writer answers an error and leaves the buffer alone.
static void case_refused(void) {
  size_t n;
  const Writer *w = writers(&n);
  for (size_t i = 0; i < n; i++) {
    uint32_t buf[kSize];
    for (int k = 0; k < kSize; k++) buf[k] = kCanary;
    const int64_t r = w[i].write(buf, w[i].size - 1);
    CHECK(w[i].says_size ? r == 0 : r != 0, "%s answers %lld for a dword too few", w[i].name, (long long)r);
    for (int k = 0; k < kSize; k++) CHECK(buf[k] == kCanary, "%s wrote into a buffer it refused", w[i].name);
  }
}

int main(int argc, char **argv) {
  const char *c = argc == 2 ? argv[1] : "";
  if (!strcmp(c, "writers")) case_writers();
  else if (!strcmp(c, "compute-wait")) case_compute_wait();
  else if (!strcmp(c, "refused")) case_refused();
  else return 2;
  printf("PASS %s\n", c);
  return 0;
}
