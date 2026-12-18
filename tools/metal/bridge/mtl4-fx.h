// Inline Metal 4 FX (`MTL4FXTemporalScaler`, `MTL4FXSpatialScaler`,
// `MTL4FXFrameInterpolator`) and native Metal 4 presentation (`present_mtl4_body`).
//
// Included by tools/macos/metal-bridge.sh between mtl4-cmd-state.h and
// mtl4-cmd-submit.h. All macOS 26+ APIs are guarded by WINMAC_HAVE_MTL4FX and
// @available(macOS 26.0, *) so both x86_64 and arm64 compile cleanly at 15.0.

#if WINMAC_HAVE_MTL4 && __has_include(<MetalFX/MTL4FXTemporalScaler.h>) && __has_include(<MetalFX/MTL4FXFrameInterpolator.h>)
#define WINMAC_HAVE_MTL4FX 1
#else
#define WINMAC_HAVE_MTL4FX 0
#endif

#if WINMAC_HAVE_MTL4FX

#ifndef GT_MFX_TEMPORAL
#define GT_MFX_TEMPORAL 0x4F7000ull
#define GT_MFX_SPATIAL  0x4F7100ull
#define GT_MFX_FG       0x4F7200ull
#define GT_PRESENT      0x4F7300ull
#endif

enum {
    MTL4_PRES_RING = 32,
    MTL4_PRES_UBUF_BYTES = 65536,
};

static int mtl4_fx_is_ready = 0;
static __strong id mtl4_fx_compiler;
static __strong id mtl4_disp_queue;
static id<MTLFence> mtl4_disp_fence;
static int mtl4_disp_fence_armed = 0;
static u64 mtl4_disp_done_val = 0;

static __strong id mtl4_pres_alloc[MTL4_PRES_RING];
static __strong id mtl4_pres_cb[MTL4_PRES_RING];
static dispatch_semaphore_t mtl4_pres_sem[MTL4_PRES_RING];
static id<MTLBuffer> mtl4_pres_ubuf[MTL4_PRES_RING];
static u64 mtl4_pres_idx = 0;

static __strong id mtl4_at_pres_v;
static __strong id mtl4_at_pres_f;

static __strong id mfx4_temporal;
static struct mfx_temporal_key mfx4_temporal_k;

static __strong id mfx4_spatial;
static struct mfx_spatial_key mfx4_spatial_k;

static __strong id fx4_scaler;
static id<MTLTexture> fx4_in, fx4_out;
static NSUInteger fx4_iw, fx4_ih, fx4_ow, fx4_oh;
static MTLPixelFormat fx4_ifmt, fx4_ofmt;
static int fx4_failed = 0;

static struct mfx_fg_entry mfx_fg4_cache[MFX_FG_CACHE_CAP];
static u64 mfx_fg4_use_clock = 0;

static int mtl4_fx_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("WINMAC_MTL4_FX");
        on = (e && !strcmp(e, "0")) ? 0 : 1;
    }
    return on && mtl4_fx_is_ready;
}

static void mtl4_fx_init(void)
{
    if (!device) return;
    const char *e = getenv("WINMAC_MTL4_FX");
    if (e && !strcmp(e, "0")) return;
    if (@available(macOS 26.0, *)) {
        NSError *err = nil;
        MTL4CompilerDescriptor *cd = [MTL4CompilerDescriptor new];
        id<MTL4Compiler> comp = [device newCompilerWithDescriptor:cd error:&err];
        if (!comp) {
            fprintf(stderr, "winmac_metal: mtl4 fx compiler creation failed: %s\n",
                    err.localizedDescription.UTF8String ?: "?");
            return;
        }
        for (int i = 0; i < MTL4_PRES_RING; i++) {
            mtl4_pres_alloc[i] = [device newCommandAllocator];
            mtl4_pres_cb[i] = [device newCommandBuffer];
            mtl4_pres_sem[i] = dispatch_semaphore_create(1);
            mtl4_pres_ubuf[i] = [device newBufferWithLength:MTL4_PRES_UBUF_BYTES
                                                    options:MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked];
            if (!mtl4_pres_alloc[i] || !mtl4_pres_cb[i] || !mtl4_pres_sem[i] || !mtl4_pres_ubuf[i]) {
                fprintf(stderr, "winmac_metal: mtl4 present ring init failed at slot %d\n", i);
                return;
            }
            make_resident(mtl4_pres_ubuf[i]);
        }
        mtl4_at_pres_v = mtl4_make_arg_table(2, 0, 0, NO);
        mtl4_at_pres_f = mtl4_make_arg_table(4, 8, 0, NO);
        if (!mtl4_at_pres_v || !mtl4_at_pres_f) return;

        id<MTL4CommandQueue> dq4 = [device newMTL4CommandQueue];
        id<MTLFence> df4 = [device newFence];
        if (!dq4 || !df4) {
            fprintf(stderr, "winmac_metal: mtl4 display queue creation failed\n");
            return;
        }
        if (residency && !detach_on()) [dq4 addResidencySet:residency];

        mtl4_fx_compiler = comp;
        mtl4_disp_queue = dq4;
        mtl4_disp_fence = df4;
        mtl4_disp_fence_armed = 0;
        mtl4_disp_done_val = 0;
        mtl4_fx_is_ready = 1;
    }
}

static id mtl4_get_temporal_scaler(
    struct mfx_temporal_key want, NSMutableArray **cb_retain, int *just_created) API_AVAILABLE(macos(26.0))
{
    if (!mtl4_fx_is_ready || !mtl4_fx_compiler) return nil;
    if (![MTLFXTemporalScalerDescriptor supportsMetal4FX:device]) return nil;
    if (mfx4_temporal && memcmp(&mfx4_temporal_k, &want, sizeof(want)) == 0) {
        if (just_created) *just_created = 0;
        return mfx4_temporal;
    }
    if (mfx4_temporal) {
        if (!*cb_retain) *cb_retain = [NSMutableArray new];
        [*cb_retain addObject:mfx4_temporal];
        mfx4_temporal = nil;
    }
    MTLFXTemporalScalerDescriptor *md = mfx_descriptor(want);
    id<MTL4FXTemporalScaler> s4 = [md newTemporalScalerWithDevice:device compiler:(id<MTL4Compiler>)mtl4_fx_compiler];
    if (s4) {
        mfx4_temporal = s4;
        mfx4_temporal_k = want;
        if (just_created) *just_created = 1;
        mfx_remember(want);
        fprintf(stderr, "winmac_metal: MetalFX 4 temporal scaler created %lux%lu -> %lux%lu (cfmt=%lu dfmt=%lu mfmt=%lu rfmt=%lu)\n",
                (unsigned long)want.in_w, (unsigned long)want.in_h,
                (unsigned long)want.out_w, (unsigned long)want.out_h,
                (unsigned long)want.color_fmt, (unsigned long)want.depth_fmt,
                (unsigned long)want.motion_fmt, (unsigned long)want.reactive_fmt);
    } else {
        fprintf(stderr, "winmac_metal: MetalFX 4 temporal scaler unsupported for %lux%lu -> %lux%lu; falling back\n",
                (unsigned long)want.in_w, (unsigned long)want.in_h,
                (unsigned long)want.out_w, (unsigned long)want.out_h);
    }
    return s4;
}

