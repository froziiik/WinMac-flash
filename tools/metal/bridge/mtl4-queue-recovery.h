// Metal 4 live command queue recovery and per-submission GPU breadcrumb trail.
// Adapted from earlier GPL-3.0-or-later projects (see NOTICE).
//
// Included by tools/metal/bridge/mtl4-cmd-state.h inside `#if WINMAC_HAVE_MTL4`.
// All macOS 26+ APIs are guarded by API_AVAILABLE(macos(26.0)) so macOS 15.0
// dual-arch builds compile cleanly with -Werror=unguarded-availability-new.

enum {
    MTL4_TRAIL_RING = 64,
    MTL4_TRAIL_PIPES = 8,
    MTL4_MAX_QUEUE_REPLACES = 32,
};

enum mtl4_probe_result {
    MTL4_PROBE_RAN = 0,
    MTL4_PROBE_LATE = 1,
    MTL4_PROBE_IGNORED = 2,
};

struct mtl4_trail_entry {
    u64 serial;
    u64 pipes[MTL4_TRAIL_PIPES];
    uint32_t pipe_n;
    uint32_t total_pipes;
    uint32_t draws;
    uint32_t dispatches;
    uint32_t rt_ops;
};

static struct mtl4_trail_entry mtl4_trail[MTL4_TRAIL_RING];
static os_unfair_lock mtl4_trail_lock = OS_UNFAIR_LOCK_INIT;
static u64 mtl4_trail_last_log_ns = 0;

static id<MTLBuffer> mtl4_mark_buf;
static id<MTLBuffer> mtl4_mark_src;
static id<MTLBuffer> mtl4_probe_src;
static __strong id mtl4_probe_alloc;
static __strong id mtl4_probe_cb;
static NSMutableArray *mtl4_retired_queues;

static _Atomic int mtl4_recover_pending = 0;
static _Atomic int mtl4_disp_recover_pending = 0;
static unsigned mtl4_queue_replaces = 0;
static unsigned mtl4_disp_replaces = 0;
static u64 mtl4_mark_expected = 0;
static u64 mtl4_mark_floor = 0;
static u64 mtl4_probe_quiet_until_ns = 0;
static u64 mtl4_probe_seq = 1;
static int mtl4_test_replace_done = 0;

static int mtl4_queue_recovery_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("WINMAC_MTL4_QUEUE_RECOVERY");
        on = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    return on;
}

static int mtl4_gpu_trail_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("WINMAC_MTL4_GPU_TRAIL");
        on = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    return on;
}

static int mtl4_test_queue_replace_at(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("WINMAC_MTL4_TEST_QUEUE_REPLACE");
        int v = (e && e[0]) ? atoi(e) : 0;
        n = v > 0 ? v : 0;
    }
    return n;
}

