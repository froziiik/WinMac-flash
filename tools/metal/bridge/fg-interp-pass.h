// Frame generation present-pass helpers, split from tools/macos/metal-bridge.sh.

static BOOL fg_drawable_fallback(void)
{
    static dispatch_once_t once;
    static BOOL enabled;
    dispatch_once(&once, ^{
        const char *value = getenv("WINMAC_METALFX_FG_FALLBACK");
        enabled = value && !strcmp(value, "1");
    });
    return enabled;
}

static MTLRenderPassDescriptor *fg_setup_real_pass(
    id<CAMetalDrawable> drawable, const struct present_args *a, BOOL fit,
    id<MTLRenderPipelineState> pipeline, id<MTLTexture> *out_target, MTLViewport *out_viewport)
{
    id<MTLTexture> target = drawable.texture;
    id<MTLTexture> picture = a->texture ? OBJ(a->texture) : nil;
    MTLViewport viewport = picture_viewport(target.width, target.height, fit, picture.width, picture.height);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (fit) {
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    } else if (pipeline) {
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    } else {
        double f = (double)(a->frame % 240) / 240.0;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1 + 0.5 * f, 0.25, 0.6 - 0.5 * f, 1.0);
    }
    *out_target = target;
    *out_viewport = viewport;
    return pass;
}

// `midway`: the frame is made halfway between the two real ones, which is where fg_moved_fragment looks for its motion.
static void fg_encode_interp_pass(
    id<MTLCommandBuffer> cb_interp, id<CAMetalDrawable> drawable_interp,
    id<MTLTexture> out_c, id<MTLTexture> cur_c, id<MTLTexture> src,
    u64 overlay, id<MTLRenderPipelineState> pipeline, int filter, BOOL fit,
    BOOL split, BOOL use_guard, BOOL edge_guard, BOOL midway, float mv_sx, float mv_sy, BOOL *out_replay_guard)
{
    id<MTLTexture> itarget = drawable_interp.texture;
    MTLRenderPassDescriptor *ipass = [MTLRenderPassDescriptor renderPassDescriptor];
    ipass.colorAttachments[0].texture = itarget;
    ipass.colorAttachments[0].storeAction = MTLStoreActionStore;
    ipass.colorAttachments[0].loadAction = fit ? MTLLoadActionClear : MTLLoadActionDontCare;
    if (fit) ipass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    MTLViewport iviewport = picture_viewport(itarget.width, itarget.height, fit, src.width, src.height);
    // The made frame goes through the spatial scaler as the real one does below
    // (WINMAC_METAL_PRESENT_FILTER=metalfx). Drawn nearest, every other frame was
    // scaled another way than the real ones.
    id<MTLTexture> iscaled = filter == 2
        ? fx_prepare(out_c, itarget.pixelFormat, iviewport.width, iviewport.height) : nil;
    if (iscaled) {
        id<MTLBlitCommandEncoder> iblit = [cb_interp blitCommandEncoder];
        [iblit waitForFence:fence];
        [iblit copyFromTexture:out_c toTexture:fx_in];
        [iblit endEncoding];
        fx_scaler.colorTexture = fx_in;
        fx_scaler.outputTexture = fx_out;
        fx_scaler.inputContentWidth = fx_iw; fx_scaler.inputContentHeight = fx_ih;
        [fx_scaler encodeToCommandBuffer:cb_interp];
        fx_scaler.colorTexture = nil;
        fx_scaler.outputTexture = nil;
    }
    id<MTLRenderCommandEncoder> ienc = [cb_interp renderCommandEncoderWithDescriptor:ipass];
    if (fit) set_picture_viewport(ienc, iviewport);
    [ienc waitForFence:fence beforeStages:MTLRenderStageFragment];
    // The guard compares pre-HUD scene colours; under UI split, the split
    // variants compare src against cur_c and leave HUD texels untouched.
    id<MTLRenderPipelineState> guard_pso = split ? fg_guard_split_pipeline : fg_guard_pipeline;
    id<MTLRenderPipelineState> edge_pso = split ? fg_edge_split_pipeline : fg_edge_pipeline;
    if (guard_pso && use_guard && (!split || src)) {
        edge_guard = edge_guard && edge_pso;
        id<MTLRenderPipelineState> moved = !midway ? nil : split ? fg_moved_split_pipeline : fg_moved_pipeline;
        if (out_replay_guard) *out_replay_guard = !split && !iscaled && !edge_guard && !moved;
        uint32_t linear = filter != 0; // (mtl4-fx.h)
        [ienc setRenderPipelineState:moved ?: edge_guard ? edge_pso : guard_pso];
        if (edge_guard || moved) {
            float params[4] = {mv_sx, mv_sy, fg_snap_depth_rev, edge_guard};
            [ienc setFragmentTexture:fg_motion_snap atIndex:3];
            [ienc setFragmentTexture:fg_depth_r32f atIndex:4];
            if (split) [ienc setFragmentTexture:src atIndex:5];
            [ienc setFragmentBytes:params length:sizeof(params) atIndex:1];
            static dispatch_once_t notice;
            if (edge_guard) dispatch_once(&notice, ^{
                fprintf(stderr, "winmac_metal: FG motion edge guard active\n");
            });
        } else if (split) {
            [ienc setFragmentTexture:src atIndex:3];
        }
        [ienc setFragmentTexture:fg_prev_color atIndex:1];
        [ienc setFragmentTexture:cur_c atIndex:2];
        [ienc setFragmentBytes:&linear length:sizeof(linear) atIndex:0];
    } else {
        [ienc setRenderPipelineState:(filter == 1 && present_linear_pipeline) ? present_linear_pipeline : pipeline];
    }
    [ienc setFragmentTexture:iscaled ?: out_c atIndex:0];
    [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    if (overlay && overlay_pipeline) {
        [ienc setRenderPipelineState:overlay_pipeline];
        [ienc setFragmentTexture:OBJ(overlay) atIndex:0];
        [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    // The frame-rate overlay as the last real frame had it (its samples are the real frames').
    if (fps_overlay_enabled() && fps_hud_pipeline && fg_hud_saved) {
        fit_fps_hud(&fg_hud_last, itarget.width, itarget.height, iviewport.width, iviewport.height);
        [ienc setRenderPipelineState:fps_hud_pipeline];
        [ienc setVertexBytes:&fg_hud_last length:sizeof(fg_hud_last) atIndex:0];
        [ienc setFragmentBytes:&fg_hud_last length:sizeof(fg_hud_last) atIndex:0];
        [ienc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
    draw_panels(ienc, iviewport);
    [ienc updateFence:fence afterStages:MTLRenderStageFragment];
    [ienc endEncoding];
}