static id mtl4_get_spatial_scaler(
    struct mfx_spatial_key want, NSMutableArray **cb_retain) API_AVAILABLE(macos(26.0))
{
    if (!mtl4_fx_is_ready || !mtl4_fx_compiler) return nil;
    if (![MTLFXSpatialScalerDescriptor supportsMetal4FX:device]) return nil;
    if (mfx4_spatial && memcmp(&mfx4_spatial_k, &want, sizeof(want)) == 0) return mfx4_spatial;
    if (mfx4_spatial) {
        if (!*cb_retain) *cb_retain = [NSMutableArray new];
        [*cb_retain addObject:mfx4_spatial];
        mfx4_spatial = nil;
    }
    MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
    sd.colorTextureFormat = want.color_fmt;
    sd.outputTextureFormat = MTLPixelFormatRGBA16Float;
    sd.inputWidth = want.in_w;
    sd.inputHeight = want.in_h;
    sd.outputWidth = want.out_w;
    sd.outputHeight = want.out_h;
    sd.colorProcessingMode = want.mode;
    id<MTL4FXSpatialScaler> s4 = [sd newSpatialScalerWithDevice:device compiler:(id<MTL4Compiler>)mtl4_fx_compiler];
    if (s4) {
        mfx4_spatial = s4;
        mfx4_spatial_k = want;
        fprintf(stderr, "winmac_metal: MetalFX 4 spatial scaler created %lux%lu -> %lux%lu\n",
                (unsigned long)want.in_w, (unsigned long)want.in_h,
                (unsigned long)want.out_w, (unsigned long)want.out_h);
    }
    return s4;
}

static id<MTLTexture> mtl4_fx4_prepare(
    id<MTLTexture> plane, MTLPixelFormat format, NSUInteger width, NSUInteger height,
    NSMutableArray **cb_retain) API_AVAILABLE(macos(26.0))
{
    if (fx4_failed || !mtl4_fx_is_ready || !mtl4_fx_compiler || plane.width > width || plane.height > height) return nil;
    if (fx4_scaler && fx4_iw == plane.width && fx4_ih == plane.height && fx4_ow == width && fx4_oh == height
        && fx4_ifmt == plane.pixelFormat && fx4_ofmt == format)
        return fx4_out;
    if (fx4_scaler || fx4_in || fx4_out) {
        if (!*cb_retain) *cb_retain = [NSMutableArray new];
        if (fx4_scaler) [*cb_retain addObject:fx4_scaler];
        if (fx4_in) { unresident(fx4_in); [*cb_retain addObject:fx4_in]; }
        if (fx4_out) { unresident(fx4_out); [*cb_retain addObject:fx4_out]; }
        fx4_scaler = nil; fx4_in = nil; fx4_out = nil;
    }
    if (![MTLFXSpatialScalerDescriptor supportsMetal4FX:device]) { fx4_failed = 1; return nil; }
    MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
    d.inputWidth = plane.width; d.inputHeight = plane.height;
    d.outputWidth = width; d.outputHeight = height;
    d.colorTextureFormat = plane.pixelFormat; d.outputTextureFormat = format;
    d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
    id<MTL4FXSpatialScaler> s = [d newSpatialScalerWithDevice:device compiler:(id<MTL4Compiler>)mtl4_fx_compiler];
    if (!s) { fx4_failed = 1; return nil; }
    MTLTextureDescriptor *ti = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:plane.pixelFormat
                                                                                  width:plane.width height:plane.height mipmapped:NO];
    ti.storageMode = MTLStorageModePrivate;
    ti.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    ti.usage = s.colorTextureUsage | MTLTextureUsageShaderRead;
    MTLTextureDescriptor *to = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                  width:width height:height mipmapped:NO];
    to.storageMode = MTLStorageModePrivate;
    to.hazardTrackingMode = MTLHazardTrackingModeUntracked;
    to.usage = s.outputTextureUsage | MTLTextureUsageShaderRead;
    fx4_in = [device newTextureWithDescriptor:ti];
    fx4_out = [device newTextureWithDescriptor:to];
    if (!fx4_in || !fx4_out) { fx4_failed = 1; fx4_in = nil; fx4_out = nil; return nil; }
    make_resident(fx4_in);
    make_resident(fx4_out);
    fx4_scaler = s;
    fx4_iw = plane.width; fx4_ih = plane.height;
    fx4_ow = width; fx4_oh = height;
    fx4_ifmt = plane.pixelFormat; fx4_ofmt = format;
    return fx4_out;
}

