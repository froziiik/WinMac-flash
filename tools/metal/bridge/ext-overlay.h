// 30: generic external ImGui overlay host (mod-agnostic: VISE, trainers, Luau HUDs).
//   op 0: create RGBA8 texture (width, height, pixels -> handle)
//   op 1: destroy texture (handle)
//   op 2: submit ImGui draw list (vp_w, vp_h, verts, vtx_count, indices, idx_count, cmds, cmd_count)
#define EXT_MAX_TEX 512
struct ext_overlay_cmd {
    float clip_x, clip_y, clip_z, clip_w;
    u64 texture_id;
    uint32_t elem_count;
    uint32_t idx_offset;
    int32_t vtx_offset;
    uint32_t _pad;
};
struct ext_overlay_args {
    u64 op;
    u64 handle;
    u64 width;
    u64 height;
    u64 pixels;
    u64 verts;
    u64 vtx_count;
    u64 indices;
    u64 idx_count;
    u64 cmds;
    u64 cmd_count;
    u64 vp_bits; // low 32 = float vp_w, high 32 = float vp_h
    u64 ok;
};
static os_unfair_lock ext_lock = OS_UNFAIR_LOCK_INIT;
static id<MTLTexture> ext_tex[EXT_MAX_TEX];
static id<MTLBuffer> ext_vtx_buf[2], ext_idx_buf[2];
static unsigned ext_active_slot;
static struct ext_overlay_cmd *ext_cmds;
static uint32_t ext_cmd_count, ext_cmd_cap;
static float ext_vp_w, ext_vp_h;

static NTSTATUS ext_overlay(void *p)
{
    struct ext_overlay_args *a = p;
    a->ok = 0;
    @autoreleasepool {
        if (a->op == 0) {
            if (!device || !a->width || !a->height || !a->pixels) return 0;
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:a->width height:a->height mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead;
            d.storageMode = MTLStorageModeShared;
            id<MTLTexture> t = [device newTextureWithDescriptor:d];
            if (!t) return 0;
            [t replaceRegion:MTLRegionMake2D(0, 0, a->width, a->height) mipmapLevel:0
                   withBytes:(const void *)(uintptr_t)a->pixels bytesPerRow:a->width * 4];
            os_unfair_lock_lock(&ext_lock);
            u64 slot = 0;
            for (u64 i = 0; i < EXT_MAX_TEX; i++) {
                if (!ext_tex[i]) { ext_tex[i] = t; slot = i + 1; break; }
            }
            os_unfair_lock_unlock(&ext_lock);
            if (!slot) return 0;
            a->handle = slot;
            a->ok = 1;
        } else if (a->op == 1) {
            if (a->handle >= 1 && a->handle <= EXT_MAX_TEX) {
                os_unfair_lock_lock(&ext_lock);
                ext_tex[a->handle - 1] = nil;
                os_unfair_lock_unlock(&ext_lock);
                a->ok = 1;
            }
        } else if (a->op == 2) {
            os_unfair_lock_lock(&ext_lock);
            if (a->cmd_count == 0 || !a->verts || !a->indices || !a->cmds || !device) {
                ext_cmd_count = 0;
                os_unfair_lock_unlock(&ext_lock);
                a->ok = 1;
                return 0;
            }
            size_t vbytes = (size_t)a->vtx_count * 20;
            size_t ibytes = (size_t)a->idx_count * 2;
            unsigned slot = (ext_active_slot + 1u) & 1u;
            if (!ext_vtx_buf[slot] || ext_vtx_buf[slot].length < vbytes) {
                size_t alloc = vbytes < 65536 ? 65536 : vbytes;
                ext_vtx_buf[slot] = [device newBufferWithLength:alloc options:MTLResourceStorageModeShared];
            }
            if (!ext_idx_buf[slot] || ext_idx_buf[slot].length < ibytes) {
                size_t alloc = ibytes < 32768 ? 32768 : ibytes;
                ext_idx_buf[slot] = [device newBufferWithLength:alloc options:MTLResourceStorageModeShared];
            }
            if (!ext_vtx_buf[slot] || !ext_idx_buf[slot]) {
                ext_cmd_count = 0;
                os_unfair_lock_unlock(&ext_lock);
                return 0;
            }
            memcpy(ext_vtx_buf[slot].contents, (const void *)(uintptr_t)a->verts, vbytes);
            memcpy(ext_idx_buf[slot].contents, (const void *)(uintptr_t)a->indices, ibytes);
            if (a->cmd_count > ext_cmd_cap) {
                struct ext_overlay_cmd *nc = realloc(ext_cmds, (size_t)a->cmd_count * sizeof(*nc));
                if (!nc) { ext_cmd_count = 0; os_unfair_lock_unlock(&ext_lock); return 0; }
                ext_cmds = nc;
                ext_cmd_cap = (uint32_t)a->cmd_count;
            }
            memcpy(ext_cmds, (const void *)(uintptr_t)a->cmds, (size_t)a->cmd_count * sizeof(*ext_cmds));
            ext_cmd_count = (uint32_t)a->cmd_count;
            uint32_t wbits = (uint32_t)(a->vp_bits & 0xFFFFFFFFu);
            uint32_t hbits = (uint32_t)(a->vp_bits >> 32);
            memcpy(&ext_vp_w, &wbits, 4);
            memcpy(&ext_vp_h, &hbits, 4);
            ext_active_slot = slot;
            os_unfair_lock_unlock(&ext_lock);
            a->ok = 1;
        }
    }
    return 0;
}

