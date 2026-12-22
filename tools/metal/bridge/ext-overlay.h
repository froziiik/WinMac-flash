// 31: a plugin's overlay (`metal/external_overlay.rs`): textures and one list of triangles, laid out as Dear ImGui's,
// drawn last over every picture presented, the made frames too, on both the Metal 3 and the Metal 4 queue.
//   op 0: an RGBA8 texture, straight alpha (`width` x `height`, tightly packed at `pixels`); its number in `handle`.
//   op 1: texture `handle` is given up.
//   op 2: the list to draw from now on; `cmd_count` 0 draws nothing.
//   op 3: `handle` 1: a menu wants the pointer, so mouse look lets it go and takes no click; 0: as it was before.
// Included once by tools/macos/metal-bridge.sh, ahead of draw_panels.

#define EXT_TEXTURES 512
#define EXT_TEXTURE_SIDE 16384
struct ext_vert { float x, y, u, v; uint32_t rgba; };
struct ext_cmd {
    float clip[4]; // left, top, right, bottom, in the list's own coordinates
    u64 texture;
    uint32_t count, first;
    int32_t base;
    uint32_t pad;
};
_Static_assert(sizeof(struct ext_vert) == 20 && sizeof(struct ext_cmd) == 40, "the plugin's layout");
struct ext_overlay_args {
    u64 op, handle, width, height, pixels, verts, vert_count, indices, index_count, cmds, cmd_count;
    float view_w, view_h;
    u64 ok;
};

static os_unfair_lock ext_lock = OS_UNFAIR_LOCK_INIT;
static id<MTLTexture> ext_tex[EXT_TEXTURES];
static id<MTLRenderPipelineState> ext_pipeline;
// The list drawn now: one over the view's size (EXT_HEAD bytes), the vertices, the indices. A changed list gets a buffer of its own, since a
// present still on its way reads the one before.
#define EXT_HEAD 16
static id<MTLBuffer> ext_buf;
static size_t ext_vert_bytes, ext_index_bytes;
static struct ext_cmd *ext_cmds;
static uint32_t ext_cmd_count;
static float ext_view_w, ext_view_h;

// `out_colour()` as in PRESENT_SOURCE: the overlay is an SDR picture, made PQ on an HDR10 layer (hdr.h).
static NSString *const EXT_SOURCE = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#ifndef WINMAC_OUT_COLOUR\n"
    "#define out_colour(c) (c)\n"
    "#endif\n"
    "struct Vert { packed_float2 at; packed_float2 uv; uint rgba; };\n"
    "struct Out { float4 at [[position]]; float2 uv; float4 color; };\n"
    "vertex Out ext_vertex(uint i [[vertex_id]], device const Vert *verts [[buffer(0)]], constant float2 &inv [[buffer(1)]]) {\n"
    "    Vert v = verts[i];\n"
    "    Out o;\n"
    "    o.at = float4(v.at.x * inv.x * 2 - 1, 1 - v.at.y * inv.y * 2, 0, 1);\n"
    "    o.uv = v.uv;\n"
    "    o.color = unpack_unorm4x8_to_float(v.rgba);\n"
    "    return o;\n"
    "}\n"
    "fragment float4 ext_fragment(Out in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
    "    constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
    "    float4 c = in.color * tex.sample(s, in.uv);\n"
    "    return float4(out_colour(c.rgb), c.a);\n"
    "}\n";

static id<MTLRenderPipelineState> make_ext_pipeline(void)
{
    NSError *e = nil;
    id<MTLLibrary> library = hdr_on() ? hdr_library(EXT_SOURCE, 1, &e) : [device newLibraryWithSource:EXT_SOURCE options:nil error:&e];
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"ext_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"ext_fragment"];
    MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
    c.pixelFormat = hdr_present_format();
    c.blendingEnabled = YES;
    c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    c.sourceAlphaBlendFactor = MTLBlendFactorZero;
    c.destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> p = library ? [device newRenderPipelineStateWithDescriptor:d error:&e] : nil;
    if (!p) fprintf(stderr, "winmac_metal: plugin overlay pipeline failed: %s\n", e.localizedDescription.UTF8String ?: "?");
    return p;
}

