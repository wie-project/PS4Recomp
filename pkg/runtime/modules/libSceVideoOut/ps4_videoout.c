#include "ps4_videoout.h"
#include "ps4_metal_screen.h"
#include "ps4_vblank_clock.h"
#include "ps4_kernel_sys.h"

int ps4_gnm_metal_present(GuestContext *ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                          uint32_t tiling_mode, uint32_t pixel_format, void (*on_reached)(void *),
                          void (*on_done)(void *), void *arg);
int ps4_gnm_read_display_cpu(GuestContext *ctx, uint64_t addr, uint32_t width, uint32_t height, uint32_t pitch,
                             uint32_t tiling_mode, uint32_t pixel_format, uint8_t *out_bgra);
// Wakes the command processor's wait thread (ps4_gnm_metal.mm); weak: not every test links it.
void ps4_gnm_metal_flip_label_released(void) __attribute__((weak));
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>

#define MAX_VIDEO_HANDLES 8
#define MAX_FRAME_BUFFERS PS4_VIDEO_OUT_MAX_BUFFERS
#define MAX_EQUEUES_PER_PORT 16

// One sceVideoOutRegisterBuffers call: buffers that share an attribute (a buffer set). Its index
// is the call's return value and the argument of sceVideoOutUnregisterBuffers.
typedef struct {
    int count; // registered buffers of the set; 0 = free
    OrbisVideoOutBufferAttribute attr;
} VideoOutBufferSet;

typedef struct {
    int in_use;
    int32_t handle;
    OrbisVideoOutBufferAttribute attr; // of the latest registered set
    uint64_t buffers[MAX_FRAME_BUFFERS];
    int8_t bufferSet[MAX_FRAME_BUFFERS]; // set of each buffer index, -1 = not registered
    VideoOutBufferSet sets[PS4_VIDEO_OUT_MAX_BUFFER_SETS];
    OrbisKernelEqueue flipQueues[MAX_EQUEUES_PER_PORT];
    int flipQueueCount;
    int32_t flipRate;
    OrbisVideoOutFlipStatus flipStatus;
    pthread_mutex_t mutex;

    pthread_cond_t vblankCond;
    SceVideoOutVblankStatus vblankStatus;
    OrbisKernelEqueue vblankQueues[MAX_EQUEUES_PER_PORT];
    int vblankQueueCount;

    // Flip labels (sceVideoOutGetBufferLabelAddress): one 64-bit word per buffer index, in guest
    // memory so the command processor can poll them. A GPU flip (sceGnmSubmitAndFlipCommandBuffers)
    // sets its buffer's label to 1 when the command processor reaches the flip; the next flip that
    // completes clears the label of the buffer flipped before it (shadPS4: Flip clears prev_index).
    // sceGnmInsertWaitFlipDone waits for a label to be 0. Allocated on first use and kept for the
    // slot when the handle is closed.
    uint64_t labelsGuest;
    uint64_t *labels;
    int32_t prevIndex; // buffer of the last completed flip, -1 = none
} VideoOutHandle;

static VideoOutHandle g_video_handles[MAX_VIDEO_HANDLES];
static pthread_mutex_t g_video_table_mutex = PTHREAD_MUTEX_INITIALIZER;
static int32_t g_next_video_handle = 1;

static pthread_t g_vblank_thread;
static int g_vblank_thread_started = 0;
static volatile int g_vblank_thread_running = 1;

static inline uint64_t get_time_usec(void) {
    return sceKernelGetProcessTime();
}

static inline uint64_t get_fake_tsc(void) {
    return sceKernelReadTsc();
}

// Vblanks on the guest's 60 Hz timeline (ps4_vblank_clock.h), whatever the host display's
// refresh: the same ticks the presenter flips on when the display cannot pace the guest. Each
// tick is a deadline of the timeline, so the rate does not drift with the thread's wake-up
// latency. A thread that oversleeps (the host was busy or asleep) counts the vblanks it missed
// and posts one event, like a reader of the hardware counter.
static void *vblank_thread_func(void *arg) {
    (void)arg;
    if (!ps4_vblank_thread_realtime()) fprintf(stderr, "[videoout] vblank thread: no real-time policy; vblanks may come late\n");
    const uint64_t epoch = ps4_vblank_epoch_ns();
    uint64_t tick = ps4_vblank_ticks_at(epoch, ps4_vblank_now_ns());

    while (g_vblank_thread_running) {
        ps4_vblank_wait_until_ns(ps4_vblank_tick_ns(epoch, tick + 1));
        const uint64_t now_tick = ps4_vblank_ticks_at(epoch, ps4_vblank_now_ns());
        const uint64_t elapsed = now_tick - tick;
        tick = now_tick;

        pthread_mutex_lock(&g_video_table_mutex);
        for (int i = 0; i < MAX_VIDEO_HANDLES; i++) {
            VideoOutHandle *vh = &g_video_handles[i];
            if (!vh->in_use) continue;

            pthread_mutex_lock(&vh->mutex);
            vh->vblankStatus.count += elapsed;
            vh->vblankStatus.process_time = get_time_usec();
            vh->vblankStatus.tsc = get_fake_tsc();

            pthread_cond_broadcast(&vh->vblankCond);

            uint64_t vblank_time_12b = vh->vblankStatus.tsc & 0xfffULL;
            uint64_t vblank_counter_4b = (uint64_t)(vh->vblankStatus.count & 0xfULL);
            uint64_t vblank_event_data = vblank_time_12b | (vblank_counter_4b << 12) | ((uint64_t)vh->vblankStatus.count << 16);

            for (int q = 0; q < vh->vblankQueueCount; q++) {
                if (vh->vblankQueues[q] > 0) {
                    ps4_equeue_trigger_event(vh->vblankQueues[q], VIDEO_OUT_EVENT_VBLANK, ORBIS_KERNEL_EVFILT_VIDEO_OUT,
                                             (int64_t)vblank_event_data);
                }
            }
            pthread_mutex_unlock(&vh->mutex);
        }
        pthread_mutex_unlock(&g_video_table_mutex);
    }
    return NULL;
}

