// Included by tools/macos/metal-bridge.sh; used by its submit() and by mtl4-cmd-submit.h.

// K_CLEAR_RECT: ClearRenderTargetView of a rectangle of a target no compute clear can write (made without
// shader write, or of a format shaders cannot write, sRGB among them). One triangle over the scissor
// rectangle writes the colour: as floats, or as the integers the caller converted them to.
static const char *CLEAR_RECT_SOURCE =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct ClearRectOut { float4 position [[position]]; };\n"
    "vertex ClearRectOut clear_rect_v(uint i [[vertex_id]]) {\n"
    "    ClearRectOut o;\n"
    "    o.position = float4(float((i << 1) & 2u) * 2.0 - 1.0, float(i & 2u) * 2.0 - 1.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n"
    "fragment float4 clear_rect_f(constant float4 &c [[buffer(0)]]) { return c; }\n"
    "fragment uint4 clear_rect_u(constant uint4 &c [[buffer(0)]]) { return c; }\n"
    "fragment int4 clear_rect_i(constant int4 &c [[buffer(0)]]) { return c; }\n";

// The pipeline that clears a rectangle of a target of `format` with `samples` samples; nil (said once for
// each) where Metal makes none. Kept for the run: a title clears rectangles of few kinds of target.
static id<MTLRenderPipelineState> clear_rect_pipeline(MTLPixelFormat format, NSUInteger samples, u64 type)
{
    enum { CAP = 32 };
    static struct { MTLPixelFormat format; NSUInteger samples; u64 type; __strong id<MTLRenderPipelineState> state; } made[CAP];
    static int used;
    static id<MTLLibrary> library;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    if (type > 2) return nil;
    id<MTLRenderPipelineState> state = nil;
    os_unfair_lock_lock(&lock);
    int i = 0;
    while (i < used && !(made[i].format == format && made[i].samples == samples && made[i].type == type)) i++;
    if (i < used) {
        state = made[i].state;
    } else if (used < CAP) {
        NSError *e = nil;
        if (!library) library = [device newLibraryWithSource:[NSString stringWithUTF8String:CLEAR_RECT_SOURCE] options:nil error:&e];
        if (library) {
            static NSString *names[3] = { @"clear_rect_f", @"clear_rect_u", @"clear_rect_i" };
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [library newFunctionWithName:@"clear_rect_v"];
            d.fragmentFunction = [library newFunctionWithName:names[type]];
            d.colorAttachments[0].pixelFormat = format;
            d.rasterSampleCount = samples ? samples : 1;
            state = [device newRenderPipelineStateWithDescriptor:d error:&e];
        }
        if (!state)
            fprintf(stderr, "winmac_metal: no pipeline to clear a rectangle of format %lu, %lu samples, type %llu: %s\n",
                    (unsigned long)format, (unsigned long)samples, type, e.localizedDescription.UTF8String ?: "?");
        made[used].format = format; made[used].samples = samples; made[used].type = type; made[used].state = state;
        used++;
    }
    os_unfair_lock_unlock(&lock);
    return state;
}