// Whether every index of `c` is inside the list and names a vertex inside it.
static int ext_cmd_fits(const struct ext_cmd *c, const uint16_t *indices, u64 index_count, u64 vert_count)
{
    if (!c->count || c->base < 0 || (u64)c->first + c->count > index_count) return 0;
    uint16_t top = 0;
    for (uint32_t i = 0; i < c->count; i++) {
        uint16_t at = indices[c->first + i];
        if (at > top) top = at;
    }
    return (u64)c->base + top < vert_count;
}

static int ext_set_list(const struct ext_overlay_args *a)
{
    int drawn = a->cmd_count && a->verts && a->indices && a->cmds && a->view_w > 0 && a->view_h > 0;
    struct ext_cmd *cmds = NULL;
    uint32_t n = 0;
    id<MTLBuffer> old = nil;
    int ok = 1;
    if (drawn) {
        if (!device || a->vert_count > UINT32_MAX || a->index_count > UINT32_MAX || a->cmd_count > UINT32_MAX) return 0;
        const struct ext_cmd *in = (const void *)(uintptr_t)a->cmds;
        cmds = malloc((size_t)a->cmd_count * sizeof *cmds);
        if (!cmds) return 0;
        for (u64 i = 0; i < a->cmd_count; i++)
            if (ext_cmd_fits(&in[i], (const void *)(uintptr_t)a->indices, a->index_count, a->vert_count)) cmds[n++] = in[i];
    }
    os_unfair_lock_lock(&ext_lock);
    if (n) {
        size_t vb = (size_t)a->vert_count * sizeof(struct ext_vert), ib = (size_t)a->index_count * 2;
        const void *verts = (const void *)(uintptr_t)a->verts, *indices = (const void *)(uintptr_t)a->indices;
        float head[EXT_HEAD / 4] = { 1 / a->view_w, 1 / a->view_h };
        // Most frames send the same list again: its buffer stays.
        int same = ext_buf && ext_vert_bytes == vb && ext_index_bytes == ib && !memcmp(ext_buf.contents, head, EXT_HEAD) &&
                   !memcmp((char *)ext_buf.contents + EXT_HEAD, verts, vb) &&
                   !memcmp((char *)ext_buf.contents + EXT_HEAD + vb, indices, ib);
        if (!ext_pipeline) ext_pipeline = make_ext_pipeline();
        if (!same) {
            id<MTLBuffer> b = [device newBufferWithLength:EXT_HEAD + vb + ib options:MTLResourceStorageModeShared];
            if (b) {
                memcpy(b.contents, head, EXT_HEAD);
                memcpy((char *)b.contents + EXT_HEAD, verts, vb);
                memcpy((char *)b.contents + EXT_HEAD + vb, indices, ib);
                make_resident(b);
                old = ext_buf;
                ext_buf = b;
                ext_vert_bytes = vb;
                ext_index_bytes = ib;
            } else {
                n = 0;
                ok = 0;
            }
        }
        ext_view_w = a->view_w;
        ext_view_h = a->view_h;
    }
    free(ext_cmds);
    ext_cmds = cmds;
    ext_cmd_count = n;
    os_unfair_lock_unlock(&ext_lock);
    if (old) defer_unresident(old);
    return ok;
}

static NTSTATUS ext_overlay(void *p)
{
    struct ext_overlay_args *a = p;
    a->ok = 0;
    @autoreleasepool {
        if (a->op == 0) {
            if (!device || !a->pixels || !a->width || !a->height || a->width > EXT_TEXTURE_SIDE || a->height > EXT_TEXTURE_SIDE)
                return 0;
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:a->width height:a->height mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModeShared;
            id<MTLTexture> t = [device newTextureWithDescriptor:d];
            if (!t) return 0;
            [t replaceRegion:MTLRegionMake2D(0, 0, a->width, a->height) mipmapLevel:0
                   withBytes:(const void *)(uintptr_t)a->pixels bytesPerRow:a->width * 4];
            os_unfair_lock_lock(&ext_lock);
            for (u64 i = 0; i < EXT_TEXTURES && !a->ok; i++) {
                if (ext_tex[i]) continue;
                make_resident(t);
                ext_tex[i] = t;
                a->handle = i + 1;
                a->ok = 1;
            }
            os_unfair_lock_unlock(&ext_lock);
        } else if (a->op == 1 && a->handle >= 1 && a->handle <= EXT_TEXTURES) {
            os_unfair_lock_lock(&ext_lock);
            id<MTLTexture> t = ext_tex[a->handle - 1];
            ext_tex[a->handle - 1] = nil;
            os_unfair_lock_unlock(&ext_lock);
            if (t) defer_unresident(t);
            a->ok = t != nil;
        } else if (a->op == 2) {
            a->ok = ext_set_list(a);
#ifdef EXT_POINTER // the bridge's mouse look, left out where only the drawing is tested
        } else if (a->op == 3) {
            int wanted = a->handle != 0;
            dispatch_async(dispatch_get_main_queue(), ^{ ext_pointer_main(wanted); });
            a->ok = 1;
#endif
        }
    }
    return 0;
}

