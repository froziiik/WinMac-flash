// Included by tools/macos/metal-bridge.sh; used by its submit() and by mtl4-cmd-submit.h.

// WINMAC_METAL_RT_POSITIONS_MB: a bottom level's copy of its triangles' positions for the replacements that read the
// hit triangle's vertices (K_RT_POSITIONS; crates/winmac-gpu/src/metal/rt.rs, the positions' pool). The kernel is
// the HLSL pass TRIANGLES of a D3D12 builder in Metal shading language: a thread a triangle (the HLSL pass's
// threads step over them), 36 bytes each at `area` + 36 (`first` + t) of the copy: its three vertices' float3 in the
// order of its indices, after the geometry's 3x4 transform. A vertex is decoded as the build reads its format (here
// by MTLAttributeFormat, the number the build is given): UNORM n / (2^b - 1), SNORM max(n / (2^(b-1) - 1), -1), a
// two-component format's z 0. An index past the vertices reads the last vertex. Added here: the copy's header is
// written on the CPU by the caller, and a read past a source's `limit` words gives 0 (as rt_decode).
struct rt_positions_args { uint32_t triangles, first, area, format, stride, vertices, vbias, vlimit, index_size, ibias, ilimit, transform; };
static const char *const RT_POSITIONS_SOURCE =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "#pragma METAL fp contract(off)\n"
    "struct Args { uint triangles, first, area, format, stride, vertices, vbias, vlimit, index_size, ibias, ilimit, transform; };\n"
    "static inline uint vword(const device uint *vb, constant Args &a, uint byte) {\n"
    "    uint i = (a.vbias + byte) >> 2;\n"
    "    return i < a.vlimit ? vb[i] : 0u;\n"
    "}\n"
    "static inline uint half_at(const device uint *vb, constant Args &a, uint b) { return (vword(vb, a, b & ~3u) >> ((b & 2u) * 8u)) & 0xFFFFu; }\n"
    "static inline uint byte_at(const device uint *vb, constant Args &a, uint b) { return (vword(vb, a, b & ~3u) >> ((b & 3u) * 8u)) & 0xFFu; }\n"
    "static inline float hf(uint h) { return float(as_type<half>(ushort(h))); }\n"
    "static inline float unorm16(uint h) { return float(h) / 65535.0f; }\n"
    "static inline float snorm16(uint h) { return max(float(int(h << 16) >> 16) / 32767.0f, -1.0f); }\n"
    "static inline float unorm8(uint b) { return float(b) / 255.0f; }\n"
    "static inline float snorm8(uint b) { return max(float(int(b << 24) >> 24) / 127.0f, -1.0f); }\n"
    "static float3 vertex_at(const device uint *vb, constant Args &a, uint v) {\n"
    "    uint b = a.stride * min(v, a.vertices - 1u);\n"
    "    switch (a.format) {\n"
    "    case 30u: return float3(as_type<float>(vword(vb, a, b)), as_type<float>(vword(vb, a, b + 4u)), as_type<float>(vword(vb, a, b + 8u)));\n"
    "    case 27u: return float3(hf(half_at(vb, a, b)), hf(half_at(vb, a, b + 2u)), hf(half_at(vb, a, b + 4u)));\n"
    "    case 25u: return float3(hf(half_at(vb, a, b)), hf(half_at(vb, a, b + 2u)), 0.0f);\n"
    "    case 24u: return float3(snorm16(half_at(vb, a, b)), snorm16(half_at(vb, a, b + 2u)), snorm16(half_at(vb, a, b + 4u)));\n"
    "    case 22u: return float3(snorm16(half_at(vb, a, b)), snorm16(half_at(vb, a, b + 2u)), 0.0f);\n"
    "    case 21u: return float3(unorm16(half_at(vb, a, b)), unorm16(half_at(vb, a, b + 2u)), unorm16(half_at(vb, a, b + 4u)));\n"
    "    case 19u: return float3(unorm16(half_at(vb, a, b)), unorm16(half_at(vb, a, b + 2u)), 0.0f);\n"
    "    case 41u: { uint w = vword(vb, a, b); return float3(float(w & 0x3FFu), float((w >> 10) & 0x3FFu), float((w >> 20) & 0x3FFu)) / 1023.0f; }\n"
    "    case 9u: return float3(unorm8(byte_at(vb, a, b)), unorm8(byte_at(vb, a, b + 1u)), unorm8(byte_at(vb, a, b + 2u)));\n"
    "    case 12u: return float3(snorm8(byte_at(vb, a, b)), snorm8(byte_at(vb, a, b + 1u)), snorm8(byte_at(vb, a, b + 2u)));\n"
    "    case 7u: return float3(unorm8(byte_at(vb, a, b)), unorm8(byte_at(vb, a, b + 1u)), 0.0f);\n"
    "    case 10u: return float3(snorm8(byte_at(vb, a, b)), snorm8(byte_at(vb, a, b + 1u)), 0.0f);\n"
    "    }\n"
    "    return float3(0.0f);\n"
    "}\n"
    "static uint index_of(const device uint *ib, constant Args &a, uint k) {\n"
    "    if (a.index_size == 0u) return k;\n"
    "    uint b = a.ibias + a.index_size * k, i = b >> 2;\n"
    "    uint w = i < a.ilimit ? ib[i] : 0u;\n"
    "    return a.index_size == 2u ? (w >> ((b & 2u) * 8u)) & 0xFFFFu : w;\n"
    "}\n"
    "kernel void rt_positions(const device uint *vb [[buffer(0)]], const device uint *ib [[buffer(1)]], const device float *tf [[buffer(2)]],\n"
    "                         device uint *out [[buffer(3)]], constant Args &a [[buffer(4)]], device atomic_uint *diag [[buffer(5)]],\n"
    "                         uint t [[thread_position_in_grid]]) {\n"
    "    if (t >= a.triangles) return;\n"
    "    uint at = (a.area + 36u * (a.first + t)) >> 2;\n"
    "    for (uint c = 0u; c < 3u; c++) {\n"
    "        float3 p = vertex_at(vb, a, index_of(ib, a, 3u * t + c));\n"
    "        if (a.transform != 0u) {\n"
    "            float3 q;\n"
    "            q.x = dot(float3(tf[0], tf[1], tf[2]), p) + tf[3];\n"
    "            q.y = dot(float3(tf[4], tf[5], tf[6]), p) + tf[7];\n"
    "            q.z = dot(float3(tf[8], tf[9], tf[10]), p) + tf[11];\n"
    "            p = q;\n"
    "        }\n"
    "        if (any(isinf(p)) || any(abs(p) > 100000.0f)) {\n"
    "            atomic_fetch_add_explicit(&diag[5], 1u, memory_order_relaxed);\n"
    "        }\n"
    "        out[at + 3u * c] = as_type<uint>(p.x);\n"
    "        out[at + 3u * c + 1u] = as_type<uint>(p.y);\n"
    "        out[at + 3u * c + 2u] = as_type<uint>(p.z);\n"
    "    }\n"
    "}\n";

static id<MTLComputePipelineState> rt_positions_pipeline(void)
{
    static id<MTLComputePipelineState> made;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *e = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.mathMode = MTLMathModeSafe;
        id<MTLLibrary> l = [device newLibraryWithSource:[NSString stringWithUTF8String:RT_POSITIONS_SOURCE] options:opts error:&e];
        id<MTLFunction> f = [l newFunctionWithName:@"rt_positions"];
        made = f ? [device newComputePipelineStateWithFunction:f error:&e] : nil;
        if (!made) fprintf(stderr, "winmac_metal: the triangles' positions pipeline failed: %s\n", e.localizedDescription.UTF8String ?: "?");
    });
    return made;
}