static VideoOutHandle *find_video_handle_locked(int32_t handle) {
    if (handle <= 0) return NULL;
    for (int i = 0; i < MAX_VIDEO_HANDLES; i++) {
        if (g_video_handles[i].in_use && g_video_handles[i].handle == handle) {
            return &g_video_handles[i];
        }
    }
    return NULL;
}

int32_t sceVideoOutOpen(int32_t userId, int32_t busType, int32_t index, const void *param) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = NULL;
    for (int i = 0; i < MAX_VIDEO_HANDLES; i++) {
        if (!g_video_handles[i].in_use) {
            vh = &g_video_handles[i];
            break;
        }
    }

    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -ENOMEM;
    }

    vh->handle = g_next_video_handle++;
    vh->in_use = 1;
    memset(vh->buffers, 0, sizeof(vh->buffers));
    memset(vh->bufferSet, -1, sizeof(vh->bufferSet));
    memset(vh->sets, 0, sizeof(vh->sets));
    vh->flipQueueCount = 0;
    memset(vh->flipQueues, 0, sizeof(vh->flipQueues));
    vh->flipRate = 0;
    vh->vblankQueueCount = 0;
    memset(&vh->attr, 0, sizeof(vh->attr));
    memset(&vh->flipStatus, 0, sizeof(vh->flipStatus));
    memset(&vh->vblankStatus, 0, sizeof(vh->vblankStatus));
    memset(vh->vblankQueues, 0, sizeof(vh->vblankQueues));
    if (vh->labels) memset(vh->labels, 0, MAX_FRAME_BUFFERS * sizeof(uint64_t));
    vh->prevIndex = -1;
    pthread_mutex_init(&vh->mutex, NULL);
    pthread_cond_init(&vh->vblankCond, NULL);

    if (!g_vblank_thread_started) {
        g_vblank_thread_running = 1;
        pthread_create(&g_vblank_thread, NULL, vblank_thread_func, NULL);
        g_vblank_thread_started = 1;
    }

    int32_t ret = vh->handle;
    pthread_mutex_unlock(&g_video_table_mutex);

    ps4_stall_watchdog_arm();

    // Initialize native macOS Metal screen
    ps4_metal_screen_init(1920, 1080, "PS4Recomp - Native Metal Screen");

    return ret;
}

int32_t sceVideoOutClose(int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_lock(&vh->mutex);
    vh->in_use = 0;
    pthread_cond_broadcast(&vh->vblankCond);
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_destroy(&vh->mutex);
    pthread_cond_destroy(&vh->vblankCond);

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

void ps4_videoout_destroy(void) {
    if (g_vblank_thread_started) {
        g_vblank_thread_running = 0;
        pthread_join(g_vblank_thread, NULL);
        g_vblank_thread_started = 0;
    }
    pthread_mutex_lock(&g_video_table_mutex);
    for (int i = 0; i < MAX_VIDEO_HANDLES; i++) {
        if (g_video_handles[i].in_use) {
            pthread_mutex_destroy(&g_video_handles[i].mutex);
            pthread_cond_destroy(&g_video_handles[i].vblankCond);
            g_video_handles[i].in_use = 0;
        }
    }
    pthread_mutex_unlock(&g_video_table_mutex);
}

void sceVideoOutSetBufferAttribute(OrbisVideoOutBufferAttribute *attr, uint32_t pixelFormat, uint32_t tilingMode, uint32_t aspectRatio, uint32_t width, uint32_t height, uint32_t pitch) {
    if (!attr) return;
    memset(attr, 0, sizeof *attr);
    attr->format = (int32_t)pixelFormat;
    attr->tmode = (int32_t)tilingMode;
    attr->aspect = (int32_t)aspectRatio;
    attr->width = width;
    attr->height = height;
    attr->pixelPitch = pitch;
    attr->option = ORBIS_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE;
}

static uint32_t validate_video_out_buffer_attribute(const OrbisVideoOutBufferAttribute *attr) {
    if (attr->reserved0 || attr->reserved1) return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    if (attr->aspect != 0) return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    if (attr->width > attr->pixelPitch) return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    if (attr->tmode < 0 || attr->tmode > 1) return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    return 0;
}

int32_t sceVideoOutRegisterBuffers(int32_t handle, int32_t startIndex, void * const *bufferArray, int32_t bufferCount, const OrbisVideoOutBufferAttribute *attr) {
    if (!bufferArray || !attr) return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);

    // the checks in the order of the system library
    uint32_t err = 0;
    int set = -1;
    for (int k = 0; k < PS4_VIDEO_OUT_MAX_BUFFER_SETS && set < 0; k++)
        if (vh->sets[k].count == 0) set = k;
    if (set < 0) {
        err = ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    } else if (startIndex < 0 || bufferCount <= 0 || startIndex >= MAX_FRAME_BUFFERS || bufferCount > MAX_FRAME_BUFFERS ||
               startIndex + bufferCount > MAX_FRAME_BUFFERS) {
        err = ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    } else {
        for (int i = 0; i < bufferCount && !err; i++)
            if (vh->bufferSet[startIndex + i] >= 0) err = ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }
    if (!err) err = validate_video_out_buffer_attribute(attr);
    if (err) {
        pthread_mutex_unlock(&vh->mutex);
        fprintf(stderr, "[videoout] RegisterBuffers(handle=%d, start=%d, count=%d) failed: 0x%08x\n", handle, startIndex,
                bufferCount, err);
        return (int32_t)err;
    }
    for (int i = 0; i < bufferCount; i++) {
        vh->buffers[startIndex + i] = (uint64_t)bufferArray[i];
        vh->bufferSet[startIndex + i] = (int8_t)set;
        if (vh->labels) __atomic_store_n(&vh->labels[startIndex + i], 0, __ATOMIC_RELEASE);
    }
    vh->sets[set].count = bufferCount;
    vh->sets[set].attr = *attr;
    vh->attr = *attr;
    pthread_mutex_unlock(&vh->mutex);
    fprintf(stderr, "[videoout] RegisterBuffers(handle=%d, start=%d, count=%d): set %d, %ux%u pitch %u, fmt 0x%x, tmode %d, option 0x%x\n",
            handle, startIndex, bufferCount, set, attr->width, attr->height, attr->pixelPitch, (unsigned)attr->format,
            attr->tmode, attr->option);
    return set;
}