// `c`'s clip rectangle in the drawable's pixels, inside the picture; 0 when nothing of it is left.
static int ext_scissor(const struct ext_cmd *c, MTLViewport v, MTLScissorRect *out)
{
    double sx = v.width / ext_view_w, sy = v.height / ext_view_h;
    double x0 = fmax(0, floor(c->clip[0] * sx)), y0 = fmax(0, floor(c->clip[1] * sy));
    double x1 = fmin(v.width, ceil(c->clip[2] * sx)), y1 = fmin(v.height, ceil(c->clip[3] * sy));
    if (!(x1 > x0 && y1 > y0)) return 0;
    *out = (MTLScissorRect){ (NSUInteger)(v.originX + x0), (NSUInteger)(v.originY + y0), (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0) };
    return 1;
}

static void draw_ext_overlay(id<MTLRenderCommandEncoder> encoder, MTLViewport viewport)
{
    os_unfair_lock_lock(&ext_lock);
    if (ext_cmd_count && ext_pipeline) {
        [encoder setRenderPipelineState:ext_pipeline];
        [encoder setVertexBuffer:ext_buf offset:EXT_HEAD atIndex:0];
        [encoder setVertexBuffer:ext_buf offset:0 atIndex:1];
        for (uint32_t i = 0; i < ext_cmd_count; i++) {
            const struct ext_cmd *c = &ext_cmds[i];
            id<MTLTexture> t = c->texture >= 1 && c->texture <= EXT_TEXTURES ? ext_tex[c->texture - 1] : nil;
            MTLScissorRect clip;
            if (!t || !ext_scissor(c, viewport, &clip)) continue;
            [encoder setScissorRect:clip];
            [encoder setFragmentTexture:t atIndex:0];
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:c->count indexType:MTLIndexTypeUInt16
                               indexBuffer:ext_buf indexBufferOffset:EXT_HEAD + ext_vert_bytes + (size_t)c->first * 2
                             instanceCount:1 baseVertex:c->base baseInstance:0];
        }
    }
    os_unfair_lock_unlock(&ext_lock);
}

#if WINMAC_HAVE_MTL4
// The same on the Metal 4 queue, which keeps nothing alive itself: `retain` does until the present is done.
static void mtl4_draw_ext_overlay(
    id<MTL4RenderCommandEncoder> encoder, id<MTL4ArgumentTable> at_v, id<MTL4ArgumentTable> at_f,
    MTLViewport viewport, NSMutableArray *retain) API_AVAILABLE(macos(26.0))
{
    os_unfair_lock_lock(&ext_lock);
    if (ext_cmd_count && ext_pipeline) {
        [retain addObject:ext_buf];
        [encoder setRenderPipelineState:ext_pipeline];
        [at_v setAddress:ext_buf.gpuAddress + EXT_HEAD atIndex:0];
        [at_v setAddress:ext_buf.gpuAddress atIndex:1];
        for (uint32_t i = 0; i < ext_cmd_count; i++) {
            const struct ext_cmd *c = &ext_cmds[i];
            id<MTLTexture> t = c->texture >= 1 && c->texture <= EXT_TEXTURES ? ext_tex[c->texture - 1] : nil;
            MTLScissorRect clip;
            if (!t || !ext_scissor(c, viewport, &clip)) continue;
            [retain addObject:t];
            [encoder setScissorRect:clip];
            [at_f setTexture:t.gpuResourceID atIndex:0];
            [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:c->count indexType:MTLIndexTypeUInt16
                               indexBuffer:ext_buf.gpuAddress + EXT_HEAD + ext_vert_bytes + (size_t)c->first * 2
                         indexBufferLength:(size_t)c->count * 2
                             instanceCount:1 baseVertex:c->base baseInstance:0];
        }
    }
    os_unfair_lock_unlock(&ext_lock);
}
#endif
