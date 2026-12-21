#!/bin/sh
# Draws a plugin's overlay (tools/metal/bridge/ext-overlay.h) into an offscreen texture on the Metal 3 and, on
# macOS 26 or newer, the Metal 4 queue, and reads the pixels back: placement inside a letterboxed picture, clipping,
# blending, lists that point outside themselves, textures given up, and white on an HDR10 target. No window, no game.
set -eu
root="$(cd "$(dirname "$0")/../../.." && pwd)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/winmac-ext-overlay.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT

# The HDR10 colour conversion as the bridge has it, without its questions to the screens.
sed -n '/^static MTLPixelFormat hdr_present_format(/,/^}/p; /^static NSString \*const OUT_COLOUR_SOURCE/,/;$/p; /^static id<MTLLibrary> hdr_library(/,/^}/p' \
    "$root/tools/metal/bridge/hdr.h" > "$tmp/hdr-part.h"
grep -q hdr_library "$tmp/hdr-part.h"

cat > "$tmp/check.m" <<'OBJC'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <os/lock.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
#define WINMAC_HAVE_MTL4 1
#else
#define WINMAC_HAVE_MTL4 0
#endif
typedef uint64_t u64;
typedef uint32_t NTSTATUS;
static id<MTLDevice> device;
static id<MTLResidencySet> residency;
static int given_up;
static void make_resident(id<MTLAllocation> a) { [residency addAllocation:a]; }
// The bridge does this once the presents under way are done; here none is when it is called.
static void defer_unresident(id<MTLAllocation> a) { [residency removeAllocation:a]; given_up++; }
static int hdr;
static int hdr_on(void) { return hdr; }
static float hdr_paper_white(void) { return 203; }
#include "hdr-part.h"
#include "ext-overlay.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ext-overlay: line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
enum { W = 200, H = 120 };
static id<MTLTexture> target;
static uint8_t px[H][W][4];

static void near(int x, int y, int r, int g, int b, int line)
{
    uint8_t *p = px[y][x]; // BGRA
    if (abs(p[2] - r) > 1 || abs(p[1] - g) > 1 || abs(p[0] - b) > 1) {
        fprintf(stderr, "ext-overlay: line %d: pixel %d,%d is %d,%d,%d, not %d,%d,%d\n", line, x, y, p[2], p[1], p[0], r, g, b);
        exit(1);
    }
}
#define PIXEL(x, y, r, g, b) near(x, y, r, g, b, __LINE__)

static void draw(int mtl4, MTLViewport v)
{
    MTLClearColor blue = MTLClearColorMake(0, 0, 1, 1);
    if (!mtl4) {
        id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
        d.colorAttachments[0].texture = target;
        d.colorAttachments[0].loadAction = MTLLoadActionClear;
        d.colorAttachments[0].clearColor = blue;
        d.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
        [e setViewport:v];
        draw_ext_overlay(e, v);
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
    }
#if WINMAC_HAVE_MTL4
    else if (@available(macOS 26.0, *)) {
        id<MTL4CommandQueue> q = [device newMTL4CommandQueue];
        id<MTL4CommandAllocator> alloc = [device newCommandAllocator];
        id<MTL4CommandBuffer> cb = [device newCommandBuffer];
        MTL4ArgumentTableDescriptor *td = [MTL4ArgumentTableDescriptor new];
        td.maxBufferBindCount = 2; // as the bridge's present tables
        td.maxTextureBindCount = 1;
        id<MTL4ArgumentTable> at_v = [device newArgumentTableWithDescriptor:td error:nil];
        id<MTL4ArgumentTable> at_f = [device newArgumentTableWithDescriptor:td error:nil];
        CHECK(q && alloc && cb && at_v && at_f);
        [residency commit];
        [q addResidencySet:residency];
        MTL4RenderPassDescriptor *d = [MTL4RenderPassDescriptor new];
        d.colorAttachments[0].texture = target;
        d.colorAttachments[0].loadAction = MTLLoadActionClear;
        d.colorAttachments[0].clearColor = blue;
        d.colorAttachments[0].storeAction = MTLStoreActionStore;
        [cb beginCommandBufferWithAllocator:alloc];
        id<MTL4RenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
        [e setViewport:v];
        [e setArgumentTable:at_v atStages:MTLRenderStageVertex];
        [e setArgumentTable:at_f atStages:MTLRenderStageFragment];
        NSMutableArray *retain = [NSMutableArray new];
        mtl4_draw_ext_overlay(e, at_v, at_f, v, retain);
        [e endEncoding];
        [cb endCommandBuffer];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSError *error = nil;
        MTL4CommitOptions *o = [MTL4CommitOptions new];
        [o addFeedbackHandler:^(id<MTL4CommitFeedback> f) { error = f.error; dispatch_semaphore_signal(done); }];
        [q commit:&cb count:1 options:o];
        CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)));
        CHECK(!error);
    }