int32_t sceVideoOutSubmitChangeBufferAttribute(int32_t handle, int32_t attributeIndex,
                                               const OrbisVideoOutBufferAttribute *attr) {
    if (!attr) return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;

    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);

    uint32_t err = 0;
    if (attributeIndex < 0 || attributeIndex >= PS4_VIDEO_OUT_MAX_BUFFER_SETS ||
        vh->sets[attributeIndex].count == 0) {
        err = ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    } else {
        err = validate_video_out_buffer_attribute(attr);
    }
    if (err) {
        pthread_mutex_unlock(&vh->mutex);
        fprintf(stderr, "[videoout] SubmitChangeBufferAttribute(handle=%d, index=%d) failed: 0x%08x\n",
                handle, attributeIndex, err);
        return (int32_t)err;
    }

    vh->sets[attributeIndex].attr = *attr;
    pthread_mutex_unlock(&vh->mutex);
    fprintf(stderr,
            "[videoout] SubmitChangeBufferAttribute(handle=%d, index=%d): %ux%u pitch %u, fmt 0x%x, tmode %d, option 0x%x\n",
            handle, attributeIndex, attr->width, attr->height, attr->pixelPitch,
            (unsigned)attr->format, attr->tmode, attr->option);
    return 0;
}

int32_t sceVideoOutSetFlipRate(int32_t handle, int32_t fliprate) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_lock(&vh->mutex);
    if (vh->flipRate != fliprate) fprintf(stderr, "[videoout] SetFlipRate(handle=%d, rate=%d)\n", handle, fliprate);
    vh->flipRate = fliprate;
    ps4_metal_screen_set_guest_flip_rate(fliprate);
    pthread_mutex_unlock(&vh->mutex);

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

// The flip and vblank events of a port are registered in the queue as shadPS4 does
// (sceVideoOutAddFlipEvent: ident Flip or Vblank, filter VideoOut) and triggered by the flips and
// vblanks of the ports that list the queue.
int32_t sceVideoOutAddFlipEvent(OrbisKernelEqueue eq, int32_t handle, void *flipArg) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    if (ps4_equeue_add_event(eq, VIDEO_OUT_EVENT_FLIP, ORBIS_KERNEL_EVFILT_VIDEO_OUT, ORBIS_KERNEL_EV_ADD, 0, 0,
                             (uint64_t)(uintptr_t)flipArg) != 0) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    pthread_mutex_lock(&vh->mutex);
    int found = 0;
    for (int i = 0; i < vh->flipQueueCount; i++) {
        if (vh->flipQueues[i] == eq) {
            found = 1;
            break;
        }
    }
    if (!found && vh->flipQueueCount < MAX_EQUEUES_PER_PORT) {
        vh->flipQueues[vh->flipQueueCount] = eq;
        vh->flipQueueCount++;
    }
    pthread_mutex_unlock(&vh->mutex);

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

// Number of flips submitted so far (debug clock for PS4_PAD_CLOCK=frames).
volatile uint64_t g_ps4_videoout_flip_count;

// A flip completes when the GPU has executed the frame's presentation (like the display engine
// flipping after the GPU wrote the buffer): flip status and the flip event are updated then.
typedef struct PendingFlip {
    int32_t handle;
    int32_t bufferIndex;
    int64_t flipArg;
    uint64_t *lock; // flip label set to 1 when the command processor reaches the flip, or NULL
} PendingFlip;

// The command processor has reached a GPU flip: its buffer is locked until the next flip completes.
static void lock_flip_label(void *arg) {
    const PendingFlip *pf = (const PendingFlip *)arg;
    if (pf->lock) __atomic_store_n(pf->lock, 1, __ATOMIC_RELEASE);
}

static void finish_flip(const PendingFlip *pf) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(pf->handle);
    if (vh) {
        pthread_mutex_lock(&vh->mutex);
        vh->flipStatus.num++;
        vh->flipStatus.flipArg = pf->flipArg;
        vh->flipStatus.currentBuffer = pf->bufferIndex;
        if (vh->flipStatus.numFlipPending > 0) vh->flipStatus.numFlipPending--;
        if (vh->flipStatus.numGpuFlipPending > 0) vh->flipStatus.numGpuFlipPending--;
        vh->flipStatus.ptime = get_time_usec();
        vh->flipStatus.stime = get_fake_tsc();
        // the flip of the buffer flipped before this one is over: clear its label
        const int released = vh->labels && vh->prevIndex >= 0;
        if (released) __atomic_store_n(&vh->labels[vh->prevIndex], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&vh->prevIndex, pf->bufferIndex, __ATOMIC_RELAXED);
        // a command processor waiting for that label continues now, not at its next poll
        if (released && ps4_gnm_metal_flip_label_released) ps4_gnm_metal_flip_label_released();
        // Event data: low 12 bits of the timestamp, 4-bit flip counter, flip argument above.
        uint64_t time_12b = vh->flipStatus.stime & 0xfffULL;
        uint64_t counter_4b = (uint64_t)(vh->flipStatus.num & 0xfULL);
        uint64_t event_data = time_12b | (counter_4b << 12) | ((uint64_t)pf->flipArg << 16);
        for (int q = 0; q < vh->flipQueueCount; q++) {
            if (vh->flipQueues[q] > 0) {
                ps4_equeue_trigger_event(vh->flipQueues[q], VIDEO_OUT_EVENT_FLIP, ORBIS_KERNEL_EVFILT_VIDEO_OUT,
                                         (int64_t)event_data);
            }
        }
        pthread_mutex_unlock(&vh->mutex);
    }
    pthread_mutex_unlock(&g_video_table_mutex);
}

static void complete_flip(void *arg) {
    finish_flip((const PendingFlip *)arg);
    free(arg);
}

