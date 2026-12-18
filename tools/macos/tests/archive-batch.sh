#!/bin/sh
# Exercise sharded Metal 3 binary archive batching/retry, external_cache_path
# guard, and Metal 4 MTL4Compiler + 4-slot MTL4Archive serialization/reload.
set -eu
cd "$(dirname "$0")/../../.."
REPO="$PWD"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/winmac-archive-m3.XXXXXXXX")
tmp2=$(mktemp -d "${TMPDIR:-/tmp}/winmac-archive-m4.XXXXXXXX")
trap 'rm -rf "$tmp" "$tmp2"' EXIT

cat > "$tmp/check.m" <<'OBJC'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <assert.h>
#include <errno.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef unsigned long long u64;
static id<MTLDevice> device;
static int winmac_family(id<MTLDevice> d)
{
    (void)d;
    return 1009;
}

#include "mtl4-pipeline.h"

int main(int argc, char **argv)
{
    assert(argc >= 4);
    const char *mode = argv[1];
    const char *cache_dir = argv[2];
    const char *repo_dir = argv[3];

    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        assert(device != nil);

        NSString *inside = [@(repo_dir) stringByAppendingPathComponent:@"target/should-not-write"];
        assert(!external_cache_path(inside));
        NSString *wine_cache = [@(repo_dir) stringByAppendingPathComponent:@"target/wineprefix-play/drive_c/users/crossover/AppData/Local/winmac/cache/metal"];
        assert(external_cache_path(wine_cache));
        NSString *wine_other = [@(repo_dir) stringByAppendingPathComponent:@"target/wineprefix-play/not-drive-c"];
        assert(!external_cache_path(wine_other));
        assert(external_cache_path(@(cache_dir)));

        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@"kernel void basic() {}" options:nil error:&err];
        assert(lib != nil);

        if (strcmp(mode, "m3") == 0) {
            init_cache(cache_dir, YES);
            assert(mtl4_compiler_active == 0);
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            desc.computeFunction = [lib newFunctionWithName:@"basic"];
            archive_fail_next_save = 1;
            enqueue_archive_add(ARCHIVE_KIND_COMPUTE, ^(id<MTLBinaryArchive> a, NSString *p) {
                (void)p;
                [a addComputePipelineFunctionsWithDescriptor:desc error:nil];
            });
            enqueue_archive_add(ARCHIVE_KIND_COMPUTE, ^(id<MTLBinaryArchive> a, NSString *p) {
                (void)p;
                [a addComputePipelineFunctionsWithDescriptor:desc error:nil];
            });
            flush_all_archives();
            assert(atomic_load(&archive_saved) >= 1);
            assert(atomic_load(&archive_shards_written) >= 1);
            NSString *shard = archive_shard_path(ARCHIVE_KIND_COMPUTE, 0);
            assert(file_size_bytes(shard) > 0);
            return 0;
        }

        if (strcmp(mode, "m3_preserve") == 0) {
            init_cache(cache_dir, YES);
            const char *asked = getenv("WINMAC_METAL_MTL4_COMPILER");
            if (asked && !strcmp(asked, "0")) assert(mtl4_compiler_active == 0);
            // Apple families 9 and 10 move to Metal 4 where they can; families 7 and 8 keep the warm Metal 3 archive.
            else if (gpu_family >= 1009) assert(mtl4_compiler_active == mtl4_compiler_enabled());
            else assert(mtl4_compiler_active == 0);
            return 0;
        }

#if WINMAC_HAVE_MTL4
        if (@available(macOS 26.0, *)) {
            if (![device supportsFamily:(MTLGPUFamily)5002]) return 0;

            MTL4LibraryFunctionDescriptor *lf = [MTL4LibraryFunctionDescriptor new];
            lf.library = lib;
            lf.name = @"basic";
            MTL4ComputePipelineDescriptor *d4 = [MTL4ComputePipelineDescriptor new];
            d4.computeFunctionDescriptor = lf;

            if (strcmp(mode, "m4_write") == 0) {
                init_cache(cache_dir, YES);
                assert(mtl4_compiler_active == 1);
                assert(mtl4_slot_count == 4);
                int slot = mtl4_acquire_slot_rdlock(ARCHIVE_KIND_COMPUTE);
                id<MTL4Compiler> comp = mtl4_compilers[ARCHIVE_KIND_COMPUTE][slot];
                id<MTLComputePipelineState> pso = [comp newComputePipelineStateWithDescriptor:d4 compilerTaskOptions:nil error:&err];
                assert(pso != nil);
                atomic_fetch_add_explicit(&mtl4_slot_dirty[ARCHIVE_KIND_COMPUTE][slot], 1, memory_order_acq_rel);
                pthread_rwlock_unlock(&mtl4_slot_rwlock[ARCHIVE_KIND_COMPUTE][slot]);
                flush_all_archives();
                assert(atomic_load(&archive_shards_written) >= 1);
                return 0;
            }

            if (strcmp(mode, "m4_read") == 0) {
                init_cache(cache_dir, NO);
                assert(mtl4_compiler_active == 1);
                assert(atomic_load(&archive_shards_loaded) >= 1);
                id<MTLComputePipelineState> hit = mtl4_lookup_compute_archive(d4);
                assert(hit != nil);
                return 0;
            }
        }
#endif
    }
    return 0;
}
OBJC

clang -fobjc-arc -DWINMAC_HAVE_MTL4=1 -iquote tools/metal/bridge \
    -framework Foundation -framework Metal "$tmp/check.m" -o "$tmp/check"

WINMAC_METAL_MTL4_COMPILER=0 "$tmp/check" m3 "$tmp" "$REPO"
WINMAC_PREBUILD=1 WINMAC_PREWARM=auto "$tmp/check" m3_preserve "$tmp" "$REPO"
WINMAC_METAL_MTL4_COMPILER=0 WINMAC_PREBUILD=1 WINMAC_PREWARM=auto "$tmp/check" m3_preserve "$tmp" "$REPO"
WINMAC_PREBUILD=1 WINMAC_PREWARM=pipelines "$tmp/check" m4_write "$tmp" "$REPO"
WINMAC_PREBUILD=1 "$tmp/check" m4_write "$tmp2" "$REPO"
"$tmp/check" m4_read "$tmp2" "$REPO"