static id mtl4_get_frame_interpolator(
    MTLPixelFormat color_fmt, MTLPixelFormat depth_fmt, MTLPixelFormat motion_fmt,
    MTLPixelFormat ui_fmt, MTLPixelFormat output_fmt,
    NSUInteger in_w, NSUInteger in_h, NSUInteger out_w, NSUInteger out_h) API_AVAILABLE(macos(26.0))
{
    if (!mtl4_fx_is_ready || !mtl4_fx_compiler || !mfx_fg_mtl4_ok || !in_w || !in_h || !out_w || !out_h) return nil;
    int victim = 0;
    u64 oldest = ~0ull;
    for (int i = 0; i < MFX_FG_CACHE_CAP; i++) {
        struct mfx_fg_entry *e = &mfx_fg4_cache[i];
        if (e->used && e->color_fmt == (u64)color_fmt && e->depth_fmt == (u64)depth_fmt
            && e->motion_fmt == (u64)motion_fmt && e->ui_fmt == (u64)ui_fmt
            && e->output_fmt == (u64)output_fmt
            && e->in_w == (u64)in_w && e->in_h == (u64)in_h
            && e->out_w == (u64)out_w && e->out_h == (u64)out_h) {
            e->last_use = ++mfx_fg4_use_clock;
            return e->failed ? nil : e->interp;
        }
        if (!e->used) { victim = i; oldest = 0; }
        else if (e->last_use < oldest) { oldest = e->last_use; victim = i; }
    }
    MTLFXFrameInterpolatorDescriptor *d = [MTLFXFrameInterpolatorDescriptor new];
    d.colorTextureFormat = color_fmt;
    d.outputTextureFormat = output_fmt;
    d.depthTextureFormat = depth_fmt;
    d.motionTextureFormat = motion_fmt;
    if (ui_fmt != MTLPixelFormatInvalid) d.uiTextureFormat = ui_fmt;
    d.inputWidth = in_w;
    d.inputHeight = in_h;
    d.outputWidth = out_w;
    d.outputHeight = out_h;
    id<MTL4FXFrameInterpolator> fg4 = [d newFrameInterpolatorWithDevice:device compiler:(id<MTL4Compiler>)mtl4_fx_compiler];
    struct mfx_fg_entry *slot = &mfx_fg4_cache[victim];
    slot->used = 1;
    slot->failed = (fg4 == nil) ? 1 : 0;
    slot->color_fmt = (u64)color_fmt;
    slot->depth_fmt = (u64)depth_fmt;
    slot->motion_fmt = (u64)motion_fmt;
    slot->ui_fmt = (u64)ui_fmt;
    slot->output_fmt = (u64)output_fmt;
    slot->in_w = (u64)in_w;
    slot->in_h = (u64)in_h;
    slot->out_w = (u64)out_w;
    slot->out_h = (u64)out_h;
    slot->last_use = ++mfx_fg4_use_clock;
    slot->interp = fg4;
    if (!fg4) {
        fprintf(stderr, "winmac_metal: MTL4FXFrameInterpolator creation failed (%lux%lu c=%lu d=%lu mv=%lu ui=%lu -> %lux%lu o=%lu)\n",
                (unsigned long)in_w, (unsigned long)in_h, (unsigned long)color_fmt,
                (unsigned long)depth_fmt, (unsigned long)motion_fmt, (unsigned long)ui_fmt,
                (unsigned long)out_w, (unsigned long)out_h, (unsigned long)output_fmt);
    }
    return fg4;
}

static inline uint64_t mtl4_pres_push(id<MTLBuffer> ubuf, size_t *used, const void *bytes, size_t len)
{
    size_t aligned = (len + 15u) & ~(size_t)15u;
    if (*used + aligned > ubuf.length) return ubuf.gpuAddress;
    size_t off = *used;
    memcpy((uint8_t *)ubuf.contents + off, bytes, len);
    *used = off + aligned;
    return ubuf.gpuAddress + (uint64_t)off;
}

