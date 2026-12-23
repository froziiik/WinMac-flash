// 3x and 4x frame generation (WINMAC_FG_MULTIPLIER): the projection of tools/metal/fg-projection makes two or three
// frames between two real ones. Included by tools/macos/metal-bridge.sh ahead of present(); the Metal 4 present
// (mtl4-fx.h) shares fg_multi_begin and fg_multi_end. Guarded by `submit_lock`.

enum { FG_MULTI_MAX = 3 };

// What one real frame's made frames are made of.
struct fg_multi {
    int n;                                  // frames to make; 0: none this time
    id<MTLTexture> cur, prev, out[FG_MULTI_MAX];
    id<MTLTexture> seed;                    // this frame starts a history: kept here for the next
    float mv_sx, mv_sy, fov;
    BOOL reset, hold;                       // hold: a slow frame, shown without waiting
    double dt;                              // seconds between two frames shown
    NSMutableArray *retain;
};

// The Metal 4 present shows its frames on a queue of their own, so each needs a texture of its own.
static id<MTLTexture> fg_multi_tex[FG_MULTI_MAX - 1];
static u64 fg_multi_w[FG_MULTI_MAX - 1], fg_multi_h[FG_MULTI_MAX - 1];
static u64 fg_multi_fmt[FG_MULTI_MAX - 1], fg_multi_usage[FG_MULTI_MAX - 1];

static void fg_multi_release(void)
{
    for (int i = 0; i < FG_MULTI_MAX - 1; i++) {
        if (fg_multi_tex[i]) defer_unresident(fg_multi_tex[i]);
        fg_multi_tex[i] = nil;
    }
}

// Fills `m`. `can_show`: no drawable is held yet, so the made frames can go ahead of the real one.
// `own_out`: a texture for each made frame, not one for all.
static void fg_multi_begin(struct fg_multi *m, id<MTLTexture> src, BOOL split, NSUInteger in_w, NSUInteger in_h,
                           BOOL can_show, BOOL own_out)
{
    NSUInteger out_w = src.width, out_h = src.height;
    MTLTextureUsage col_u = MTLTextureUsageShaderRead;
    MTLTextureUsage out_u = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite;
    if (!fg_project_compile(device) || !fg_project_size(in_w, in_h, out_w, out_h)
        || !fg_project_match(src, MTLPixelFormatRGBA8Unorm, out_w, out_h, MTLTextureUsageShaderRead)) {
        fg_idle(7, "the snapshot or source texture is not one 3x and 4x can project");
        return;
    }
    u64 now = now_ns();
    // On a camera cut the two colours belong to different shots. Seed
    // from the new picture even when the frame interval looks normal.
    BOOL cut = fg_snap_reset || fg_snap_dt > 0.180f || (fg_prev_time_ns && now - fg_prev_time_ns > 180000000ull);
    BOOL matches = atomic_load_explicit(&fg_prev_ready, memory_order_acquire)
        && fg_prev_split == split && !cut && fg_prev_color
        && fg_prev_w == (u64)out_w && fg_prev_h == (u64)out_h
        && fg_prev_fmt == (u64)src.pixelFormat && (fg_prev_usage & (u64)col_u) == (u64)col_u;
    fg_prev_split = split;
    if (!matches || !can_show) {
        fg_project_ready = fg_was_projected = NO;
        m->seed = mfx_ensure_private_tex(&fg_prev_color, &fg_prev_w, &fg_prev_h, &fg_prev_fmt, &fg_prev_usage,
                                         out_w, out_h, src.pixelFormat, col_u, nil);
        if (m->seed) fg_prev_time_ns = now;
        else fg_idle(9, "no texture for the frame before");
        atomic_store_explicit(&fg_prev_ready, m->seed != nil, memory_order_release);
        fg_need_reset = 1;
        return;
    }
    double elapsed = (fg_prev_time_ns > 0 && now > fg_prev_time_ns) ? (double)(now - fg_prev_time_ns) * 1e-9 : 1.0 / 30.0;
    double ema = fg_ema_dt > 0.0 ? fg_ema_dt : 1.0 / 30.0;
    fg_prev_time_ns = now;
    if (elapsed > 0.25) {
        fg_need_reset = 1;
        fg_ema_dt = 1.0 / 30.0;
    } else {
        fg_ema_dt = 0.85 * fg_ema_dt + 0.15 * (elapsed < 0.008 ? 0.008 : elapsed > 0.125 ? 0.125 : elapsed);
    }
    int hitch = fg_hitch_skip_on();
    if (hitch && elapsed > ema * 2.0 && elapsed > 0.080) {
        m->seed = fg_prev_color;
        fg_need_reset = 1;
        return;
    }
    int n = fg_multiplier - 1;
    if (n > FG_MULTI_MAX) n = FG_MULTI_MAX;
    m->retain = [NSMutableArray new];
    m->cur = mfx_ensure_private_tex(&fg_curr_color, &fg_curr_w, &fg_curr_h, &fg_curr_fmt, &fg_curr_usage,
                                    out_w, out_h, src.pixelFormat, col_u, m->retain);
    m->out[0] = mfx_ensure_private_tex(&fg_interp_out, &fg_out_w, &fg_out_h, &fg_out_fmt, &fg_out_usage,
                                       out_w, out_h, src.pixelFormat, out_u, m->retain);
    BOOL made = m->cur && m->out[0];
    for (int i = 1; i < n; i++) {
        m->out[i] = !own_out ? m->out[0]
            : mfx_ensure_private_tex(&fg_multi_tex[i - 1], &fg_multi_w[i - 1], &fg_multi_h[i - 1],
                                     &fg_multi_fmt[i - 1], &fg_multi_usage[i - 1],
                                     out_w, out_h, src.pixelFormat, out_u, m->retain);
        if (!m->out[i]) made = NO;
    }
    if (!made) {
        fg_idle(10, "no texture for the frames 3x and 4x make");
        return;
    }
    os_unfair_lock_lock(&residency_lock);
    drain_pending_residency();
    if (residency_dirty) { pace_residency(residency); if (keep_ms() || detach_on()) keep_resident(); residency_dirty = 0; }
    os_unfair_lock_unlock(&residency_lock);
    m->prev = fg_prev_color;
    m->mv_sx = fg_mv_scale_custom ? fg_mv_sx : fg_snap_mv_sx;
    m->mv_sy = fg_mv_scale_custom ? fg_mv_sy : fg_snap_mv_sy;
    m->fov = (fg_clean() && isfinite(fg_snap_fov) && fg_snap_fov > 0.0f && fg_snap_fov < 180.0f) ? fg_snap_fov : 60.0f;
    m->reset = fg_need_reset || fg_snap_reset;
    m->hold = hitch && elapsed > ema * 1.35 && elapsed > 0.050;
    m->dt = fg_ema_dt / (double)(n + 1);
    if (m->dt < 0.002) m->dt = 0.002;
    if (m->dt > 0.030) m->dt = 0.030;
    m->n = n;
}