// A rejected flip is logged in full the first time per error code, then at powers of two.
static void log_rejected_flip(int32_t handle, int32_t bufferIndex, uint32_t err, uint32_t *counter) {
    const uint32_t n = __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED);
    if (n == 1)
        fprintf(stderr, "[videoout] SubmitFlip(handle=%d, index=%d) rejected: 0x%08x\n", handle, bufferIndex, err);
    else if ((n & (n - 1)) == 0)
        fprintf(stderr, "[videoout] SubmitFlip(handle=%d, index=%d) rejected: 0x%08x (x%u)\n", handle, bufferIndex, err, n);
}

// Under vh->mutex: the handle's flip labels, allocated in guest memory on first use (NULL if that
// fails or there is no context to allocate with).
static uint64_t *flip_labels_locked(GuestContext *ctx, VideoOutHandle *vh) {
    if (vh->labels || !ctx) return vh->labels;
    GuestContext *proc = ctx->process_ctx ? ctx->process_ctx : ctx;
    const size_t size = 4096; // MAX_FRAME_BUFFERS words, rounded up to a page
    const uint64_t addr = recomp_vm_alloc_named_aligned(proc, size, 4096, PROT_READ | PROT_WRITE, 0, "videoout_labels");
    if (addr == 0 || addr == (uint64_t)-1) { // the allocator reports failure as -1
        static uint32_t s_failures;
        const uint32_t n = __atomic_add_fetch(&s_failures, 1, __ATOMIC_RELAXED);
        if ((n & (n - 1)) == 0)
            fprintf(stderr, "[videoout] flip labels of handle %d: no guest memory (x%u)\n", vh->handle, n);
        return NULL;
    }
    memset(proc->mem_base + addr, 0, size);
    vh->labels = (uint64_t *)(proc->mem_base + addr);
    __atomic_store_n(&vh->labelsGuest, addr, __ATOMIC_RELEASE);
    return vh->labels;
}

int ps4_videoout_flip_label_info(uint64_t addr, int32_t *handle, int32_t *index, int32_t *prev_index) {
    for (int i = 0; i < MAX_VIDEO_HANDLES; i++) {
        VideoOutHandle *vh = &g_video_handles[i];
        const uint64_t base = __atomic_load_n(&vh->labelsGuest, __ATOMIC_ACQUIRE);
        if (!base || addr < base || addr >= base + MAX_FRAME_BUFFERS * sizeof(uint64_t)) continue;
        if (handle) *handle = __atomic_load_n(&vh->handle, __ATOMIC_RELAXED);
        if (index) *index = (int32_t)((addr - base) / sizeof(uint64_t));
        if (prev_index) *prev_index = __atomic_load_n(&vh->prevIndex, __ATOMIC_RELAXED);
        return 1;
    }
    return 0;
}

int ps4_videoout_is_flip_label(uint64_t addr) {
    return ps4_videoout_flip_label_info(addr, NULL, NULL, NULL);
}

int32_t sceVideoOutGetBufferLabelAddress(GuestContext *ctx, int32_t handle, uint64_t *label_addr) {
    if (!label_addr) return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    const uint64_t *labels = flip_labels_locked(ctx, vh);
    *label_addr = vh->labelsGuest;
    pthread_mutex_unlock(&vh->mutex);
    // the system library returns the number of labels
    return labels ? MAX_FRAME_BUFFERS : (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
}

int32_t sceVideoOutSubmitFlip(GuestContext *ctx, int32_t handle, int32_t bufferIndex, uint32_t flipMode, int64_t flipArg) {
    return ps4_videoout_submit_flip(ctx, handle, bufferIndex, flipMode, flipArg, 0);
}

int32_t ps4_videoout_submit_flip(GuestContext *ctx, int32_t handle, int32_t bufferIndex, uint32_t flipMode,
                                 int64_t flipArg, int gpu_flip) {
    static uint32_t s_last_mode = ~0u;
    static uint32_t s_rejected_handle, s_rejected_index;
    if (__atomic_exchange_n(&s_last_mode, flipMode, __ATOMIC_RELAXED) != flipMode)
        fprintf(stderr, "[videoout] SubmitFlip flip mode %u\n", flipMode);
    ps4_metal_screen_set_guest_flip_mode((int)flipMode);
    __atomic_fetch_add(&g_ps4_videoout_flip_count, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        log_rejected_flip(handle, bufferIndex, ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE, &s_rejected_handle);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&vh->mutex);
    // bufferIndex -1 is a flip without a display buffer (blank frame): it only completes the flip.
    if (bufferIndex != -1 && (bufferIndex < 0 || bufferIndex >= MAX_FRAME_BUFFERS || vh->bufferSet[bufferIndex] < 0)) {
        pthread_mutex_unlock(&vh->mutex);
        pthread_mutex_unlock(&g_video_table_mutex);
        log_rejected_flip(handle, bufferIndex, ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX, &s_rejected_index);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX;
    }
    const uint64_t guest_buf_vaddr = bufferIndex >= 0 ? vh->buffers[bufferIndex] : 0;
    const VideoOutBufferSet *bset = bufferIndex >= 0 ? &vh->sets[vh->bufferSet[bufferIndex]] : NULL;
    const OrbisVideoOutBufferAttribute attr = bset ? bset->attr : vh->attr;
    // the frames the display may hold follow the flipped buffer's own set
    const int set_buffers = bset ? bset->count : 0;
    uint64_t *lock = NULL;
    if (gpu_flip && bufferIndex >= 0 && flip_labels_locked(ctx, vh)) lock = &vh->labels[bufferIndex];
    vh->flipStatus.numFlipPending++;
    vh->flipStatus.numGpuFlipPending++;
    vh->flipStatus.submit_tsc = sceKernelReadTsc();
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);

    if (set_buffers > 0) ps4_metal_screen_set_hold_depth(set_buffers);

    PendingFlip *pf = (PendingFlip *)malloc(sizeof(PendingFlip));
    if (pf) {
        pf->handle = handle;
        pf->bufferIndex = bufferIndex;
        pf->flipArg = flipArg;
        pf->lock = lock;
    }
    // No VideoOut lock is held while presenting: the completion may run on the GPU completion
    // thread at any time and takes the locks itself.
    int queued = 0;
    if (ctx && guest_buf_vaddr != 0) {
        int width = attr.width > 0 ? (int)attr.width : 1920;
        int height = attr.height > 0 ? (int)attr.height : 1080;
        uint32_t pitch_px = attr.pixelPitch > 0 ? attr.pixelPitch : (uint32_t)width;
        static uint64_t s_presents;
        ps4_stall_watchdog_note_present();
        if ((s_presents++ % 300) == 0)
            fprintf(stderr, "[videoout] Presenting frame %lld (buffer %d, %dx%d, tmode %d, fmt 0x%x)\n", (long long)flipArg,
                    bufferIndex, width, height, attr.tmode, (unsigned)attr.format);
        // GPU-rendered display buffer: present straight from the Metal render target.
        if (pf && ps4_gnm_metal_present(ctx, guest_buf_vaddr, (uint32_t)width, (uint32_t)height, pitch_px,
                                        (uint32_t)attr.tmode, (uint32_t)attr.format, lock_flip_label, complete_flip,
                                        pf)) {
            queued = 1;
        } else {
            // Otherwise detile the guest memory on the CPU.
            static uint8_t *s_buf;
            static size_t s_buf_size;
            size_t need = (size_t)width * height * 4;
            if (s_buf_size < need) {
                free(s_buf);
                s_buf = (uint8_t *)malloc(need);
                s_buf_size = s_buf ? need : 0;
            }
            if (s_buf && ps4_gnm_read_display_cpu(ctx, guest_buf_vaddr, (uint32_t)width, (uint32_t)height, pitch_px,
                                                  (uint32_t)attr.tmode, (uint32_t)attr.format, s_buf)) {
                ps4_metal_screen_present_frame(s_buf, (size_t)width * 4, width, height);
            } else {
                ps4_metal_screen_present_frame(ctx->mem_base + guest_buf_vaddr, (size_t)pitch_px * 4, width, height);
            }
        }
    }
    if (!queued) {
        const PendingFlip now = {handle, bufferIndex, flipArg, lock};
        lock_flip_label((void *)&now); // no command processor in between (or it has run it already)
        finish_flip(&now);
        free(pf);
    }
    return 0;
}

