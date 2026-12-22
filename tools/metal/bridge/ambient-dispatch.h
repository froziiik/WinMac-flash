// K_AMBIENT's thread sizes, the same on the Metal 3 and the Metal 4 command path. Included by
// tools/macos/metal-bridge.sh after ambient-source.h, whose passes these are.

// The threads per group of pass `pass` with pipeline `ap`; `groups`, which the stream counts for the plain sizes, is
// changed where a group takes more. `use_depth`: the shading pass that reads the depth the gather pass kept.
static MTLSize ambient_threads(u64 pass, id<MTLComputePipelineState> ap, bool use_depth, MTLSize *groups)
{
    static const MTLSize plain[8] = {
        {8, 4, 1}, {1, 1, 1}, {8, 4, 1}, {8, 2, 1}, {8, 8, 1}, {8, 8, 2}, {8, 8, 1}, {8, 8, 1}
    };
    MTLSize threads = plain[pass];
    if (pass == 1 && ambient_simd_mean) {
        // Exactly one SIMD group reduces all cells. Only lane zero updates history.
        threads.width = ap.threadExecutionWidth;
    } else if (use_depth && cached_raise_threads.width) {
        threads = cached_raise_threads;
        groups->width = (groups->width * 8 + threads.width - 1) / threads.width;
        groups->height = (groups->height * 8 + threads.height - 1) / threads.height;
    } else if (pass == 4 && ambient_large_groups) {
        // The stream counts 8x8 shading tiles. Combine 4x4 of them;
        // ambient_raise bounds-checks the last partial row and column.
        groups->width = (groups->width + 3) / 4;
        groups->height = (groups->height + 3) / 4;
        threads = MTLSizeMake(32, 32, 1);
    }
    return threads;
}