#endif
    [target getBytes:px bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
}

static u64 texture(uint32_t rgba)
{
    struct ext_overlay_args a = { .op = 0, .width = 1, .height = 1, .pixels = (u64)(uintptr_t)&rgba };
    ext_overlay(&a);
    CHECK(a.ok && a.handle);
    return a.handle;
}

static u64 submit(struct ext_vert *v, u64 nv, uint16_t *i, u64 ni, struct ext_cmd *c, u64 nc)
{
    struct ext_overlay_args a = { .op = 2, .verts = (u64)(uintptr_t)v, .vert_count = nv, .indices = (u64)(uintptr_t)i,
        .index_count = ni, .cmds = (u64)(uintptr_t)c, .cmd_count = nc, .view_w = 100, .view_h = 50 };
    ext_overlay(&a);
    return a.ok;
}

static void run(int mtl4)
{
    // A 100x50 picture shown as 200x100, ten rows down in the target.
    MTLViewport v = { 0, 10, 200, 100, 0, 1 };
    u64 red = texture(0xFF0000FF), half = texture(0x8000FF00);
    // Two quads, the second through `base`: all of the picture, clipped by its command.
    struct ext_vert vert[8];
    for (int q = 0; q < 2; q++)
        for (int k = 0; k < 4; k++)
            vert[q * 4 + k] = (struct ext_vert){ k & 1 ? 100 : 0, k & 2 ? 50 : 0, 0.5f, 0.5f, 0xFFFFFFFF };
    uint16_t index[] = { 0, 1, 2, 2, 1, 3 };
    struct ext_cmd cmd[] = {
        { { 0, 0, 20, 10 }, red, 6, 0, 0, 0 },
        { { 50, 25, 999, 999 }, half, 6, 0, 4, 0 },
        { { 30, 0, 40, 10 }, red, 6, 3, 0, 0 },   // indices past the end
        { { 30, 0, 40, 10 }, red, 6, 0, 5, 0 },   // vertices past the end
        { { 30, 0, 40, 10 }, red, 6, 0, -1, 0 },
        { { 30, 0, 40, 10 }, 400, 6, 0, 0, 0 },   // no such texture
        { { 40, 10, 30, 0 }, red, 6, 0, 0, 0 },   // nothing left of the clip rectangle
    };
    CHECK(submit(vert, 8, index, 6, cmd, 7));
    CHECK(ext_cmd_count == 4);
    draw(mtl4, v);
    PIXEL(1, 9, 0, 0, 255);      // above the picture
    PIXEL(1, 11, 255, 0, 0);
    PIXEL(39, 29, 255, 0, 0);
    PIXEL(41, 29, 0, 0, 255);    // right of and below the first clip rectangle
    PIXEL(39, 31, 0, 0, 255);
    PIXEL(70, 20, 0, 0, 255);    // where the commands left out would be
    PIXEL(150, 80, 0, 128, 127); // half green over blue
    PIXEL(199, 109, 0, 128, 127);
    PIXEL(199, 111, 0, 0, 255);  // below the picture

    // The same list keeps its buffer; a changed one takes another and gives the first up.
    id<MTLBuffer> was = ext_buf;
    int before = given_up;
    CHECK(submit(vert, 8, index, 6, cmd, 7) && ext_buf == was && given_up == before);
    vert[0].rgba = 0xFF000000;
    CHECK(submit(vert, 8, index, 6, cmd, 7) && ext_buf != was && given_up == before + 1);

    // A texture given up is not drawn, though the list still names it.
    struct ext_overlay_args gone = { .op = 1, .handle = red };
    ext_overlay(&gone);
    CHECK(gone.ok && given_up == before + 2);
    ext_overlay(&gone);
    CHECK(!gone.ok);
    draw(mtl4, v);
    PIXEL(1, 11, 0, 0, 255);
    PIXEL(150, 80, 0, 128, 127);

    CHECK(submit(NULL, 0, NULL, 0, NULL, 0));
    draw(mtl4, v);
    PIXEL(150, 80, 0, 0, 255);
    gone.handle = half;
    ext_overlay(&gone);
}