static void mtl4_draw_panels(
    id<MTL4RenderCommandEncoder> renc, id<MTL4ArgumentTable> at_v, id<MTL4ArgumentTable> at_f,
    id<MTLBuffer> ubuf, size_t *uused, MTLViewport viewport) API_AVAILABLE(macos(26.0))
{
    if ((!panels_shown && !rt_view_tex) || !panel_pipeline) return;
    for (int i = 0; i <= PANELS; i++) {
        id<MTLTexture> t = i < PANELS ? panel_tex[i] : rt_view_tex;
        if (!t) continue;
        float tw = (float)viewport.width, th = (float)viewport.height;
        float w = (float)t.width, h = (float)t.height;
        float inset = i < PANELS ? (float)panel_inset[i] : 16.0f;
        struct fps_hud_uniform u;
        memset(&u, 0, sizeof(u));
        u64 place = i < PANELS ? panel_place[i] : 1;
        u.rect[0] = place == 1 ? inset : floorf((tw - w) * 0.5f);
        u.rect[1] = place == 0 ? floorf((th - h) * 0.5f) : inset;
        u.rect[2] = w;
        u.rect[3] = h;
        u.inv_target[0] = tw > 0.0f ? 1.0f / tw : 0.0f;
        u.inv_target[1] = th > 0.0f ? 1.0f / th : 0.0f;
        [renc setRenderPipelineState:panel_pipeline];
        [at_v setAddress:mtl4_pres_push(ubuf, uused, &u, sizeof(u)) atIndex:0];
        [at_f setTexture:t.gpuResourceID atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
}

static BOOL present_mtl4_body_impl(
    struct present_args *a, id<CAMetalDrawable> drawable, id<CAMetalDrawable> drawable_interp,
    id<MTLTexture> target, BOOL fit, MTLViewport viewport, id<MTLRenderPipelineState> pipeline,
    u64 start, u64 before_fg, u64 before_real, u64 real_ns) API_AVAILABLE(macos(26.0))
{
    if (!mtl4_fx_is_ready || !mtl4_disp_queue) return NO;
    mtl4_check_queue_health_locked();
    mtl4_check_disp_queue_health_locked(&mtl4_disp_queue, &mtl4_disp_fence, &mtl4_disp_fence_armed, &mtl4_disp_done_val);
    if (atomic_load(&mtl4_gpu_halted)) {
        pthread_mutex_unlock(&submit_lock);
        a->width = target.width;
        a->height = target.height;
        a->cpu_ns = now_ns() - start;
        a->ok = 1;
        return YES;
    }

    id<MTL4CommandQueue> q4 = (id<MTL4CommandQueue>)mtl4_queue;
    id<MTL4CommandQueue> dq4 = (id<MTL4CommandQueue>)mtl4_disp_queue;
    id<MTL4ArgumentTable> at_v = (id<MTL4ArgumentTable>)mtl4_at_pres_v;
    id<MTL4ArgumentTable> at_f = (id<MTL4ArgumentTable>)mtl4_at_pres_f;
    u64 frame_id = a->frame;

    id<MTLTexture> src = a->texture ? OBJ(a->texture) : nil;
    int filter = pipeline ? present_filter() : 0;
    id<MTLTexture> present_src = src;
    BOOL split = fg_composite_target && fg_composite_target == src && fg_curr_color;
    fg_composite_target = nil;

    int fg_seeded_this_frame = 0;
    int fg_paced_real = 0;
    double fg_pace_dt = 0.0;
    id<MTLTexture> fg_seed_dst = nil;

    int fg_disp_ready = 0;
    int disp_ip_slot = -1;
    id<MTLTexture> disp_cur_c = nil;
    id<MTLTexture> disp_out_c = nil;
    id<MTLTexture> disp_prev_c = nil;
    BOOL disp_reset_fg = NO;
    double disp_half_dt = 0.0;
    int disp_bail_hold = 0;

    // Stage 1: offscreen FG interpolation / seeding on q4 (never blocks q4 on drawables).
    if (__builtin_expect(mfx_fg_enabled && mfx_fg_ok && mfx_fg_mtl4_ok, 0)) {
        int has_snap = atomic_exchange_explicit(&fg_snap_valid, 0, memory_order_acq_rel);
        NSUInteger snap_w = fg_snap_w, snap_h = fg_snap_h;
        fg_snap_w = 0;
        fg_snap_h = 0;
        if (has_snap && src && pipeline && fg_depth_r32f && fg_motion_snap) {
            NSUInteger in_w = snap_w, in_h = snap_h;
            NSUInteger out_w = src.width, out_h = src.height;
            id<MTL4FXFrameInterpolator> fg4 = (id<MTL4FXFrameInterpolator>)mtl4_get_frame_interpolator(
                src.pixelFormat, MTLPixelFormatR32Float, fg_motion_snap.pixelFormat,
                split ? src.pixelFormat : MTLPixelFormatInvalid, src.pixelFormat,
                in_w, in_h, out_w, out_h);
            if (split && (!fg4 || (src.usage & fg4.uiTextureUsage) != fg4.uiTextureUsage
                          || (fg_curr_color.usage & fg4.colorTextureUsage) != fg4.colorTextureUsage
                          || (fg_depth_r32f.usage & fg4.depthTextureUsage) != fg4.depthTextureUsage
                          || (fg_motion_snap.usage & fg4.motionTextureUsage) != fg4.motionTextureUsage)) {
                split = NO;
                fg4 = (id<MTL4FXFrameInterpolator>)mtl4_get_frame_interpolator(
                    src.pixelFormat, MTLPixelFormatR32Float, fg_motion_snap.pixelFormat,
                    MTLPixelFormatInvalid, src.pixelFormat, in_w, in_h, out_w, out_h);
            }
            if (fg4
                && (fg_depth_r32f.usage & fg4.depthTextureUsage) == fg4.depthTextureUsage
                && (fg_motion_snap.usage & fg4.motionTextureUsage) == fg4.motionTextureUsage) {
                MTLTextureUsage col_u = MTLTextureUsageShaderRead | fg4.colorTextureUsage;
                MTLTextureUsage out_u = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | fg4.outputTextureUsage;
                int prev_matches = atomic_load_explicit(&fg_prev_ready, memory_order_acquire)
                    && fg_prev_split == split
                    && fg_prev_color != nil
                    && fg_prev_w == (u64)out_w && fg_prev_h == (u64)out_h
                    && fg_prev_fmt == (u64)src.pixelFormat
                    && (fg_prev_usage & (u64)col_u) == (u64)col_u;
                fg_prev_split = split;
                if (!prev_matches || !drawable_interp) {
                    id<MTLTexture> seed = mfx_ensure_private_tex(
                        &fg_prev_color, &fg_prev_w, &fg_prev_h, &fg_prev_fmt, &fg_prev_usage,
                        out_w, out_h, src.pixelFormat, col_u, nil);
                    if (seed) {
                        fg_seed_dst = seed;
                        fg_seeded_this_frame = 1;
                        atomic_store_explicit(&fg_prev_ready, 1, memory_order_release);
                        fg_need_reset = 1;
                        fg_prev_time_ns = now_ns();
                    } else {
                        atomic_store_explicit(&fg_prev_ready, 0, memory_order_release);
                        fg_need_reset = 1;
                    }
                    drawable_interp = nil;
                } else {
                    u64 now_fg = now_ns();
                    double elapsed_s = (fg_prev_time_ns > 0 && now_fg > fg_prev_time_ns)
                        ? (double)(now_fg - fg_prev_time_ns) * 1e-9 : (1.0 / 30.0);
                    double prev_ema = fg_ema_dt > 0.0 ? fg_ema_dt : (1.0 / 30.0);
                    fg_prev_time_ns = now_fg;
                    if (elapsed_s > 0.25) {
                        fg_need_reset = 1;
                        fg_ema_dt = 1.0 / 30.0;
                    } else {
                        double clamped_e = elapsed_s < 0.008 ? 0.008 : (elapsed_s > 0.125 ? 0.125 : elapsed_s);
                        fg_ema_dt = 0.85 * fg_ema_dt + 0.15 * clamped_e;
                    }
                    int hitch_skip = fg_hitch_skip_on();
                    int skip_interp = hitch_skip && elapsed_s > prev_ema * 2.0 && elapsed_s > 0.080;
                    int bail_hold = hitch_skip && elapsed_s > prev_ema * 1.35 && elapsed_s > 0.050;
                    if (skip_interp) {
                        fg_seed_dst = fg_prev_color;
                        fg_seeded_this_frame = 1;
                        fg_need_reset = 1;
                        drawable_interp = nil;
                    } else {
                        NSMutableArray *fg_retain = [NSMutableArray new];
                        id<MTLTexture> cur_c = mfx_ensure_private_tex(
                            &fg_curr_color, &fg_curr_w, &fg_curr_h, &fg_curr_fmt, &fg_curr_usage,
                            out_w, out_h, src.pixelFormat, col_u, fg_retain);
                        id<MTLTexture> out_c = mfx_ensure_private_tex(
                            &fg_interp_out, &fg_out_w, &fg_out_h, &fg_out_fmt, &fg_out_usage,
                            out_w, out_h, src.pixelFormat, out_u, fg_retain);
                        int fg_slot = (int)(mtl4_pres_idx++ & (MTL4_PRES_RING - 1));
                        int ip_slot = (int)(mtl4_pres_idx++ & (MTL4_PRES_RING - 1));
                        int slots_ok = 0;
                        if (cur_c && out_c && mtl4_wait_sem(mtl4_pres_sem[fg_slot], "present_fg")) {
                            if (mtl4_wait_sem(mtl4_pres_sem[ip_slot], "present_fg_disp")) {
                                slots_ok = 1;
                            } else {
                                dispatch_semaphore_signal(mtl4_pres_sem[fg_slot]);
                            }
                        }
                        if (slots_ok) {
                            if (mtl4_disp_done_val > 0) {
                                [q4 waitForEvent:mtl4_xev value:mtl4_disp_done_val];
                                mtl4_disp_done_val = 0;
                            }
                            os_unfair_lock_lock(&residency_lock);
                            drain_pending_residency();
                            if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
                            os_unfair_lock_unlock(&residency_lock);

                            int clean = fg_clean();
                            float dt = (clean && fg_snap_dt > 0.0f && isfinite(fg_snap_dt)) ? fg_snap_dt : (float)elapsed_s;
                            if (dt < 0.004f) dt = 0.004f;
                            if (dt > 0.25f) dt = 0.25f;
                            double half_dt = fg_ema_dt * 0.35;
                            if (half_dt < 0.004) half_dt = 0.004;
                            if (half_dt > 0.014) half_dt = 0.014;

                            float mv_sx = fg_mv_scale_custom ? fg_mv_sx : fg_snap_mv_sx;
                            float mv_sy = fg_mv_scale_custom ? fg_mv_sy : fg_snap_mv_sy;
                            float near_p = (clean && isfinite(fg_snap_near) && fg_snap_near > 0.0f) ? fg_snap_near : 0.1f;
                            float far_p = (clean && isfinite(fg_snap_far) && fg_snap_far > near_p) ? fg_snap_far : 1000.0f;
                            float fov_d = (clean && isfinite(fg_snap_fov) && fg_snap_fov > 0.0f && fg_snap_fov < 180.0f) ? fg_snap_fov : 60.0f;

                            id<MTL4CommandAllocator> fgalloc = (id<MTL4CommandAllocator>)mtl4_pres_alloc[fg_slot];
                            id<MTL4CommandBuffer> cb_fg4 = (id<MTL4CommandBuffer>)mtl4_pres_cb[fg_slot];
                            [fgalloc reset];
                            [cb_fg4 beginCommandBufferWithAllocator:fgalloc];
                            if (residency && detach_on()) [cb_fg4 useResidencySet:residency];

                            id fg_gth = mtl4_gt_acquire(1500);
                            struct gt_rec fg_gtr[2];
                            int fg_gtn = 0;

                            if (!split) {
                                id<MTL4ComputeCommandEncoder> bce = [cb_fg4 computeCommandEncoder];
                                [bce waitForFence:mtl4_fence beforeEncoderStages:MTLStageBlit];
                                if (mtl4_rfence_armed) [bce waitForFence:mtl4_rfence beforeEncoderStages:MTLStageBlit];
                                if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) {
                                    [bce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit
                                               visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                                    mtl4_need_queue_bar = 0;
                                }
                                [bce copyFromTexture:src sourceSlice:0 sourceLevel:0
                                        sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(out_w, out_h, 1)
                                           toTexture:cur_c destinationSlice:0 destinationLevel:0
                                   destinationOrigin:MTLOriginMake(0, 0, 0)];
                                [bce updateFence:mtl4_fence afterEncoderStages:MTLStageBlit];
                                [bce endEncoding];
                                mtl4_rfence_armed = 0;
                            }

                            BOOL reset_fg = fg_need_reset || fg_snap_reset;
                            id<MTLTexture> prev_c = fg_prev_color;
                            fg4.colorTexture = cur_c;
                            fg4.prevColorTexture = prev_c;
                            fg4.depthTexture = fg_depth_r32f;
                            fg4.motionTexture = fg_motion_snap;
                            fg4.uiTexture = split ? src : nil;
                            fg4.uiTextureComposited = split;
                            fg4.outputTexture = out_c;
                            fg4.motionVectorScaleX = mv_sx;
                            fg4.motionVectorScaleY = mv_sy;
                            fg4.jitterOffsetX = 0.0f;
                            fg4.jitterOffsetY = 0.0f;
                            fg4.deltaTime = dt;
                            fg4.nearPlane = near_p;
                            fg4.farPlane = far_p;
                            fg4.fieldOfView = fov_d;
                            fg4.aspectRatio = (float)out_w / (float)out_h;
                            fg4.shouldResetHistory = reset_fg;
                            fg4.depthReversed = fg_snap_depth_rev ? YES : NO;
                            fg4.fence = mtl4_rfence_armed ? mtl4_rfence : mtl4_fence;
                            if (fg_gth) {
                                [cb_fg4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)fg_gth atIndex:0];
                                memset(&fg_gtr[0], 0, sizeof(fg_gtr[0]));
                                fg_gtr[0].kind = 0; fg_gtr[0].calls = 1;
                                fg_gtr[0].pipe = GT_MFX_FG; fg_gtr[0].pipes = 1; fg_gtr[0].last_pipe = GT_MFX_FG;
                            }
                            [fg4 encodeToCommandBuffer:cb_fg4];
                            if (fg_gth) {
                                [cb_fg4 writeTimestampIntoHeap:(id<MTL4CounterHeap>)fg_gth atIndex:1];
                                fg_gtn = 1;
                            }
                            fg4.colorTexture = nil; fg4.prevColorTexture = nil;
                            fg4.depthTexture = nil; fg4.motionTexture = nil;
                            fg4.uiTexture = nil; fg4.outputTexture = nil;
                            fg_need_reset = 0;
                            mtl4_need_queue_bar = 1;
                            mtl4_rfence_armed = 0;
                            mtl4_last_was_render = 0;

                            [cb_fg4 endCommandBuffer];
                            [fg_retain addObject:fg4];
                            [fg_retain addObject:cur_c];
                            [fg_retain addObject:out_c];
                            if (prev_c) [fg_retain addObject:prev_c];
                            if (src) [fg_retain addObject:src];

                            u64 pace_id = before_fg ? frame_id : 0;
                            dispatch_semaphore_t fgsem = mtl4_pres_sem[fg_slot];
                            struct gt_rec *fg_gtr_copy = NULL;
                            if (fg_gth && fg_gtn > 0) {
                                fg_gtr_copy = malloc(sizeof(fg_gtr[0]));
                                if (fg_gtr_copy) memcpy(fg_gtr_copy, &fg_gtr[0], sizeof(fg_gtr[0]));
                            }
                            MTL4CommitOptions *fgopts = [MTL4CommitOptions new];
                            [fgopts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
                                (void)fg_retain;
                                if (fb.error) {
                                    if (error_word) atomic_fetch_add(error_word, 1);
                                    mtl4_note_fault("present_fg", frame_id, fb.error);
                                } else if (gpu_word && fb.GPUEndTime > fb.GPUStartTime && (fb.GPUEndTime - fb.GPUStartTime) < 60.0) {
                                    u64 cb_ns = (u64)((fb.GPUEndTime - fb.GPUStartTime) * 1e9);
                                    if (pace_id) fprintf(stderr, "pace32 interp frame=%llu projected=0 gpu_ns=%llu\n", pace_id, cb_ns);
                                    atomic_fetch_add(gpu_word, cb_ns);
                                }
                                if (fg_gth) mtl4_gt_account_and_release(fg_gth, fg_gtr_copy, fg_gtr_copy ? fg_gtn : 0);
                                free(fg_gtr_copy);
                                dispatch_semaphore_signal(fgsem);
                            }];
                            [q4 commit:&cb_fg4 count:1 options:fgopts];
                            mtl4_last_on_m3 = 0;

                            u64 fg_seq = ++fg_interp_count;
                            if (fg_seq == 1) {
                                fprintf(stderr, "winmac_metal: MetalFX 4 Frame Generation active (world=%lux%lu fmt=%lu, mv/depth=%lux%lu, drawable=%lux%lu)\n",
                                        (unsigned long)out_w, (unsigned long)out_h, (unsigned long)src.pixelFormat,
                                        (unsigned long)in_w, (unsigned long)in_h,
                                        (unsigned long)drawable_interp.texture.width, (unsigned long)drawable_interp.texture.height);
                            }

                            fg_disp_ready = 1;
                            disp_ip_slot = ip_slot;
                            disp_cur_c = cur_c;
                            disp_out_c = out_c;
                            disp_prev_c = prev_c;
                            disp_reset_fg = reset_fg;
                            disp_half_dt = half_dt;
                            disp_bail_hold = bail_hold;

                            present_src = split ? src : cur_c;
                            id<MTLTexture> tmp_t = fg_prev_color; fg_prev_color = fg_curr_color; fg_curr_color = tmp_t;
                            u64 tmp_u;
                            tmp_u = fg_prev_w; fg_prev_w = fg_curr_w; fg_curr_w = tmp_u;
                            tmp_u = fg_prev_h; fg_prev_h = fg_curr_h; fg_curr_h = tmp_u;
                            tmp_u = fg_prev_fmt; fg_prev_fmt = fg_curr_fmt; fg_curr_fmt = tmp_u;
                            tmp_u = fg_prev_usage; fg_prev_usage = fg_curr_usage; fg_curr_usage = tmp_u;
                            fg_paced_real = bail_hold ? 0 : 1;
                            fg_pace_dt = bail_hold ? 0.0 : half_dt;
                        } else {
                            drawable_interp = nil;
                        }
                    }
                }
            } else {
                drawable_interp = nil;
            }
        } else {
            atomic_store_explicit(&fg_prev_ready, 0, memory_order_release);
            fg_need_reset = 1;
            drawable_interp = nil;
        }
    }

    if (__builtin_expect(fg_seeded_this_frame && fg_seed_dst != nil && present_src != nil, 0)) {
        int seed_slot = (int)(mtl4_pres_idx++ & (MTL4_PRES_RING - 1));
        if (mtl4_wait_sem(mtl4_pres_sem[seed_slot], "present_fg_seed")) {
            if (mtl4_disp_done_val > 0) {
                [q4 waitForEvent:mtl4_xev value:mtl4_disp_done_val];
                mtl4_disp_done_val = 0;
            }
            os_unfair_lock_lock(&residency_lock);
            drain_pending_residency();
            if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
            os_unfair_lock_unlock(&residency_lock);

            id<MTLTexture> seed_src = split ? fg_curr_color : present_src;
            id<MTL4CommandAllocator> salloc = (id<MTL4CommandAllocator>)mtl4_pres_alloc[seed_slot];
            id<MTL4CommandBuffer> cb_seed4 = (id<MTL4CommandBuffer>)mtl4_pres_cb[seed_slot];
            [salloc reset];
            [cb_seed4 beginCommandBufferWithAllocator:salloc];
            if (residency && detach_on()) [cb_seed4 useResidencySet:residency];

            id<MTL4ComputeCommandEncoder> sce = [cb_seed4 computeCommandEncoder];
            [sce waitForFence:mtl4_fence beforeEncoderStages:MTLStageBlit];
            if (mtl4_rfence_armed) [sce waitForFence:mtl4_rfence beforeEncoderStages:MTLStageBlit];
            if (mtl4_need_queue_bar || atomic_exchange(&mtl4_post_fault_bar, 0)) {
                [sce barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit
                           visibilityOptions:MTL4VisibilityOptionDevice | MTL4VisibilityOptionResourceAlias];
                mtl4_need_queue_bar = 0;
            }
            [sce copyFromTexture:seed_src sourceSlice:0 sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(present_src.width, present_src.height, 1)
                       toTexture:fg_seed_dst destinationSlice:0 destinationLevel:0
               destinationOrigin:MTLOriginMake(0, 0, 0)];
            [sce updateFence:mtl4_fence afterEncoderStages:MTLStageBlit];
            [sce endEncoding];
            mtl4_rfence_armed = 0;
            mtl4_last_was_render = 0;

            [cb_seed4 endCommandBuffer];
            NSMutableArray *seed_retain = [NSMutableArray new];
            if (seed_src) [seed_retain addObject:seed_src];
            [seed_retain addObject:fg_seed_dst];
            dispatch_semaphore_t ssem = mtl4_pres_sem[seed_slot];
            MTL4CommitOptions *sopts = [MTL4CommitOptions new];
            [sopts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
                (void)seed_retain;
                if (fb.error) {
                    if (error_word) atomic_fetch_add(error_word, 1);
                    mtl4_note_fault("present_fg_seed", frame_id, fb.error);
                }
                dispatch_semaphore_signal(ssem);
            }];
            [q4 commit:&cb_seed4 count:1 options:sopts];
            mtl4_last_on_m3 = 0;
        }
    }

    // Stage 2: cross-queue handoff from q4 (render + FG compute) to dq4 (display queue).
    u64 handoff_val = ++mtl4_xval;
    [q4 signalEvent:mtl4_xev value:handoff_val];
    [dq4 waitForEvent:mtl4_xev value:handoff_val];

    // Stage 3a: interpolated frame drawable blit on dedicated display queue dq4.
    if (fg_disp_ready && drawable_interp) {
        id<MTL4CommandAllocator> ialloc = (id<MTL4CommandAllocator>)mtl4_pres_alloc[disp_ip_slot];
        id<MTL4CommandBuffer> cb_i4 = (id<MTL4CommandBuffer>)mtl4_pres_cb[disp_ip_slot];
        id<MTLBuffer> iubuf = mtl4_pres_ubuf[disp_ip_slot];
        size_t iuused = 0;
        NSMutableArray *disp_i_retain = [NSMutableArray new];
        if (disp_out_c) [disp_i_retain addObject:disp_out_c];
        if (disp_cur_c) [disp_i_retain addObject:disp_cur_c];
        if (disp_prev_c) [disp_i_retain addObject:disp_prev_c];

        [ialloc reset];
        [cb_i4 beginCommandBufferWithAllocator:ialloc];
        if (residency && detach_on()) [cb_i4 useResidencySet:residency];

        id<MTLTexture> itarget = drawable_interp.texture;
        MTLViewport iviewport = picture_viewport(itarget.width, itarget.height, fit);
        id<MTLTexture> iscaled = (filter == 2)
            ? mtl4_fx4_prepare(disp_out_c, itarget.pixelFormat, (NSUInteger)iviewport.width, (NSUInteger)iviewport.height, &disp_i_retain)
            : nil;
        if (iscaled) {
            os_unfair_lock_lock(&residency_lock);
            drain_pending_residency();
            if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
            os_unfair_lock_unlock(&residency_lock);
            id<MTL4ComputeCommandEncoder> sbc = [cb_i4 computeCommandEncoder];
            if (mtl4_disp_fence_armed) [sbc waitForFence:mtl4_disp_fence beforeEncoderStages:MTLStageBlit];
            [sbc copyFromTexture:disp_out_c toTexture:fx4_in];
            [sbc updateFence:mtl4_disp_fence afterEncoderStages:MTLStageBlit];
            [sbc endEncoding];
            id<MTL4FXSpatialScaler> ss4 = (id<MTL4FXSpatialScaler>)fx4_scaler;
            ss4.colorTexture = fx4_in;
            ss4.outputTexture = fx4_out;
            ss4.inputContentWidth = fx4_iw;
            ss4.inputContentHeight = fx4_ih;
            ss4.fence = mtl4_disp_fence;
            [ss4 encodeToCommandBuffer:cb_i4];
        }

        MTL4RenderPassDescriptor *ipass = [MTL4RenderPassDescriptor new];
        ipass.colorAttachments[0].texture = itarget;
        ipass.colorAttachments[0].storeAction = MTLStoreActionStore;
        ipass.colorAttachments[0].loadAction = fit ? MTLLoadActionClear : MTLLoadActionDontCare;
        if (fit) ipass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTL4RenderCommandEncoder> ienc = [cb_i4 renderCommandEncoderWithDescriptor:ipass];
        if (fit) [ienc setViewport:iviewport];
        if (iscaled) {
            [ienc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment
                        visibilityOptions:MTL4VisibilityOptionDevice];
        }
        [ienc setArgumentTable:at_v atStages:MTLRenderStageVertex];
        [ienc setArgumentTable:at_f atStages:MTLRenderStageFragment];
        if (fg_guard_pipeline && !disp_reset_fg && !split) {
            uint32_t linear = (filter == 1);
            [ienc setRenderPipelineState:fg_guard_pipeline];
            [at_f setTexture:disp_prev_c.gpuResourceID atIndex:1];
            [at_f setTexture:disp_cur_c.gpuResourceID atIndex:2];
            [at_f setAddress:mtl4_pres_push(iubuf, &iuused, &linear, sizeof(linear)) atIndex:0];
        } else {
            [ienc setRenderPipelineState:(filter == 1 && present_linear_pipeline) ? present_linear_pipeline : pipeline];
        }
        [at_f setTexture:(iscaled ?: disp_out_c).gpuResourceID atIndex:0];
        [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (a->overlay && overlay_pipeline) {
            [ienc setRenderPipelineState:overlay_pipeline];
            [at_f setTexture:((id<MTLTexture>)OBJ(a->overlay)).gpuResourceID atIndex:0];
            [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        if (fps_overlay_enabled() && fps_hud_pipeline && fg_hud_saved) {
            uint64_t ha = mtl4_pres_push(iubuf, &iuused, &fg_hud_last, sizeof(fg_hud_last));
            [ienc setRenderPipelineState:fps_hud_pipeline];
            [at_v setAddress:ha atIndex:0];
            [at_f setAddress:ha atIndex:0];
            [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        mtl4_draw_panels(ienc, at_v, at_f, iubuf, &iuused, iviewport);
        if (iscaled) {
            [ienc updateFence:mtl4_disp_fence afterEncoderStages:MTLStageFragment];
            mtl4_disp_fence_armed = 1;
        }
        [ienc endEncoding];
        [cb_i4 endCommandBuffer];

        dispatch_semaphore_t isem = mtl4_pres_sem[disp_ip_slot];
        MTL4CommitOptions *iopts = [MTL4CommitOptions new];
        [iopts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
            (void)disp_i_retain;
            if (fb.error) {
                if (error_word) atomic_fetch_add(error_word, 1);
                mtl4_note_fault("present_fg_disp", frame_id, fb.error);
            }
            dispatch_semaphore_signal(isem);
        }];
        if (!disp_bail_hold && spacing_enabled()) {
            int was_slow = spacing_slow;
            spacing_slow = spacing_active(was_slow && !disp_reset_fg, fg_ema_dt);
            if (spacing_slow) {
                disp_half_dt = spacing_pair(drawable_interp, drawable, frame_id, fg_ema_dt, disp_reset_fg || !was_slow);
                fg_pace_dt = disp_half_dt;
            }
        }
        if (before_fg) pace_display(drawable_interp, frame_id, 1);
        [dq4 waitForDrawable:drawable_interp];
        [dq4 commit:&cb_i4 count:1 options:iopts];
        [dq4 signalDrawable:drawable_interp];
        [drawable_interp present];
        fg_note_shown();
        drawable_interp = nil;
    } else if (fg_disp_ready) {
        dispatch_semaphore_signal(mtl4_pres_sem[disp_ip_slot]);
    }

    // Stage 3b: real frame drawable blit on dedicated display queue dq4.
    int rp_slot = (int)(mtl4_pres_idx++ & (MTL4_PRES_RING - 1));
    if (!mtl4_wait_sem(mtl4_pres_sem[rp_slot], "present_real")) {
        pthread_mutex_unlock(&submit_lock);
        a->width = target.width; a->height = target.height;
        a->cpu_ns = now_ns() - start; a->ok = 1;
        return YES;
    }
    id<MTL4CommandAllocator> ralloc = (id<MTL4CommandAllocator>)mtl4_pres_alloc[rp_slot];
    id<MTL4CommandBuffer> cb_r4 = (id<MTL4CommandBuffer>)mtl4_pres_cb[rp_slot];
    id<MTLBuffer> rubuf = mtl4_pres_ubuf[rp_slot];
    size_t ruused = 0;
    NSMutableArray *real_retain = [NSMutableArray new];
    if (present_src) [real_retain addObject:present_src];
    [ralloc reset];
    [cb_r4 beginCommandBufferWithAllocator:ralloc];
    if (residency && detach_on()) [cb_r4 useResidencySet:residency];

#ifdef WINMAC_HAVE_FSR4
    if (fsr4_requested() && atomic_fetch_add(&fsr4_presents, 1) == 1799 && !atomic_load(&fsr4_encoded))
        fprintf(stderr, "winmac_metal: FSR 4 requested but no neural frame encoded in 1800 presents; check the temporal input path\n");
#endif

    id<MTLTexture> plane = pipeline ? present_src : nil;
    id<MTLTexture> scaled = (filter == 2 && plane)
        ? mtl4_fx4_prepare(plane, target.pixelFormat, (NSUInteger)viewport.width, (NSUInteger)viewport.height, &real_retain)
        : nil;
    if (scaled) {
        os_unfair_lock_lock(&residency_lock);
        drain_pending_residency();
        if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
        os_unfair_lock_unlock(&residency_lock);
        id<MTL4ComputeCommandEncoder> fbc = [cb_r4 computeCommandEncoder];
        if (mtl4_disp_fence_armed) [fbc waitForFence:mtl4_disp_fence beforeEncoderStages:MTLStageBlit];
        [fbc copyFromTexture:plane toTexture:fx4_in];
        [fbc updateFence:mtl4_disp_fence afterEncoderStages:MTLStageBlit];
        [fbc endEncoding];
        id<MTL4FXSpatialScaler> ss4 = (id<MTL4FXSpatialScaler>)fx4_scaler;
        ss4.colorTexture = fx4_in;
        ss4.outputTexture = fx4_out;
        ss4.inputContentWidth = fx4_iw;
        ss4.inputContentHeight = fx4_ih;
        ss4.fence = mtl4_disp_fence;
        [ss4 encodeToCommandBuffer:cb_r4];
    }

    MTL4RenderPassDescriptor *rpass = [MTL4RenderPassDescriptor new];
    rpass.colorAttachments[0].texture = target;
    rpass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (fit) {
        rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    } else if (pipeline) {
        rpass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    } else {
        double f = (double)(frame_id % 240) / 240.0;
        rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpass.colorAttachments[0].clearColor = MTLClearColorMake(0.1 + 0.5 * f, 0.25, 0.6 - 0.5 * f, 1.0);
    }

    id<MTL4RenderCommandEncoder> renc = [cb_r4 renderCommandEncoderWithDescriptor:rpass];
    if (fit) [renc setViewport:viewport];
    if (scaled) {
        [renc barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageFragment
                    visibilityOptions:MTL4VisibilityOptionDevice];
    }
    [renc setArgumentTable:at_v atStages:MTLRenderStageVertex];
    [renc setArgumentTable:at_f atStages:MTLRenderStageFragment];
    if (pipeline) {
        [renc setRenderPipelineState:(filter == 1 && present_linear_pipeline && !scaled) ? present_linear_pipeline : pipeline];
        [at_f setTexture:(scaled ?: plane).gpuResourceID atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (a->overlay && overlay_pipeline) {
            [renc setRenderPipelineState:overlay_pipeline];
            [at_f setTexture:((id<MTLTexture>)OBJ(a->overlay)).gpuResourceID atIndex:0];
            [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    }
    if (fps_overlay_enabled() && fps_hud_pipeline) {
        struct fps_hud_uniform hud;
        fill_fps_hud(&hud, mfx_fg_enabled && mfx_fg_ok);
        fg_hud_last = hud;
        fg_hud_saved = 1;
        uint64_t ha = mtl4_pres_push(rubuf, &ruused, &hud, sizeof(hud));
        [renc setRenderPipelineState:fps_hud_pipeline];
        [at_v setAddress:ha atIndex:0];
        [at_f setAddress:ha atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
    mtl4_draw_panels(renc, at_v, at_f, rubuf, &ruused, viewport);
    if (scaled) {
        [renc updateFence:mtl4_disp_fence afterEncoderStages:MTLStageFragment];
        mtl4_disp_fence_armed = 1;
    }
    [renc endEncoding];

    os_unfair_lock_lock(&residency_lock);
    drain_pending_residency();
    if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
    os_unfair_lock_unlock(&residency_lock);

    [cb_r4 endCommandBuffer];
    dispatch_semaphore_t rsem = mtl4_pres_sem[rp_slot];
    MTL4CommitOptions *ropts = [MTL4CommitOptions new];
    [ropts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
        (void)real_retain;
        if (fb.error) {
            if (error_word) atomic_fetch_add(error_word, 1);
            mtl4_note_fault("present_real", frame_id, fb.error);
        }
        dispatch_semaphore_signal(rsem);
    }];

    if (!fg_paced_real && spacing_slow) {
        spacing_slow = 0;
        os_unfair_lock_lock(&spacing_lock);
        spacing_delay(&spacing, 0, 1);
        os_unfair_lock_unlock(&spacing_lock);
    }
    if (before_fg) pace_display(drawable, frame_id, 0);
    [dq4 waitForDrawable:drawable];
    [dq4 commit:&cb_r4 count:1 options:ropts];
    [dq4 signalDrawable:drawable];
    u64 disp_done = ++mtl4_xval;
    [dq4 signalEvent:mtl4_xev value:disp_done];
    mtl4_disp_done_val = disp_done;
    if (fg_paced_real) [drawable presentAfterMinimumDuration:fg_pace_dt];
    else [drawable present];

    pthread_mutex_unlock(&submit_lock);
    a->width = target.width;
    a->height = target.height;
    a->cpu_ns = now_ns() - start;
    a->ok = 1;
    if (before_fg) pace_frame(a->frame, a->pipes_left, before_real - before_fg, real_ns, 1);
    return YES;
}

static BOOL present_mtl4_body(
    struct present_args *a, id<CAMetalDrawable> drawable, id<CAMetalDrawable> drawable_interp,
    id<MTLTexture> target, BOOL fit, MTLViewport viewport, id<MTLRenderPipelineState> pipeline,
    u64 start, u64 before_fg, u64 before_real, u64 real_ns)
{
    if (@available(macOS 26.0, *)) {
        return present_mtl4_body_impl(a, drawable, drawable_interp, target, fit, viewport,
                                      pipeline, start, before_fg, before_real, real_ns);
    }
    return NO;
}

#else

static int mtl4_fx_enabled(void) { return 0; }
static void mtl4_fx_init(void) {}
static BOOL present_mtl4_body(
    struct present_args *a, id<CAMetalDrawable> drawable, id<CAMetalDrawable> drawable_interp,
    id<MTLTexture> target, BOOL fit, MTLViewport viewport, id<MTLRenderPipelineState> pipeline,
    u64 start, u64 before_fg, u64 before_real, u64 real_ns)
{
    (void)a; (void)drawable; (void)drawable_interp; (void)target; (void)fit; (void)viewport;
    (void)pipeline; (void)start; (void)before_fg; (void)before_real; (void)real_ns;
    return NO;
}

#endif
