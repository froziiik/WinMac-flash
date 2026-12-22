#!/bin/sh
# Runs the bridge's own present() at 2x, 3x and 4x frame generation (WINMAC_FG_MULTIPLIER) on the Metal 3 and, on
# macOS 26 or newer, the Metal 4 path, into a layer without a window. A bar moves 24 pixels a frame. Checks that each
# real frame takes as many drawables as the multiplier says, that every made frame of 3x and 4x has the bar where its
# time puts it, that a change of the multiplier while running works, and that the GPU reports no error. No game.
set -eu
root="$(cd "$(dirname "$0")/../../.." && pwd)"
tmp="$(mktemp -d "${TMPDIR:-/tmp}/winmac-fg-multi.XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
sh "$root/tools/macos/metal-bridge.sh" "$tmp/out" none >/dev/null
sed -n '/^#import <AppKit\/AppKit.h>/,/^OBJC$/p' "$root/tools/macos/metal-bridge.sh" | sed '$d' > "$tmp/check.m"
cat >> "$tmp/check.m" <<'OBJC'
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "fg-multi: line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static int taken;
@interface CountingLayer : CAMetalLayer
@end
@implementation CountingLayer
- (id<CAMetalDrawable>)nextDrawable { taken++; return [super nextDrawable]; }
@end

enum { W = 2560, H = 1440, IW = 1280, IH = 720, STEP = 24, FRAMES = 24, CUT = 9 };
static id<MTLTexture> frames[FRAMES];

// After warmup, jump the test bar by 20 steps to model a camera cut. The
// usual 24-pixel motion resumes from the first picture of the new shot.
static int center(int i)
{
    return 1000 + (i + (i >= CUT ? 20 : 0)) * STEP;
}

static id<MTLTexture> shared(MTLPixelFormat f, NSUInteger w, NSUInteger h, const void *px, NSUInteger row)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    CHECK(t);
    [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:row];
    make_resident(t);
    return t;
}

// The middle of the bar in a made frame.
static double bar(id<MTLTexture> t)
{
    CHECK(t);
    static id<MTLBuffer> b;
    if (!b) b = [device newBufferWithLength:W * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, H / 2, 0)
            sourceSize:MTLSizeMake(W, 1, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * 4];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const uint8_t *p = b.contents;
    double sum = 0, n = 0;
    for (int x = 0; x < W; x++) if (p[4 * x] > 128) { sum += x; n++; }
    CHECK(n > 40 && n < 90);
    return sum / n;
}