// White at 203 nits is 0.5807 in PQ, in every channel.
static void run_hdr(int mtl4)
{
    u64 white = texture(0xFFFFFFFF);
    struct ext_vert v[] = { { 0, 0, 0, 0, 0xFFFFFFFF }, { 200, 0, 0, 0, 0xFFFFFFFF }, { 0, 100, 0, 0, 0xFFFFFFFF } };
    uint16_t index[] = { 0, 1, 2 };
    struct ext_cmd cmd = { { 0, 0, 100, 50 }, white, 3, 0, 0, 0 };
    CHECK(submit(v, 3, index, 3, &cmd, 1));
    draw(mtl4, (MTLViewport){ 0, 0, W, H, 0, 1 });
    uint32_t p;
    memcpy(&p, px[2][2], 4);
    for (int c = 0; c < 3; c++) CHECK(abs((int)(p >> (c * 10) & 1023) - 594) <= 2);
}

int main(void)
{
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        if (!device) { puts("ext-overlay: no Metal device, skipped"); return 0; }
        residency = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:nil];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        target = [device newTextureWithDescriptor:d];
        make_resident(target);
        d.pixelFormat = MTLPixelFormatBGR10A2Unorm;
        id<MTLTexture> target10 = [device newTextureWithDescriptor:d], target8 = target;
        make_resident(target10);
        struct ext_overlay_args big = { .op = 0, .width = EXT_TEXTURE_SIDE + 1, .height = 1, .pixels = 1 };
        ext_overlay(&big);
        CHECK(!big.ok);
        run(0);
        puts("ext-overlay: Metal 3 passed");
        // As a start with WINMAC_HDR=1, which is decided once: a pipeline of its own.
        hdr = 1; ext_pipeline = nil; target = target10;
        run_hdr(0);
        puts("ext-overlay: HDR10 passed");
#if WINMAC_HAVE_MTL4
        if (@available(macOS 26.0, *)) {
            if ([device supportsFamily:MTLGPUFamilyMetal4]) {
                run_hdr(1);
                hdr = 0; ext_pipeline = nil; target = target8;
                run(1);
                puts("ext-overlay: Metal 4 passed, HDR10 too");
            }
        }
#endif
    }
    return 0;
}
OBJC
/usr/bin/clang -mmacosx-version-min=15.0 -fobjc-arc -Wall -Wextra -Werror -Wno-unused-function -Wno-missing-field-initializers \
    -Werror=unguarded-availability-new -iquote "$tmp" -iquote "$root/tools/metal/bridge" "$tmp/check.m" -framework Metal -framework Foundation -o "$tmp/check"
MTL_DEBUG_LAYER=1 "$tmp/check"