// After at least one frame was made: this frame's picture becomes the one before the next.
static void fg_multi_end(const struct fg_multi *m, NSUInteger in_w, NSUInteger in_h, const char *path)
{
    if (++fg_interp_count == 1)
        fprintf(stderr, "winmac_metal: Projected %dx Frame Generation active (%s, world=%lux%lu, mv/depth=%lux%lu, "
                "mv_scale=%.2f,%.2f, fov=%.1f)\n", m->n + 1, path, (unsigned long)m->cur.width,
                (unsigned long)m->cur.height, (unsigned long)in_w, (unsigned long)in_h, m->mv_sx, m->mv_sy, m->fov);
    fg_was_projected = YES;
    fg_need_reset = 0;
    id<MTLTexture> t = fg_prev_color; fg_prev_color = fg_curr_color; fg_curr_color = t;
    u64 u;
    u = fg_prev_w; fg_prev_w = fg_curr_w; fg_curr_w = u;
    u = fg_prev_h; fg_prev_h = fg_curr_h; fg_curr_h = u;
    u = fg_prev_fmt; fg_prev_fmt = fg_curr_fmt; fg_curr_fmt = u;
    u = fg_prev_usage; fg_prev_usage = fg_curr_usage; fg_curr_usage = u;
}

// The Metal 3 present's: makes and shows the frames of `m`. NO: none was shown.
static BOOL fg_multi_m3(const struct fg_multi *m, const struct present_args *a, id<MTLTexture> src,
                        id<MTLRenderPipelineState> pipeline, int filter, BOOL fit, BOOL split,
                        NSUInteger in_w, NSUInteger in_h, BOOL paced)
{
    int shown = 0, mult = m->n + 1;
    u64 frame = a->frame;
    NSMutableArray *retain = m->retain;
    for (int sub = 1; sub <= m->n; ++sub) {
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) { fg_idle(11, "no drawable for a made frame"); break; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (sub == 1) {
            mtl4_sync_to_m3(cb);
            if (!split) {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit waitForFence:fence];
                [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(src.width, src.height, 1)
                            toTexture:m->cur destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit updateFence:fence];
                [blit endEncoding];
            }
        }
        if (!fg_project_encode_at(cb, fence, m->cur, m->prev, src, m->out[sub - 1], fg_depth_r32f, fg_motion_snap,
                                  m->mv_sx, m->mv_sy, m->fov, fg_snap_depth_rev != 0, m->reset,
                                  (float)sub / (float)mult, sub == 1, sub == m->n)) {
            fg_idle(12, "the projection of 3x and 4x could not be encoded");
            break;
        }
        fg_encode_interp_pass(cb, drawable, m->out[sub - 1], m->cur, src, a->overlay, pipeline, filter, fit, split,
                              !m->reset, NO, NO, m->mv_sx, m->mv_sy, NULL);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            (void)retain;
            if (done.status == MTLCommandBufferStatusError) {
                if (error_word) atomic_fetch_add(error_word, 1);
                static _Atomic u64 said;
                if (atomic_fetch_add(&said, 1) < 4)
                    fprintf(stderr, "winmac_metal: fg %dx command buffer failed: code %ld, %s\n", mult,
                            (long)done.error.code, done.error.localizedDescription.UTF8String ?: "?");
            } else if (gpu_word && done.GPUEndTime > done.GPUStartTime && done.GPUEndTime - done.GPUStartTime < 60.0) {
                u64 ns = (u64)((done.GPUEndTime - done.GPUStartTime) * 1e9);
                if (paced) fprintf(stderr, "pace32 interp frame=%llu sub=%d/%d gpu_ns=%llu\n", frame, sub, mult, ns);
                atomic_fetch_add(gpu_word, ns);
            }
        }];
        if (paced) pace_display(drawable, frame, 1);
        if (sub == 1 || m->hold) [cb presentDrawable:drawable];
        else [cb presentDrawable:drawable afterMinimumDuration:m->dt];
        commit_timed(cb);
        fg_note_shown();
        shown++;
    }
    if (!shown) return NO;
    fg_multi_end(m, in_w, in_h, "Metal 3");
    return YES;
}
