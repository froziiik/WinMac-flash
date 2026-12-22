// Times one translated program with its guarded work in every lane (plain) and behind a branch (guarded), and
// compares what the two store. Reuses the bindings of f16_rne.m.
#define MSC_PROBE_NO_MAIN
#include "f16_rne.m"
static int by_time(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}
int main(int argc, char **argv) {
  @autoreleasepool {
    require(argc == 3, "usage: guard plain.dxil guarded.dxil");
    load_msc();
    dev = MTLCreateSystemDefaultDevice();
    queue = [dev newCommandQueue];
    id<MTLComputePipelineState> ps[] = {program(argv[1]), program(argv[2])};
    enum { THREADS = 1 << 18, RUNS = 31, PASSES = 16 };
    uint32_t size = THREADS * 16;
    id<MTLBuffer> x = buf(size), out[2] = {buf(size), buf(size)}, heap[2] = {buf(48), buf(48)}, dummy = buf(256);
    for (int j = 0; j < 2; j++) {
      Entry tab[] = {raw_entry(x, 0, size), raw_entry(out[j], 0, size)};
      memcpy(heap[j].contents, tab, sizeof tab);
    }
    printf("%s\nrun of lanes, %% that need the work: plain ms, guarded ms (medians of %d)\n", dev.name.UTF8String, RUNS);
    int widths[] = {256, 4}, shares[] = {0, 25, 50, 100};
    for (int w = 0; w < 2; w++)
      for (int s = 0; s < 4; s++) {
        uint32_t *in = x.contents;
        float *f = x.contents;
        for (uint32_t i = 0; i < THREADS; i++) {
          uint32_t h = (i / widths[w]) * 2654435761u;
          h ^= h >> 15;
          in[4 * i] = 0x3f000000 + (i & 0xffff);
          f[4 * i + 1] = 0.25f + (i % 97) / 400.f;
          f[4 * i + 2] = 0.5f - (i % 89) / 400.f;
          // The work runs where word 0 is above word 3.
          in[4 * i + 3] = (h % 100) < (uint32_t)shares[s] ? 0x3e000000 : 0x3f800000;
        }
        double t[2][RUNS];
        for (int r = 0; r < RUNS; r++)
          for (int k = 0; k < 2; k++) {
            int j = (r + k) & 1;
            uint32_t zero[8] = {};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:ps[j]];
            [e setBuffer:heap[j] offset:0 atIndex:0];
            [e setBuffer:dummy offset:0 atIndex:1];
            [e setBytes:zero length:32 atIndex:2];
            [e useResource:x usage:MTLResourceUsageRead];
            [e useResource:out[j] usage:MTLResourceUsageWrite];
            for (int p = 0; p < PASSES; p++)
              [e dispatchThreadgroups:MTLSizeMake(THREADS / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            require(!cb.error, "GPU error");
            t[j][r] = (cb.GPUEndTime - cb.GPUStartTime) * 1000;
          }
        for (int j = 0; j < 2; j++) qsort(t[j], RUNS, sizeof(double), by_time);
        require(!memcmp(out[0].contents, out[1].contents, size), "The two forms store different values");
        uint32_t *o = out[0].contents, changed = 0;
        for (uint32_t i = 0; i < THREADS; i++) changed += o[4 * i] != in[4 * i];
        printf("%4d %4d%% (%3u%% ran): %6.2f %6.2f\n", widths[w], shares[s], changed / (THREADS / 100), t[0][RUNS / 2], t[1][RUNS / 2]);
      }
    puts("same values stored");
  }
}
