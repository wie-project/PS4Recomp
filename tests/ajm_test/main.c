// Host test for libSceAjm instance ids and asynchronous batch input lifetimes. DRIVECLUB's FMOD
// creates 192 ATRAC9 instances at startup and shuts its audio output down when one fails.
// Build and run (from the repository root, with the
// libatrac9 and minimp3 submodules checked out and libatrac9 built):
//   clang -std=c11 -I pkg/runtime/core -I pkg/runtime/modules/libSceAjm \
//     -I 3rdparty/libatrac9/C/src -I 3rdparty/minimp3 -Wl,-undefined,dynamic_lookup \
//     tests/ajm_test/main.c pkg/runtime/modules/libSceAjm/ps4_ajm.c \
//     pkg/runtime/core/ps4_atrac9_lock.c 3rdparty/libatrac9/libatrac9.a \
//     -o /tmp/ajm_test && /tmp/ajm_test

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ps4_ajm.h"
#include "ps4_atrac9_lock.h"

#define CHECK(cond)                                                                                \
  do {                                                                                             \
    if (!(cond)) {                                                                                 \
      fprintf(stderr, "[ajm-test] FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
      abort();                                                                                     \
    }                                                                                              \
  } while (0)

void shim_sceAjmInitialize(GuestContext *ctx);
void shim_sceAjmModuleRegister(GuestContext *ctx);
void shim_sceAjmInstanceCreate(GuestContext *ctx);
void shim_sceAjmInstanceDestroy(GuestContext *ctx);
void shim_sceAjmFinalize(GuestContext *ctx);

enum { kCodecAt9 = 1, kInstances = 192 };

static uint8_t g_mem[8192];
static GuestContext g_ctx;

// Calls a shim with up to four integer arguments; returns rax.
static uint32_t call(void (*fn)(GuestContext *), uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  g_ctx.rdi = a, g_ctx.rsi = b, g_ctx.rdx = c, g_ctx.rcx = d;
  fn(&g_ctx);
  return (uint32_t)g_ctx.rax;
}

static uint64_t control_job(uint64_t batch, uint32_t instance, uint64_t flags,
                            uint64_t input, uint64_t input_size, uint64_t output, uint64_t output_size) {
  g_ctx.rdi = batch;
  g_ctx.rsi = instance;
  g_ctx.rdx = flags;
  g_ctx.rcx = input;
  g_ctx.r8 = input_size;
  g_ctx.r9 = output;
  g_ctx.rsp = 256;
  uint64_t *stack = (uint64_t *)(g_mem + g_ctx.rsp);
  stack[1] = output_size;
  stack[2] = 0;
  shim_sceAjmBatchJobControlBufferRa(&g_ctx);
  return g_ctx.rax;
}

static void put_bits(uint8_t *data, size_t *bit, uint32_t value, unsigned count) {
  for (unsigned i = count; i > 0; --i, ++*bit)
    if ((value >> (i - 1)) & 1) data[*bit / 8] |= (uint8_t)(0x80u >> (*bit % 8));
}

static void test_frame(uint8_t *data) {
  memset(data, 0, 512);
  size_t bit = 0;
  put_bits(data, &bit, 0, 1);
  put_bits(data, &bit, 0, 1);
  put_bits(data, &bit, 5, 4);
  put_bits(data, &bit, 0, 1);
  put_bits(data, &bit, 1, 2);
  put_bits(data, &bit, 0, 5);
  put_bits(data, &bit, 0, 5);
  put_bits(data, &bit, 0, 4);
  put_bits(data, &bit, 0, 1);
  put_bits(data, &bit, 1, 2);
  put_bits(data, &bit, 0, 2);
  put_bits(data, &bit, 22, 5);
  uint32_t seed = 0x2468ace1u;
  while (bit < 800) {
    seed = seed * 1103515245u + 12345u;
    put_bits(data, &bit, (seed >> 16) & 1, 1);
  }
}

static void test_control_snapshot(uint32_t context, uint32_t blocker, uint32_t instance) {
  const uint8_t config[8] = {0xfe, 0x70, 0x1f, 0xe8};
  memcpy(g_mem + 512, config, sizeof(config));
  memcpy(g_mem + 520, config, sizeof(config));
  OrbisAjmSidebandGaplessDecode gapless = {10000, 256, 0};
  memcpy(g_mem + 528, &gapless, sizeof(gapless));

  uint64_t end = control_job(1024, blocker, 0x6001, 512, 8, 0, 0);
  end = control_job(end, instance, 0x6001, 520, 8, 0, 0);
  end = control_job(end, instance, (1ULL << 45) | 0x2001, 528, 8, 544, 16);
  end = control_job(end, instance, 0x0801, 0, 0, 576, 24);
  end = control_job(end, instance, (1ULL << 45) | 0x2001, 552, 8, 608, 16);
  end = control_job(end, instance, 0x2001, 0, 0, 0, 0);
  test_frame(g_mem + 2048);
  g_ctx.rdi = end;
  g_ctx.rsi = instance;
  g_ctx.rdx = (4ULL << 45) | 1;
  g_ctx.rcx = 2048;
  g_ctx.r8 = 512;
  g_ctx.r9 = 4096;
  g_ctx.rsp = 256;
  uint64_t *stack = (uint64_t *)(g_mem + g_ctx.rsp);
  stack[1] = 1024;
  stack[2] = 704;
  stack[3] = 24;
  stack[4] = 0;
  shim_sceAjmBatchJobRunBufferRa(&g_ctx);
  end = g_ctx.rax;

  pthread_mutex_lock(&ps4_atrac9_lock);
  g_ctx.rdi = context;
  g_ctx.rsi = 1024;
  g_ctx.rdx = end - 1024;
  g_ctx.rcx = 0;
  g_ctx.r8 = 0;
  g_ctx.r9 = 32;
  shim_sceAjmBatchStartBuffer(&g_ctx);
  CHECK(g_ctx.rax == 0);
  const uint32_t batch_id = *(uint32_t *)(g_mem + 32);
  memset(g_mem + 520, 0, 16);
  memset(g_mem + 2048, 0xff, 512);
  pthread_mutex_unlock(&ps4_atrac9_lock);

  CHECK(call(shim_sceAjmBatchWait, context, batch_id, 0xffffffffu, 0) == 0);
  const OrbisAjmSidebandResult *result = (const OrbisAjmSidebandResult *)(g_mem + 544);
  const OrbisAjmSidebandGaplessDecode *saved = (const OrbisAjmSidebandGaplessDecode *)(g_mem + 552);
  CHECK(result->result == 0);
  CHECK(saved->total_samples == 10000 && saved->skip_samples == 256);
  const OrbisAjmSidebandGaplessDecode *dependent = (const OrbisAjmSidebandGaplessDecode *)(g_mem + 616);
  CHECK(dependent->total_samples == 10000 && dependent->skip_samples == 256);
  const OrbisAjmSidebandDecAt9CodecInfo *info = (const OrbisAjmSidebandDecAt9CodecInfo *)(g_mem + 584);
  CHECK(info->super_frame_size == 512 && info->frame_samples == 256);
  const OrbisAjmSidebandResult *run_result = (const OrbisAjmSidebandResult *)(g_mem + 704);
  const OrbisAjmSidebandStream *stream = (const OrbisAjmSidebandStream *)(g_mem + 712);
  CHECK(run_result->result == 0 && stream->output_written == 1024);

  PS4AjmInstanceStats stats;
  CHECK(ps4_ajm_instance_stats(context, instance, &stats) == 0);
  CHECK(stats.jobs == 6 && stats.frames_decoded == 1 && stats.errors == 0);
}

int main(void) {
  g_ctx.mem_base = g_mem;
  g_ctx.mem_size = sizeof g_mem;
  uint32_t *out = (uint32_t *)(g_mem + 16); // guest address 16

  CHECK(call(shim_sceAjmInitialize, 0, 16, 0, 0) == 0);
  const uint32_t context = *out;
  CHECK(call(shim_sceAjmModuleRegister, context, kCodecAt9, 0, 0) == 0);

  static uint32_t ids[kInstances];
  const uint64_t flags = (2u << 3) | (2u << 7); // 2 channels, float
  for (int i = 0; i < kInstances; i++) {
    CHECK(call(shim_sceAjmInstanceCreate, context, kCodecAt9, flags, 16) == 0);
    ids[i] = *out;
    CHECK(ids[i] >> 14 == kCodecAt9);
    CHECK((ids[i] & 0x3FFF) != 0);
    for (int k = 0; k < i; k++) CHECK(ids[k] != ids[i]);
  }

  test_control_snapshot(context, ids[0], ids[1]);

  // A destroyed slot is reused; an unknown or destroyed id is rejected.
  CHECK(call(shim_sceAjmInstanceDestroy, context, ids[100], 0, 0) == 0);
  CHECK(call(shim_sceAjmInstanceDestroy, context, ids[100], 0, 0) == ORBIS_AJM_ERROR_INVALID_INSTANCE);
  CHECK(call(shim_sceAjmInstanceCreate, context, kCodecAt9, flags, 16) == 0);
  CHECK(*out == ids[100]);
  CHECK(call(shim_sceAjmInstanceDestroy, context, 0x3FFF | (kCodecAt9 << 14), 0, 0) ==
        ORBIS_AJM_ERROR_INVALID_INSTANCE);

  for (int i = 0; i < kInstances; i++) CHECK(call(shim_sceAjmInstanceDestroy, context, ids[i], 0, 0) == 0);
  CHECK(call(shim_sceAjmFinalize, context, 0, 0, 0) == 0);
  printf("[ajm-test] ok: %d instances\n", kInstances);
  return 0;
}