static int show(int i, _Atomic u64 *errors)
{
    pthread_mutex_lock(&submit_lock);
    fg_snap_w = IW; fg_snap_h = IH;
    fg_snap_mv_sx = fg_snap_mv_sy = 1.0f;
    fg_snap_dt = 1.0f / 30; fg_snap_fov = 60; fg_snap_depth_rev = 1; fg_snap_reset = i == CUT;
    pthread_mutex_unlock(&submit_lock);
    atomic_store(&fg_snap_valid, 1);
    struct present_args a = { .frame = i + 1, .texture = (u64)(uintptr_t)(__bridge void *)frames[i], .width = W, .height = H };
    int before = taken;
    present(&a);
    CHECK(a.ok && a.width && a.height);
    usleep(33000);
    CHECK(!atomic_load(errors));
    return taken - before;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        CHECK(argc == 3);
        int mult = atoi(argv[1]), metal4 = atoi(argv[2]);
        static _Atomic u64 done, errors, gpu;
        struct init_args ia = { .abi = ABI };
        ia.completion = (u64)(uintptr_t)&done; ia.errors = (u64)(uintptr_t)&errors; ia.gpu_ns = (u64)(uintptr_t)&gpu;
        init(&ia);
        CHECK(ia.ok);
        if (metal4 && !(mtl4_cmd_active() && mtl4_fx_enabled())) { puts("fg-multi: no Metal 4 here, skipped"); return 0; }
        CHECK(metal4 || !mtl4_cmd_active());
        CountingLayer *l = [CountingLayer layer];
        l.device = device; l.pixelFormat = MTLPixelFormatBGRA8Unorm;
        l.drawableSize = CGSizeMake(1280, 720); l.maximumDrawableCount = 3;
        layer = l;
        mfx_fg_init();
        CHECK(mfx_fg_enabled && fg_multiplier == mult);

        uint32_t *px = malloc(W * H * 4);
        for (int i = 0; i < FRAMES; i++) {
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
                px[y * W + x] = abs(x - center(i)) <= 32 ? 0xffffffffu : 0xff202020u;
            frames[i] = shared(MTLPixelFormatRGBA8Unorm, W, H, px, W * 4);
        }
        float *z = malloc(IW * IH * 4);
        _Float16 *mv = malloc(IW * IH * 4);
        for (int i = 0; i < IW * IH; i++) { z[i] = 0.01f; mv[2 * i] = -STEP / 2; mv[2 * i + 1] = 0; }
        fg_depth_r32f = shared(MTLPixelFormatR32Float, IW, IH, z, IW * 4);
        fg_motion_snap = shared(MTLPixelFormatRG16Float, IW, IH, mv, IW * 4);

        int full = 0;
        for (int i = 0; i < 16; i++) {
            int n = show(i, &errors);
            CHECK(n == 1 || n == mult);
            if (mult > 2 && i == CUT) CHECK(n == 1);
            if (mult > 2 && i == CUT + 1) CHECK(n == mult);
            if (n != mult || i < 4) continue;
            full++;
            if (mult == 2) continue;
            // Metal 3 makes them one after the other in one texture: the last is left. Metal 4 has one for each.
            for (int k = metal4 ? 1 : mult - 1; k < mult; k++) {
                id<MTLTexture> t = !metal4 || k == 1 ? fg_interp_out : fg_multi_tex[k - 2];
                double at = bar(t), want = center(i - 1) + (double)STEP * k / mult;
                if (fabs(at - want) > 2) {
                    fprintf(stderr, "fg-multi: %dx frame %d, made frame %d: bar at %.1f, not %.1f\n", mult, i, k, at, want);
                    return 1;
                }
            }
        }
        CHECK(full >= 8);
        // The settings menu changes it between two frames.
        for (int next = 2, i = 16; next <= 4; next++) {
            struct panel_args p = { .op = 2, .slot = 4, .value = next };
            panel(&p);
            CHECK(p.ok && p.value == (u64)next);
            int most = 0;
            for (int end = i + 2; i < end; i++) { int n = show(i, &errors); if (n > most) most = n; }
            CHECK(most == next);
            CHECK(next != 2 || !fg_multi_tex[0]);
        }
        usleep(200000);
        CHECK(!atomic_load(&errors));
        printf("fg-multi: %dx on Metal %d passed (%d of 12 frames in full)\n", mult, metal4 ? 4 : 3, full);
        fflush(stdout);
        _exit(0);
    }
}
OBJC
/usr/bin/clang -include "$tmp/out/winmac-family.h" -arch arm64 -mmacosx-version-min=15.0 -O1 -g -fobjc-arc -fvisibility=hidden \
    -Wall -Wno-unused-function -DWM_USB_AUDIO_TRIAL -framework IOKit \
    -iquote "$root/tools/metal/frame-replay" -iquote "$root/tools/metal/bridge" -I"$root/tools/metal/bridge" -I"$root" \
    "$root/tools/metal/bridge/dualsense.m" -x objective-c "$tmp/check.m" -framework CoreAudio -framework GameController \
    -framework CoreHaptics -framework Metal -framework MetalFX -framework QuartzCore -framework Foundation \
    -framework AppKit -o "$tmp/check"
for metal4 in 0 1; do
    for mult in 2 3 4; do
        if ! MTL_DEBUG_LAYER="${MTL_DEBUG_LAYER:-1}" WINMAC_METAL4_CMD=$metal4 WINMAC_METALFX_FG=1 WINMAC_FG_MULTIPLIER=$mult \
            "$tmp/check" "$mult" "$metal4" 2> "$tmp/log"; then
            tail -n 25 "$tmp/log" >&2
            echo "fg-multi: ${mult}x failed (WINMAC_METAL4_CMD=$metal4)" >&2
            exit 1
        fi
        # Which present made them: Metal 4 falls back to Metal 3 without a word otherwise.
        if [ "$mult" != 2 ] && ! grep -q "Projected ${mult}x Frame Generation active (Metal $((3 + metal4))," "$tmp/log" \
            && ! grep -q 'Metal 4 is unavailable' "$tmp/log"; then
            echo "fg-multi: ${mult}x did not run on Metal $((3 + metal4))" >&2
            exit 1
        fi
    done
done
