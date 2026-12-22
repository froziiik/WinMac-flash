// Occlusion queries (WINMAC_METAL_OCCLUSION_QUERIES=1): K_VISIBILITY for the Metal 3 and the Metal 4 stream walk.
// Included by tools/macos/metal-bridge.sh after the stream's kinds.

// The visibility buffer a pass's K_VISIBILITY commands use (0 if none), looking from `from` to the pass's end.
static u64 pass_visibility_buffer(const u64 *w, u64 from, u64 words)
{
    for (u64 i = from; i < words;) {
        u64 h = w[i], l = (h >> 16) & 0xffff, k = h & 0xffff;
        if (l == 0 || k == K_END_PASS || k == K_PASS) break;
        if (k == K_VISIBILITY && l == 4 && i + 2 < words && w[i + 1] != 0 && w[i + 2] != 0) return w[i + 2];
        i += l;
    }
    return 0;
}

// K_VISIBILITY's operands `o` on a render encoder of either command model, in a pass whose visibility buffer is
// `pass_buf`. `mode` and `off` keep what is set, for a pass that is split and opened again.
static void encode_visibility(id<MTLRenderCommandEncoder> r3, id r4, const u64 *o, u64 pass_buf, u64 *mode, u64 *off)
{
    if (!pass_buf || (o[0] && o[1] != pass_buf)) return;
    MTLVisibilityResultMode m = o[0] == 0 ? MTLVisibilityResultModeDisabled
        : o[0] == 1 ? MTLVisibilityResultModeBoolean : MTLVisibilityResultModeCounting;
    *mode = (u64)m;
    *off = o[0] ? o[2] : 0;
    if (r3) [r3 setVisibilityResultMode:m offset:(NSUInteger)*off];
#if WINMAC_HAVE_MTL4
    if (@available(macOS 26.0, *))
        if (r4) [(id<MTL4RenderCommandEncoder>)r4 setVisibilityResultMode:m offset:(NSUInteger)*off];
#else
    (void)r4;
#endif
}