int32_t sceVideoOutGetFlipStatus(int32_t handle, OrbisVideoOutFlipStatus *status) {
    if (!status) return -EINVAL;

    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_lock(&vh->mutex);
    *status = vh->flipStatus;
    // Polled every frame: logged on the first call only.
    static int s_logged;
    if (!__atomic_exchange_n(&s_logged, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[videoout] sceVideoOutGetFlipStatus: handle=%d num=%llu currentBuf=%d (first call)\n",
                handle, (unsigned long long)vh->flipStatus.num, vh->flipStatus.currentBuffer);
    pthread_mutex_unlock(&vh->mutex);

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

// Shims for guest execution
void shim_sceVideoOutOpen(GuestContext *ctx) {
    int32_t userId = (int32_t)ctx->rdi;
    int32_t busType = (int32_t)ctx->rsi;
    int32_t index = (int32_t)ctx->rdx;
    uint64_t paramGuest = ctx->rcx;
    const void *param = paramGuest ? (const void *)(ctx->mem_base + paramGuest) : NULL;

    int32_t h = sceVideoOutOpen(userId, busType, index, param);
    ctx->rax = (uint64_t)(int64_t)h;
    SHIM_RETURN();
}

void shim_sceVideoOutClose(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    ctx->rax = (uint64_t)(int64_t)sceVideoOutClose(handle);
    SHIM_RETURN();
}

void shim_sceVideoOutSetBufferAttribute(GuestContext *ctx) {
    uint64_t attrGuest = ctx->rdi;
    uint32_t pixelFormat = (uint32_t)ctx->rsi;
    uint32_t tilingMode = (uint32_t)ctx->rdx;
    uint32_t aspectRatio = (uint32_t)ctx->rcx;
    uint32_t width = (uint32_t)ctx->r8;
    uint32_t height = (uint32_t)ctx->r9;
    // 7th argument passed on stack in System V AMD64 ABI: [rsp + 8]
    uint64_t rsp = ctx->rsp;
    uint32_t pitch = (uint32_t)*(uint64_t *)(ctx->mem_base + rsp + 8);

    OrbisVideoOutBufferAttribute *attr = attrGuest ? (OrbisVideoOutBufferAttribute *)(ctx->mem_base + attrGuest) : NULL;
    sceVideoOutSetBufferAttribute(attr, pixelFormat, tilingMode, aspectRatio, width, height, pitch);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceVideoOutRegisterBuffers(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    int32_t startIndex = (int32_t)ctx->rsi;
    uint64_t bufferArrayGuest = ctx->rdx;
    int32_t bufferCount = (int32_t)ctx->rcx;
    uint64_t attrGuest = ctx->r8;

    void * const *bufferArray = bufferArrayGuest ? (void * const *)(ctx->mem_base + bufferArrayGuest) : NULL;
    const OrbisVideoOutBufferAttribute *attr = attrGuest ? (const OrbisVideoOutBufferAttribute *)(ctx->mem_base + attrGuest) : NULL;

    int32_t rc = sceVideoOutRegisterBuffers(handle, startIndex, bufferArray, bufferCount, attr);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutSetFlipRate(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    int32_t fliprate = (int32_t)ctx->rsi;
    ctx->rax = (uint64_t)(int64_t)sceVideoOutSetFlipRate(handle, fliprate);
    SHIM_RETURN();
}

void shim_sceVideoOutAddFlipEvent(GuestContext *ctx) {
    OrbisKernelEqueue eq = (OrbisKernelEqueue)ctx->rdi;
    int32_t handle = (int32_t)ctx->rsi;
    // udata is returned to the guest verbatim, so keep the guest value.
    void *flipArg = (void *)(uintptr_t)ctx->rdx;

    ctx->rax = (uint64_t)(int64_t)sceVideoOutAddFlipEvent(eq, handle, flipArg);
    fprintf(stderr, "[videoout] AddFlipEvent(eq=%lld, handle=%d, udata=%p) -> %d\n", (long long)(intptr_t)eq, handle, flipArg, (int)ctx->rax);
    SHIM_RETURN();
}

void shim_sceVideoOutSubmitFlip(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    int32_t bufferIndex = (int32_t)ctx->rsi;
    uint32_t flipMode = (uint32_t)ctx->rdx;
    int64_t flipArg = (int64_t)ctx->rcx;

    int32_t rc = sceVideoOutSubmitFlip(ctx, handle, bufferIndex, flipMode, flipArg);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetFlipStatus(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint64_t statusGuest = ctx->rsi;
    OrbisVideoOutFlipStatus *status = statusGuest ? (OrbisVideoOutFlipStatus *)(ctx->mem_base + statusGuest) : NULL;

    ctx->rax = (uint64_t)(int64_t)sceVideoOutGetFlipStatus(handle, status);
    SHIM_RETURN();
}

int32_t sceVideoOutGetResolutionStatus(int32_t handle, OrbisVideoOutResolutionStatus *status) {
    (void)handle;
    if (!status) {
        return -EINVAL;
    }
    memset(status, 0, sizeof(*status));
    status->width = 1920;
    status->height = 1080;
    status->paneWidth = 1920;
    status->paneHeight = 1080;
    status->refreshRate = 60;
    status->screenSize = 55.0f;
    return 0;
}

int32_t sceVideoOutIsFlipPending(int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return 0;
    }
    pthread_mutex_lock(&vh->mutex);
    int32_t pending = vh->flipStatus.numFlipPending;
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    return pending;
}

int32_t sceVideoOutUnregisterBuffers(int32_t handle, int32_t setIndex) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_lock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    if (setIndex < 0 || setIndex >= PS4_VIDEO_OUT_MAX_BUFFER_SETS || vh->sets[setIndex].count == 0) {
        pthread_mutex_unlock(&vh->mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    for (int i = 0; i < MAX_FRAME_BUFFERS; i++)
        if (vh->bufferSet[i] == setIndex) {
            vh->bufferSet[i] = -1;
            vh->buffers[i] = 0;
        }
    vh->sets[setIndex].count = 0;
    pthread_mutex_unlock(&vh->mutex);
    fprintf(stderr, "[videoout] UnregisterBuffers(handle=%d, set=%d)\n", handle, setIndex);
    return 0;
}

void shim_sceVideoOutGetResolutionStatus(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint64_t statusGuest = ctx->rsi;
    OrbisVideoOutResolutionStatus *status = statusGuest ? (OrbisVideoOutResolutionStatus *)(ctx->mem_base + statusGuest) : NULL;

    ctx->rax = (uint64_t)(int64_t)sceVideoOutGetResolutionStatus(handle, status);
    SHIM_RETURN();
}

// int sceVideoOutGetBufferLabelAddress(int handle, uintptr_t *label_addr)
void shim_sceVideoOutGetBufferLabelAddress(GuestContext *ctx) {
    uint64_t addr = 0;
    const int32_t rc = sceVideoOutGetBufferLabelAddress(ctx, (int32_t)ctx->rdi, ctx->rsi ? &addr : NULL);
    if (rc >= 0) *(uint64_t *)(ctx->mem_base + ctx->rsi) = addr;
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutIsFlipPending(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    ctx->rax = (uint64_t)(int64_t)sceVideoOutIsFlipPending(handle);
    SHIM_RETURN();
}

void shim_sceVideoOutUnregisterBuffers(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    int32_t setIndex = (int32_t)ctx->rsi;
    ctx->rax = (uint64_t)(int64_t)sceVideoOutUnregisterBuffers(handle, setIndex);
    SHIM_RETURN();
}

// shadPS4 removes the event (handle, VideoOut), which is not the one it added; this removes the
// Flip event.
int32_t sceVideoOutDeleteFlipEvent(OrbisKernelEqueue eq, int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    if (!ps4_equeue_exists(eq)) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    ps4_equeue_remove_event(eq, VIDEO_OUT_EVENT_FLIP, ORBIS_KERNEL_EVFILT_VIDEO_OUT);

    pthread_mutex_lock(&vh->mutex);
    for (int i = 0; i < vh->flipQueueCount; i++) {
        if (vh->flipQueues[i] == eq) {
            for (int j = i; j < vh->flipQueueCount - 1; j++) {
                vh->flipQueues[j] = vh->flipQueues[j + 1];
            }
            vh->flipQueueCount--;
            break;
        }
    }
    pthread_mutex_unlock(&vh->mutex);

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutGetEventData(const OrbisKernelEvent *ev, int64_t *data) {
    if (!ev || !data) {
        return -EINVAL;
    }
    if (ev->filter != ORBIS_KERNEL_EVFILT_VIDEO_OUT) {
        return -EINVAL;
    }

    int64_t event_data = ev->data >> 16;
    if (ev->ident != 0x6 || ev->data >= 0) {
        *data = event_data;
    } else {
        *data = event_data | (int64_t)0xffff000000000000ULL;
    }
    return 0;
}

int32_t sceVideoOutConfigureOutputMode_(int32_t handle, uint32_t reserved, const void *mode, const void *options, uint32_t size_mode, uint32_t size_options) {
    (void)options;
    (void)size_mode;
    (void)size_options;
    (void)mode;

    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    if (reserved != 0) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

void sceVideoOutConfigureOptionsInitialize_(void *options, uint32_t size) {
    if (options && size >= sizeof(uint32_t)) {
        memset(options, 0, size);
        *(uint32_t *)options = size;
    }
}

void sceVideoOutModeSetAny_(void *mode, uint32_t size) {
    if (mode && size >= sizeof(uint32_t)) {
        memset(mode, 0xff, size);
        *(uint32_t *)mode = size;
    }
}

int32_t sceVideoOutAddVblankEvent(OrbisKernelEqueue eq, int32_t handle, void *udata) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    if (ps4_equeue_add_event(eq, VIDEO_OUT_EVENT_VBLANK, ORBIS_KERNEL_EVFILT_VIDEO_OUT, ORBIS_KERNEL_EV_ADD, 0, 0,
                             (uint64_t)(uintptr_t)udata) != 0) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    pthread_mutex_lock(&vh->mutex);
    for (int i = 0; i < vh->vblankQueueCount; i++) {
        if (vh->vblankQueues[i] == eq) {
            pthread_mutex_unlock(&vh->mutex);
            pthread_mutex_unlock(&g_video_table_mutex);
            return 0;
        }
    }
    if (vh->vblankQueueCount < MAX_EQUEUES_PER_PORT) {
        vh->vblankQueues[vh->vblankQueueCount] = eq;
        vh->vblankQueueCount++;
    }
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutDeleteVblankEvent(OrbisKernelEqueue eq, int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    if (!ps4_equeue_exists(eq)) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    ps4_equeue_remove_event(eq, VIDEO_OUT_EVENT_VBLANK, ORBIS_KERNEL_EVFILT_VIDEO_OUT);

    pthread_mutex_lock(&vh->mutex);
    for (int i = 0; i < vh->vblankQueueCount; i++) {
        if (vh->vblankQueues[i] == eq) {
            for (int j = i; j < vh->vblankQueueCount - 1; j++) {
                vh->vblankQueues[j] = vh->vblankQueues[j + 1];
            }
            vh->vblankQueueCount--;
            break;
        }
    }
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutWaitVblank(int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_lock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);

    uint64_t cur_count = vh->vblankStatus.count;
    while (vh->in_use && vh->vblankStatus.count == cur_count) {
        pthread_cond_wait(&vh->vblankCond, &vh->mutex);
    }
    pthread_mutex_unlock(&vh->mutex);
    return 0;
}

int32_t sceVideoOutGetVblankStatus(int32_t handle, SceVideoOutVblankStatus *status) {
    if (!status) return -EINVAL;

    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return -EINVAL;
    }

    pthread_mutex_lock(&vh->mutex);
    *status = vh->vblankStatus;
    pthread_mutex_unlock(&vh->mutex);
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutGetDeviceCapabilityInfo(int32_t handle, SceVideoOutDeviceCapabilityInfo *info) {
    (void)handle;
    if (!info) return -EINVAL;
    info->capability = 0;
    return 0;
}

int32_t sceVideoOutGetEventCount(const OrbisKernelEvent *ev) {
    if (!ev || ev->filter != ORBIS_KERNEL_EVFILT_VIDEO_OUT) return -EINVAL;
    return (int32_t)((ev->data >> 12) & 0xf);
}

int32_t sceVideoOutGetEventId(const OrbisKernelEvent *ev) {
    if (!ev || ev->filter != ORBIS_KERNEL_EVFILT_VIDEO_OUT) return -EINVAL;
    switch ((int32_t)ev->ident) {
    case 0x6: // OrbisVideoOutInternalEventId::Flip
        return 0; // SCE_VIDEO_OUT_EVENT_FLIP
    case 0x7: // OrbisVideoOutInternalEventId::Vblank
    case 0x57: // SysVblank
        return 1; // SCE_VIDEO_OUT_EVENT_VBLANK
    case 0x53: // PreVblankStart
        return 2;
    case 0x51: // SetMode
        return 8;
    case 0x54: // Position
        return 12;
    default:
        return -EINVAL;
    }
}

void shim_sceVideoOutAddVblankEvent(GuestContext *ctx) {
    OrbisKernelEqueue eq = (OrbisKernelEqueue)ctx->rdi;
    int32_t handle = (int32_t)ctx->rsi;
    // udata is returned to the guest verbatim, so keep the guest value.
    void *udata = (void *)(uintptr_t)ctx->rdx;
    int32_t rc = sceVideoOutAddVblankEvent(eq, handle, udata);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutDeleteVblankEvent(GuestContext *ctx) {
    OrbisKernelEqueue eq = (OrbisKernelEqueue)ctx->rdi;
    int32_t handle = (int32_t)ctx->rsi;
    int32_t rc = sceVideoOutDeleteVblankEvent(eq, handle);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutWaitVblank(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    int32_t rc = sceVideoOutWaitVblank(handle);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetVblankStatus(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint64_t statusGuest = ctx->rsi;
    SceVideoOutVblankStatus *status = statusGuest ? (SceVideoOutVblankStatus *)(ctx->mem_base + statusGuest) : NULL;
    int32_t rc = sceVideoOutGetVblankStatus(handle, status);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetDeviceCapabilityInfo(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint64_t infoGuest = ctx->rsi;
    SceVideoOutDeviceCapabilityInfo *info = infoGuest ? (SceVideoOutDeviceCapabilityInfo *)(ctx->mem_base + infoGuest) : NULL;
    int32_t rc = sceVideoOutGetDeviceCapabilityInfo(handle, info);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetDeviceCapabilityInfo_(GuestContext *ctx) {
    shim_sceVideoOutGetDeviceCapabilityInfo(ctx);
}

void shim_sceVideoOutGetEventCount(GuestContext *ctx) {
    uint64_t evGuest = ctx->rdi;
    const OrbisKernelEvent *ev = evGuest ? (const OrbisKernelEvent *)(ctx->mem_base + evGuest) : NULL;
    int32_t rc = sceVideoOutGetEventCount(ev);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetEventId(GuestContext *ctx) {
    uint64_t evGuest = ctx->rdi;
    const OrbisKernelEvent *ev = evGuest ? (const OrbisKernelEvent *)(ctx->mem_base + evGuest) : NULL;
    int32_t rc = sceVideoOutGetEventId(ev);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutModeSetAny_(GuestContext *ctx) {
    uint64_t modeGuest = ctx->rdi;
    uint32_t size = (uint32_t)ctx->rsi;
    void *mode = modeGuest ? (void *)(ctx->mem_base + modeGuest) : NULL;
    sceVideoOutModeSetAny_(mode, size);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceVideoOutConfigureOutputMode_(GuestContext *ctx) {
    int32_t handle = (int32_t)ctx->rdi;
    uint32_t reserved = (uint32_t)ctx->rsi;
    uint64_t modeGuest = ctx->rdx;
    uint64_t optionsGuest = ctx->rcx;
    uint32_t size_mode = (uint32_t)ctx->r8;
    uint32_t size_options = (uint32_t)ctx->r9;

    const void *mode = modeGuest ? (const void *)(ctx->mem_base + modeGuest) : NULL;
    const void *options = optionsGuest ? (const void *)(ctx->mem_base + optionsGuest) : NULL;

    int32_t rc = sceVideoOutConfigureOutputMode_(handle, reserved, mode, options, size_mode, size_options);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutConfigureOptionsInitialize_(GuestContext *ctx) {
    uint64_t optionsGuest = ctx->rdi;
    uint32_t size = (uint32_t)ctx->rsi;
    void *options = optionsGuest ? (void *)(ctx->mem_base + optionsGuest) : NULL;
    sceVideoOutConfigureOptionsInitialize_(options, size);
    ctx->rax = 0;
    SHIM_RETURN();
}

void shim_sceVideoOutDeleteFlipEvent(GuestContext *ctx) {
    OrbisKernelEqueue eq = (OrbisKernelEqueue)ctx->rdi;
    int32_t handle = (int32_t)ctx->rsi;
    int32_t rc = sceVideoOutDeleteFlipEvent(eq, handle);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

void shim_sceVideoOutGetEventData(GuestContext *ctx) {
    uint64_t evGuest = ctx->rdi;
    uint64_t dataGuest = ctx->rsi;
    const OrbisKernelEvent *ev = evGuest ? (const OrbisKernelEvent *)(ctx->mem_base + evGuest) : NULL;
    int64_t *data = dataGuest ? (int64_t *)(ctx->mem_base + dataGuest) : NULL;
    int32_t rc = sceVideoOutGetEventData(ev, data);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}

// Output color settings. The game's brightness option ends up here: it fills the settings
// with sceVideoOutColorSettingsSetGamma and applies them with sceVideoOutAdjustColor. The
// presenter applies the gamma when it copies the frame to the window.
typedef struct {
    float gamma[3];
    uint32_t reserved[3];
} OrbisVideoOutColorSettings;

void shim_sceVideoOutColorSettingsSetGamma_(GuestContext *ctx) {
    const uint64_t guest = ctx->rdi;
    const float gamma = ctx->xmm[0].f32[0];
    if (!guest) {
        ctx->rax = ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    } else if (!(gamma >= 0.1f && gamma <= 2.0f)) {
        ctx->rax = ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    } else {
        OrbisVideoOutColorSettings *s = (OrbisVideoOutColorSettings *)(ctx->mem_base + guest);
        s->gamma[0] = s->gamma[1] = s->gamma[2] = gamma;
        ctx->rax = 0;
    }
    SHIM_RETURN();
}

void shim_sceVideoOutAdjustColor_(GuestContext *ctx) {
    const int32_t handle = (int32_t)ctx->rdi;
    const uint64_t guest = ctx->rsi;
    if (!guest) {
        ctx->rax = ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
        SHIM_RETURN();
        return;
    }
    const OrbisVideoOutColorSettings *s = (const OrbisVideoOutColorSettings *)(ctx->mem_base + guest);
    fprintf(stderr, "[videoout] AdjustColor(handle=%d, gamma=%.3f %.3f %.3f)\n", handle, s->gamma[0], s->gamma[1],
            s->gamma[2]);
    ps4_metal_screen_set_gamma(s->gamma[0]);
    ctx->rax = 0;
    SHIM_RETURN();
}

int32_t sceVideoOutSetWindowModeMargins(int32_t handle, int32_t top, int32_t bottom) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    (void)top;
    (void)bottom;
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutCursorDisable(int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutCursorEnable(int32_t handle) {
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutCursorSetPosition(int32_t handle, int32_t x, int32_t y) {
    (void)x; (void)y;
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutCursorSetHotSpot(int32_t handle, int32_t x, int32_t y) {
    (void)x; (void)y;
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

int32_t sceVideoOutCursorSetImageAddress(int32_t handle, uint64_t addr) {
    (void)addr;
    pthread_mutex_lock(&g_video_table_mutex);
    VideoOutHandle *vh = find_video_handle_locked(handle);
    if (!vh) {
        pthread_mutex_unlock(&g_video_table_mutex);
        return (int32_t)ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    pthread_mutex_unlock(&g_video_table_mutex);
    return 0;
}

void shim_sceVideoOutSetWindowModeMargins(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutSetWindowModeMargins((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_sceVideoOutCursorDisable(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutCursorDisable((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_sceVideoOutCursorEnable(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutCursorEnable((int32_t)ctx->rdi);
    SHIM_RETURN();
}

void shim_sceVideoOutCursorSetPosition(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutCursorSetPosition((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_sceVideoOutCursorSetHotSpot(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutCursorSetHotSpot((int32_t)ctx->rdi, (int32_t)ctx->rsi, (int32_t)ctx->rdx);
    SHIM_RETURN();
}

void shim_sceVideoOutCursorSetImageAddress(GuestContext *ctx) {
    ctx->rax = (uint64_t)sceVideoOutCursorSetImageAddress((int32_t)ctx->rdi, ctx->rsi);
    SHIM_RETURN();
}

void shim_sceVideoOutSubmitChangeBufferAttribute(GuestContext *ctx) {
    uint64_t attrGuest = ctx->rdx;
    const OrbisVideoOutBufferAttribute *attr =
        attrGuest ? (const OrbisVideoOutBufferAttribute *)(ctx->mem_base + attrGuest) : NULL;
    int32_t rc = sceVideoOutSubmitChangeBufferAttribute((int32_t)ctx->rdi, (int32_t)ctx->rsi, attr);
    ctx->rax = (uint64_t)(int64_t)rc;
    SHIM_RETURN();
}