static void draw_ext_overlay(id<MTLRenderCommandEncoder> encoder, MTLViewport viewport)
{
    if (!imgui_pipeline) return;
    os_unfair_lock_lock(&ext_lock);
    uint32_t count = ext_cmd_count;
    if (count == 0 || ext_vp_w <= 0.0f || ext_vp_h <= 0.0f) {
        os_unfair_lock_unlock(&ext_lock);
        return;
    }
    unsigned slot = ext_active_slot;
    id<MTLBuffer> vbuf = ext_vtx_buf[slot];
    id<MTLBuffer> ibuf = ext_idx_buf[slot];
    if (!vbuf || !ibuf) {
        os_unfair_lock_unlock(&ext_lock);
        return;
    }
    float inv_vp[2] = { 1.0f / ext_vp_w, 1.0f / ext_vp_h };
    float sx = (float)viewport.width / ext_vp_w;
    float sy = (float)viewport.height / ext_vp_h;
    NSUInteger vw = (NSUInteger)viewport.width, vh = (NSUInteger)viewport.height;
    [encoder setRenderPipelineState:imgui_pipeline];
    [encoder setVertexBuffer:vbuf offset:0 atIndex:0];
    [encoder setVertexBytes:inv_vp length:sizeof(inv_vp) atIndex:1];
    for (uint32_t i = 0; i < count; i++) {
        struct ext_overlay_cmd c = ext_cmds[i];
        if (c.elem_count == 0 || c.texture_id < 1 || c.texture_id > EXT_MAX_TEX) continue;
        id<MTLTexture> tex = ext_tex[c.texture_id - 1];
        if (!tex) continue;
        float x0 = c.clip_x * sx, y0 = c.clip_y * sy, x1 = c.clip_z * sx, y1 = c.clip_w * sy;
        if (x0 < 0.0f) x0 = 0.0f;
        if (y0 < 0.0f) y0 = 0.0f;
        if (x1 > (float)vw) x1 = (float)vw;
        if (y1 > (float)vh) y1 = (float)vh;
        if (x1 <= x0 || y1 <= y0) continue;
        MTLScissorRect sc = { (NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0) };
        [encoder setScissorRect:sc];
        [encoder setFragmentTexture:tex atIndex:0];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                            indexCount:c.elem_count
                             indexType:MTLIndexTypeUInt16
                           indexBuffer:ibuf
                     indexBufferOffset:(NSUInteger)c.idx_offset * 2u
                         instanceCount:1
                            baseVertex:c.vtx_offset
                          baseInstance:0];
    }
    MTLScissorRect full = { 0, 0, vw, vh };
    [encoder setScissorRect:full];
    os_unfair_lock_unlock(&ext_lock);
}