static void mtl4_recovery_init(void) API_AVAILABLE(macos(26.0))
{
    mtl4_retired_queues = [NSMutableArray new];
    mtl4_mark_buf = [device newBufferWithLength:256
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    mtl4_mark_src = [device newBufferWithLength:(NSUInteger)(MTL4_CMD_RING * sizeof(u64))
                                        options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    mtl4_probe_src = [device newBufferWithLength:32
                                         options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
    if (mtl4_mark_buf) {
        memset(mtl4_mark_buf.contents, 0, 256);
        make_resident(mtl4_mark_buf);
    }
    if (mtl4_mark_src) {
        memset(mtl4_mark_src.contents, 0, (size_t)(MTL4_CMD_RING * sizeof(u64)));
        make_resident(mtl4_mark_src);
    }
    if (mtl4_probe_src) {
        memset(mtl4_probe_src.contents, 0, 32);
        make_resident(mtl4_probe_src);
    }
    mtl4_probe_alloc = [device newCommandAllocator];
    mtl4_probe_cb = [device newCommandBuffer];
}

static struct mtl4_trail_entry *mtl4_trail_begin(u64 serial)
{
    struct mtl4_trail_entry *e = &mtl4_trail[serial & (MTL4_TRAIL_RING - 1)];
    memset(e, 0, sizeof(*e));
    e->serial = serial;
    return e;
}

static inline void mtl4_trail_add_pipe(struct mtl4_trail_entry *e, u64 pipe)
{
    if (!e || !pipe) return;
    for (uint32_t i = 0; i < e->pipe_n; i++) {
        if (e->pipes[i] == pipe) return;
    }
    e->total_pipes++;
    if (e->pipe_n < MTL4_TRAIL_PIPES) {
        e->pipes[e->pipe_n++] = pipe;
    }
}

static void mtl4_trail_print_entry(const char *tag, const struct mtl4_trail_entry *e, u64 gpu_mark, u64 ev_val)
{
    char pbuf[256];
    size_t pos = 0;
    pbuf[0] = '\0';
    for (uint32_t i = 0; i < e->pipe_n && pos + 20 < sizeof(pbuf); i++) {
        int n = snprintf(pbuf + pos, sizeof(pbuf) - pos, "%s0x%llx", i ? "," : "", e->pipes[i]);
        if (n > 0) pos += (size_t)n;
    }
    if (e->total_pipes > e->pipe_n && pos + 16 < sizeof(pbuf)) {
        snprintf(pbuf + pos, sizeof(pbuf) - pos, ",+%u", e->total_pipes - e->pipe_n);
    }
    fprintf(stderr,
            "winmac_metal: mtl4 trail (%s): serial=%llu gpu_mark=%llu ev=%llu draws=%u dispatches=%u rt=%u pipes=[%s]\n",
            tag ?: "?", e->serial, gpu_mark, ev_val, e->draws, e->dispatches, e->rt_ops, pbuf);
}

static void mtl4_log_trail(const char *reason, u64 fault_serial)
{
    if (!mtl4_gpu_trail_on()) return;
    u64 now = now_ns();
    os_unfair_lock_lock(&mtl4_trail_lock);
    if (mtl4_trail_last_log_ns && now - mtl4_trail_last_log_ns < 500000000ull) {
        os_unfair_lock_unlock(&mtl4_trail_lock);
        return;
    }
    mtl4_trail_last_log_ns = now;
    u64 gpu_mark = mtl4_mark_buf ? ((const volatile u64 *)mtl4_mark_buf.contents)[0] : 0ull;
    u64 ev_val = event ? event.signaledValue : 0ull;
    struct mtl4_trail_entry first_unrun = {0};
    struct mtl4_trail_entry fault_entry = {0};
    int have_unrun = 0, have_fault = 0;
    for (int i = 0; i < MTL4_TRAIL_RING; i++) {
        const struct mtl4_trail_entry *e = &mtl4_trail[i];
        if (!e->serial) continue;
        if (e->serial > gpu_mark && (!have_unrun || e->serial < first_unrun.serial)) {
            first_unrun = *e;
            have_unrun = 1;
        }
        if (fault_serial && e->serial == fault_serial) {
            fault_entry = *e;
            have_fault = 1;
        }
    }
    os_unfair_lock_unlock(&mtl4_trail_lock);

    if (have_unrun) {
        mtl4_trail_print_entry(reason, &first_unrun, gpu_mark, ev_val);
    }
    if (have_fault && (!have_unrun || fault_entry.serial != first_unrun.serial)) {
        mtl4_trail_print_entry("fault-serial", &fault_entry, gpu_mark, ev_val);
    }
}

static const char *mtl4_probe_name(enum mtl4_probe_result r)
{
    switch (r) {
    case MTL4_PROBE_RAN: return "ran";
    case MTL4_PROBE_LATE: return "late";
    default: return "ignored";
    }
}

static enum mtl4_probe_result mtl4_probe_queue_locked(id<MTL4CommandQueue> q, NSUInteger dst_off) API_AVAILABLE(macos(26.0))
{
    if (!q || !mtl4_xev || !mtl4_mark_buf || !mtl4_probe_src || !mtl4_probe_alloc || !mtl4_probe_cb) {
        return MTL4_PROBE_LATE;
    }
    u64 tok = ++mtl4_probe_seq;
    volatile u64 *dst = (volatile u64 *)mtl4_mark_buf.contents;
    ((u64 *)mtl4_probe_src.contents)[0] = tok;
    dst[dst_off / sizeof(u64)] = 0;

    id<MTL4CommandAllocator> pa = (id<MTL4CommandAllocator>)mtl4_probe_alloc;
    id<MTL4CommandBuffer> pcb = (id<MTL4CommandBuffer>)mtl4_probe_cb;
    [pa reset];
    [pcb beginCommandBufferWithAllocator:pa];
    if (residency && detach_on()) [pcb useResidencySet:residency];
    id<MTL4ComputeCommandEncoder> pce = [pcb computeCommandEncoder];
    if (!pce) {
        [pcb endCommandBuffer];
        return MTL4_PROBE_LATE;
    }
    [pce copyFromBuffer:mtl4_probe_src sourceOffset:0 toBuffer:mtl4_mark_buf destinationOffset:dst_off size:sizeof(u64)];
    [pce endEncoding];
    [pcb endCommandBuffer];

    u64 v = ++mtl4_xval;
    [q commit:&pcb count:1];
    [q signalEvent:mtl4_xev value:v];
    [mtl4_xev waitUntilSignaledValue:v timeoutMS:2000];
    if (mtl4_xev.signaledValue < v) {
        return MTL4_PROBE_LATE;
    }
    if (dst[dst_off / sizeof(u64)] == tok) {
        return MTL4_PROBE_RAN;
    }
    return MTL4_PROBE_IGNORED;
}

static int mtl4_replace_queue_locked(const char *reason, u64 at_serial, int fatal, int forced) API_AVAILABLE(macos(26.0))
{
    if (!forced && mtl4_queue_replaces >= MTL4_MAX_QUEUE_REPLACES) {
        if (!atomic_exchange(&mtl4_gpu_halted, 1)) {
            fprintf(stderr,
                    "winmac_metal: mtl4 queue recovery limit (%u) reached (%s); halting submissions\n",
                    (unsigned)MTL4_MAX_QUEUE_REPLACES, reason ?: "?");
        }
        mtl4_wake_all_waiters();
        return 0;
    }
    id<MTL4CommandQueue> new_q = [device newMTL4CommandQueue];
    id<MTLFence> nf = [device newFence];
    id<MTLFence> nrf = [device newFence];
    if (!new_q || !nf || !nrf) {
        mtl4_probe_quiet_until_ns = now_ns() + 10000000000ull;
        fprintf(stderr, "winmac_metal: mtl4 failed to create replacement command queue (%s)\n", reason ?: "?");
        return 0;
    }
    if (residency && !detach_on()) [new_q addResidencySet:residency];

    if (fatal) {
        if (event && last_serial > event.signaledValue) event.signaledValue = last_serial;
        if (mtl4_xev && mtl4_xval > mtl4_xev.signaledValue) mtl4_xev.signaledValue = mtl4_xval;
    } else {
        if (event && last_serial > 0) [new_q waitForEvent:event value:last_serial];
        if (mtl4_xev && mtl4_xval > 0) [new_q waitForEvent:mtl4_xev value:mtl4_xval];
    }

    if (mtl4_queue && mtl4_retired_queues) {
        [mtl4_retired_queues addObject:mtl4_queue];
    }
    mtl4_queue = new_q;
    mtl4_fence = nf;
    mtl4_rfence = nrf;
    mtl4_rfence_armed = 0;
    mtl4_last_was_render = 0;
    mtl4_need_queue_bar = 1;
    mtl4_last_on_m3 = 0;
    mtl4_mark_floor = last_serial;
    mtl4_mark_expected = 0;
    os_unfair_lock_lock(&mtl4_fault_lock);
    mtl4_fault_count = 0;
    os_unfair_lock_unlock(&mtl4_fault_lock);
    atomic_store(&mtl4_recover_pending, 0);
    atomic_store(&mtl4_gpu_halted, 0);

    unsigned rep_num = forced ? (mtl4_queue_replaces + 1) : ++mtl4_queue_replaces;
    enum mtl4_probe_result pr = mtl4_probe_queue_locked(new_q, 8);
    fprintf(stderr,
            "winmac_metal: mtl4 replaced command queue #%u (reason=%s, at_serial=%llu, probe=%s)\n",
            rep_num, reason ?: "?", at_serial, mtl4_probe_name(pr));
    return 1;
}

static void mtl4_check_queue_health_locked(void) API_AVAILABLE(macos(26.0))
{
    int test_at = mtl4_test_queue_replace_at();
    if (test_at > 0 && !mtl4_test_replace_done && last_serial >= (u64)test_at) {
        mtl4_test_replace_done = 1;
        mtl4_replace_queue_locked("test-replace", last_serial, 0, 1);
        return;
    }
    if (!mtl4_queue_recovery_on()) return;

    int pend = atomic_exchange(&mtl4_recover_pending, 0);
    if (pend > 0) {
        if (pend >= 2) {
            mtl4_replace_queue_locked("access-revoked", last_serial, 1, 0);
        } else {
            enum mtl4_probe_result pr = mtl4_probe_queue_locked((id<MTL4CommandQueue>)mtl4_queue, 8);
            if (pr == MTL4_PROBE_IGNORED) {
                mtl4_replace_queue_locked("timeout-ignored", last_serial, 0, 0);
            } else {
                mtl4_replace_queue_locked("timeout-recovery", last_serial, 0, 0);
            }
        }
        return;
    }

    if (!mtl4_gpu_trail_on() || !mtl4_mark_buf) return;
    u64 now = now_ns();
    if (now < mtl4_probe_quiet_until_ns) return;

    u64 done = mtl4_safe_done_serial();
    u64 gpu_mark = ((const volatile u64 *)mtl4_mark_buf.contents)[0];
    if (mtl4_mark_expected > mtl4_mark_floor && done >= mtl4_mark_expected && gpu_mark < mtl4_mark_expected) {
        mtl4_log_trail("missed-mark", mtl4_mark_expected);
        enum mtl4_probe_result pr = mtl4_probe_queue_locked((id<MTL4CommandQueue>)mtl4_queue, 8);
        if (pr == MTL4_PROBE_RAN) {
            fprintf(stderr,
                    "winmac_metal: mtl4 transient skipped submission detected (expected=%llu gpu_mark=%llu done=%llu); queue still alive\n",
                    mtl4_mark_expected, gpu_mark, done);
            mtl4_mark_floor = last_serial;
        } else if (pr == MTL4_PROBE_LATE) {
            fprintf(stderr,
                    "winmac_metal: mtl4 queue probe timed out (expected=%llu gpu_mark=%llu done=%llu); backing off 10s\n",
                    mtl4_mark_expected, gpu_mark, done);
            mtl4_probe_quiet_until_ns = now + 10000000000ull;
        } else {
            mtl4_replace_queue_locked("silent-ignore", done, 0, 0);
        }
    }
}

static void mtl4_check_disp_queue_health_locked(
    __strong id *disp_q_slot, id<MTLFence> __strong *disp_fence_slot,
    int *disp_fence_armed_ptr, u64 *disp_done_val_ptr) API_AVAILABLE(macos(26.0))
{
    int dp = atomic_exchange(&mtl4_disp_recover_pending, 0);
    if (dp <= 0 || !mtl4_queue_recovery_on()) return;
    if (mtl4_disp_replaces >= MTL4_MAX_QUEUE_REPLACES) {
        if (!atomic_exchange(&mtl4_gpu_halted, 1)) {
            fprintf(stderr,
                    "winmac_metal: mtl4 display queue recovery limit (%u) reached; halting submissions\n",
                    (unsigned)MTL4_MAX_QUEUE_REPLACES);
        }
        mtl4_wake_all_waiters();
        return;
    }
    id<MTL4CommandQueue> new_dq = [device newMTL4CommandQueue];
    id<MTLFence> new_df = [device newFence];
    if (!new_dq || !new_df) {
        fprintf(stderr, "winmac_metal: mtl4 failed to create replacement display queue\n");
        return;
    }
    if (residency && !detach_on()) [new_dq addResidencySet:residency];
    if (dp >= 2 && mtl4_xev && mtl4_xval > mtl4_xev.signaledValue) {
        mtl4_xev.signaledValue = mtl4_xval;
    }
    if (*disp_q_slot && mtl4_retired_queues) {
        [mtl4_retired_queues addObject:*disp_q_slot];
    }
    *disp_q_slot = new_dq;
    *disp_fence_slot = new_df;
    *disp_fence_armed_ptr = 0;
    *disp_done_val_ptr = 0;
    unsigned rep_num = ++mtl4_disp_replaces;
    enum mtl4_probe_result pr = mtl4_probe_queue_locked(new_dq, 16);
    fprintf(stderr,
            "winmac_metal: mtl4 replaced display queue #%u (reason=%s, probe=%s)\n",
            rep_num, dp >= 2 ? "access-revoked" : "timeout-recovery", mtl4_probe_name(pr));
}
