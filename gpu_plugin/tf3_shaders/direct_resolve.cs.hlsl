// TF3 direct resolve (2026-11-04): resolve copies straight from the host render target to guest
// memory, without dumping the render target into the EDRAM buffer first. Each variant gives the same
// bits as the SDK's dump shader (d3d12_render_target_cache.cpp, GetOrCreateDumpPipeline) followed by
// its copy shader (bytecode from the older Xenia resolve_*.cs.xesl, read from the disassembly):
// the host value is packed to the EDRAM bits exactly like the dump, then the copy shader's own steps.
//   XE_MODE 0 - "Fast 32bpp 1x/2xMSAA", color k_8_8_8_8 (0), k_2_10_10_10 (2, 10): bitwise copy.
//   XE_MODE 1 - the same copy for depth: kD24S8 (0), kD24FS8 (1) + stencil (t1).
//   XE_MODE 2 - "Full 64bpp" to k_16_16_16_16_FLOAT: color 0, 2, 10, 3, 12 (7e3) from a float view,
//               XE_UINT_SOURCE=1: 5 (k_16_16_16_16), 7 (k_16_16_16_16_FLOAT) from a uint view.
//               Single samples or the average of 2x MSAA samples 0 and 1.
// The CPU side (Tf3DirectResolve in d3d12_render_target_cache.cpp) picks a variant only for these.
// XE_MSAA=1: multisampled source. Compile: compile.ps1 (fxc, cs_5_1).

cbuffer XeDirectResolveConstants : register(b0) {
  uint xe_edram_info;            // draw_util::ResolveEdramInfo (format in bits 24-27)
  uint xe_coordinate_info;       // draw_util::ResolveCoordinateInfo (width_div_8 in bits 5-15)
  uint xe_dest_info;             // reg::RB_COPY_DEST_INFO
  uint xe_dest_coordinate_info;  // draw_util::ResolveCopyDestCoordinateInfo
  uint xe_dest_base;
  // Host render target pixel of resolve pixel (0, xe_dispatch_y), x | y << 16.
  uint xe_source_origin;
  // Host sample index of the (first) guest sample in bits 0-7, of guest sample 1 in bits 8-15;
  // bit 16: round float24 depth to the nearest even; bits 20-23: the render target's format (the dump
  // packs by it, the copy unpacks by the resolve's EDRAM format, they differ when the game aliases).
  uint xe_source_info;
  // First resolve pixel row of this dispatch (a resolve is split by tile rows when they belong to
  // different render targets).
  uint xe_dispatch_y;
  // tf3_resolve_textures: the host texture the result is sampled from, written like the SDK's
  // texture load shader would fill it from the guest memory written here. Bits 0-2: kind (0 = none,
  // 1 = k_8_8_8_8, 2 = k_2_10_10_10, 3 = k_16_16_16_16_FLOAT, 4 = k_24_8, 5 = k_24_8_FLOAT), bits 3-4:
  // the texture's endianness; bit 5: texture only (no guest memory write), bit 6: poison instead.
  uint xe_texture_info;
  uint xe_texture_size;  // width | height << 16
};

#if XE_MODE == 1
  #define XE_SOURCE_TYPE float
#elif XE_UINT_SOURCE
  #define XE_SOURCE_TYPE uint4
#else
  #define XE_SOURCE_TYPE float4
#endif
#if XE_MSAA
Texture2DMS<XE_SOURCE_TYPE> xe_source : register(t0);
Texture2DMS<uint2> xe_stencil : register(t1);
#else
Texture2D<XE_SOURCE_TYPE> xe_source : register(t0);
Texture2D<uint2> xe_stencil : register(t1);
#endif
RWBuffer<uint4> xe_dest : register(u0);
// View format: R8G8B8A8_UINT, R10G10B10A2_UINT, R16G16B16A16_UINT or R32_UINT by kind.
RWTexture2D<uint4> xe_texture : register(u1);

// Xenia texture_address.xesli (BSD license, Copyright 2022 Ben Vanik).
int XenosTextureTiledAddress2D(int2 p, uint pitch_macro_tiles, uint bytes_per_block_log2) {
  int outer_blocks = ((p.y >> 5) * int(pitch_macro_tiles) + (p.x >> 5)) << 6;
  int inner_blocks = (((p.y >> 1) & 0x7) << 3) | (p.x & 0x7);
  int outer_inner_bytes = (outer_blocks | inner_blocks) << bytes_per_block_log2;
  int bank = (p.y >> 4) & 0x1;
  int pipe = ((p.x >> 3) & 0x3) ^ (((p.y >> 3) & 0x1) << 1);
  return ((p.y & 1) << 4) | (pipe << 6) | (bank << 11) | (outer_inner_bytes & 0xF) |
         (((outer_inner_bytes >> 4) & 0x1) << 5) | (((outer_inner_bytes >> 5) & 0x7) << 8) |
         (outer_inner_bytes >> 8 << 12);
}

XE_SOURCE_TYPE XeLoad(int2 p, uint sample_index) {
#if XE_MSAA
  return xe_source.Load(p, sample_index);
#else
  return xe_source.Load(int3(p, 0));
#endif
}

uint XeLoadStencil(int2 p, uint sample_index) {
#if XE_MSAA
  return xe_stencil.Load(p, sample_index).y;
#else
  return xe_stencil.Load(int3(p, 0)).y;
#endif
}

uint XeEdramFormat() { return (xe_edram_info >> 24u) & 15u; }
uint XeSourceFormat() { return (xe_source_info >> 20u) & 15u; }

// DxbcShaderTranslator::PreClampedFloat32To7e3 (input already in [0, 31.875]).
uint XePreClampedFloat32To7e3(uint f32) {
  uint biased;
  if (f32 < 0x3E800000u) {
    biased = ((f32 & 0x7FFFFFu) | 0x800000u) >> min(125u - (f32 >> 23u), 24u);
  } else {
    biased = f32 + 0xC2000000u;
  }
  return ((biased + 0x7FFFu + ((biased >> 16u) & 1u)) >> 16u) & 0x3FFu;
}

#if XE_MODE != 1
// Dump packing of one color sample to the EDRAM bits (64bpp formats: two dwords).
uint2 XePackColor(XE_SOURCE_TYPE c, uint format) {
#if XE_UINT_SOURCE
  // k_16_16_16_16, k_16_16_16_16_FLOAT: the uint view already holds the bits.
  return uint2(c.x | (c.y << 16u), c.z | (c.w << 16u));
#else
  uint4 u;
  uint packed;
  if (format == 3u || format == 12u) {
    // k_2_10_10_10_FLOAT(_AS_16_16_16_16): UnclampedFloat32To7e3 for RGB, alpha like unorm.
    float3 rgb = min(max(c.rgb, 0.0f), 31.875f);
    packed = XePreClampedFloat32To7e3(asuint(rgb.r)) |
             (XePreClampedFloat32To7e3(asuint(rgb.g)) << 10u) |
             (XePreClampedFloat32To7e3(asuint(rgb.b)) << 20u) |
             (uint(mad(saturate(c.a), 3.0f, 0.5f)) << 30u);
  } else if (format == 2u || format == 10u) {
    u = uint4(mad(c, float4(1023.0f, 1023.0f, 1023.0f, 3.0f), 0.5f));
    packed = u.x | (u.y << 10u) | (u.z << 20u) | (u.w << 30u);
  } else {
    u = uint4(mad(c, 255.0f, 0.5f));
    packed = u.x | (u.y << 8u) | (u.z << 16u) | (u.w << 24u);
  }
  return uint2(packed, 0u);
#endif
}
#endif

uint4 XeEndianSwap32(uint4 v, uint endian) {
  // 8in16 or 8in32.
  if (endian == 1u || endian == 2u) {
    v = ((v & 0x00FF00FFu) << 8u) | ((v & 0xFF00FF00u) >> 8u);
  }
  // 8in32 or 16in32.
  if (endian == 2u || endian == 3u) {
    v = (v << 16u) | (v >> 16u);
  }
  return v;
}

uint2 XeDestOffset() {
  return ((uint2(xe_dest_coordinate_info, xe_dest_coordinate_info) >> uint2(20u, 24u)) & 15u) << 3u;
}

uint XeDestAddress(uint2 pixel, uint bytes_per_block_log2) {
  return uint(XenosTextureTiledAddress2D(int2(pixel + XeDestOffset()),
                                         xe_dest_coordinate_info & 1023u, bytes_per_block_log2)) +
         xe_dest_base;
}

uint XeTextureKind() { return xe_texture_info & 7u; }

bool XeTextureContains(uint2 texel) {
  return all(texel < uint2(xe_texture_size & 0xFFFFu, xe_texture_size >> 16u));
}

// Xenia pixel_formats.xesli XeFloat20e4To32 (texture_load_depth_float).
uint XeFloat20e4To32(uint f24) {
  uint mantissa = f24 & 0xFFFFFu;
  uint exponent = f24 >> 20u;
  bool is_denormalized = exponent == 0u;
  uint mantissa_lzcnt = 20u - firstbithigh(mantissa);
  exponent = is_denormalized ? (1u - mantissa_lzcnt) : exponent;
  mantissa = is_denormalized ? ((mantissa << mantissa_lzcnt) & 0xFFFFFu) : mantissa;
  return f24 != 0u ? (((exponent + 112u) << 23u) | (mantissa << 3u)) : 0u;
}

// Host texel of a 32bpp texture from the guest memory dword, like the SDK's load shaders
// (32bpb: endian swap; depth_unorm / depth_float: then the 24-bit depth to float32).
void XeStoreTexture32(uint2 texel, uint memory) {
  if (!XeTextureContains(texel)) {
    return;
  }
  uint v = XeEndianSwap32(uint4(memory, 0u, 0u, 0u), (xe_texture_info >> 3u) & 3u).x;
  uint kind = XeTextureKind();
  uint4 host;
  if (kind == 1u) {
    host = (v.xxxx >> uint4(0u, 8u, 16u, 24u)) & 255u;
  } else if (kind == 2u) {
    host = (v.xxxx >> uint4(0u, 10u, 20u, 30u)) & uint4(1023u, 1023u, 1023u, 3u);
  } else if (kind == 4u) {
    // XeUNorm24To32: exact (division by 2^24).
    uint n = v >> 8u;
    host = asuint(float(n + (n >> 23u)) * (1.0f / 16777216.0f)).xxxx;
  } else {
    host = XeFloat20e4To32(v >> 8u).xxxx;
  }
  xe_texture[texel] = host;
}

// 64bpp (k_16_16_16_16_FLOAT, 64bpb load: endian swap of each dword).
void XeStoreTexture64(uint2 texel, uint2 memory) {
  if (!XeTextureContains(texel)) {
    return;
  }
  uint2 v = XeEndianSwap32(uint4(memory, 0u, 0u), (xe_texture_info >> 3u) & 3u).xy;
  xe_texture[texel] = uint4(v.x & 0xFFFFu, v.x >> 16u, v.y & 0xFFFFu, v.y >> 16u);
}

#if XE_MODE == 2

// The copy shader's unpacking of the EDRAM bits.
float3 XeFloat7e3To32(uint3 f10) {
  f10 &= 0x3FFu;
  uint3 mantissa = f10 & 0x7Fu;
  uint3 exponent = f10 >> 7u;
  bool3 is_denormalized = exponent == 0u;
  uint3 mantissa_lzcnt = 7u - firstbithigh(mantissa);
  exponent = is_denormalized ? (1u - mantissa_lzcnt) : exponent;
  mantissa = is_denormalized ? ((mantissa << mantissa_lzcnt) & 0x7Fu) : mantissa;
  return asfloat(f10 == 0u ? 0u : (((exponent + 124u) << 23u) | (mantissa << 16u)));
}

float4 XeUnpackColor(uint2 p, uint format) {
  float4 c;
  if (format == 5u) {
    // k_16_16_16_16: the -32...32 EDRAM range (32/32767, clamped to -1).
    c = max(float4(int4(p.xxyy << uint4(16u, 0u, 16u, 0u)) >> 16) * asfloat(0x3A800100u), -1.0f);
  } else if (format == 7u) {
    c = f16tof32(uint4(p.x, p.x >> 16u, p.y, p.y >> 16u));
  } else if (format == 3u || format == 12u) {
    c = float4(XeFloat7e3To32(p.xxx >> uint3(0u, 10u, 20u)), float(p.x >> 30u) * (1.0f / 3.0f));
  } else if (format == 2u || format == 10u) {
    c = float4((p.xxxx >> uint4(0u, 10u, 20u, 30u)) & uint4(1023u, 1023u, 1023u, 3u)) *
        float4(1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 1023.0f, 1.0f / 3.0f);
  } else {
    c = float4((p.xxxx >> uint4(0u, 8u, 16u, 24u)) & 255u) * (1.0f / 255.0f);
  }
  return c;
}

float4 XeLoadPixel(int2 p, uint format, bool average, float exp_bias) {
  uint source_format = XeSourceFormat();
  float4 c =
      XeUnpackColor(XePackColor(XeLoad(p, xe_source_info & 0xFFu), source_format), format);
  if (average) {
    c += XeUnpackColor(
        XePackColor(XeLoad(p, (xe_source_info >> 8u) & 0xFFu), source_format), format);
  }
  c *= exp_bias;
  if (xe_dest_info & (1u << 24u)) {
    c = c.bgra;
  }
  return c;
}

uint2 XePackHalf4(float4 c) {
  uint4 h = f32tof16(c);
  return uint2(h.x | (h.y << 16u), h.z | (h.w << 16u));
}

uint4 XeEndianSwap64(uint4 v, uint endian) {
  if (endian == 4u) {
    v = v.yxwz;
    endian = 2u;
  }
  return XeEndianSwap32(v, endian);
}

// 1 thread = 4 pixels in a row, 8x8 threads = 32x8 pixels (the SDK's group size for this copy).
[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
  uint2 pixel = uint2(thread_id.x << 2u, xe_dispatch_y + thread_id.y);
  if (pixel.x >= (((xe_coordinate_info >> 5u) & 2047u) << 3u)) {
    return;
  }
  int2 source = int2(xe_source_origin & 0xFFFFu, xe_source_origin >> 16u) +
                int2(pixel.x, thread_id.y);
  uint format = XeEdramFormat();
  bool average = ((xe_dest_coordinate_info >> 28u) & 7u) >= 4u;
  float exp_bias = asfloat(uint(int(xe_dest_info << 10u) >> 26 << 23) + 0x3F800000u);
  if (average) {
    exp_bias *= 0.5f;
  }
  uint4 packed_01, packed_23;
  packed_01.xy = XePackHalf4(XeLoadPixel(source, format, average, exp_bias));
  packed_01.zw = XePackHalf4(XeLoadPixel(source + int2(1, 0), format, average, exp_bias));
  packed_23.xy = XePackHalf4(XeLoadPixel(source + int2(2, 0), format, average, exp_bias));
  packed_23.zw = XePackHalf4(XeLoadPixel(source + int2(3, 0), format, average, exp_bias));
  uint dest_index = XeDestAddress(pixel, 3u) >> 4u;
  uint endian = xe_dest_info & 7u;
  // 2 pixels = 16 bytes; X 2..3 of a micro tile is 32 bytes further (x is a multiple of 4 here).
  uint4 memory_01 = XeEndianSwap64(packed_01, endian);
  uint4 memory_23 = XeEndianSwap64(packed_23, endian);
  // Bit 5 of the texture info: texture-only resolve, guest memory is written back on demand
  // (write_back.cs.hlsl); with bit 6 a poison pattern is written instead (TF3_TEXONLY_POISON).
  if (!(xe_texture_info & 32u)) {
    xe_dest[dest_index] = memory_01;
    xe_dest[dest_index + 2u] = memory_23;
  } else if (xe_texture_info & 64u) {
    xe_dest[dest_index] = 0xF81FF81Fu.xxxx;
    xe_dest[dest_index + 2u] = 0xF81FF81Fu.xxxx;
  }
  if (XeTextureKind() != 0u) {
    uint2 texel = pixel + XeDestOffset();
    XeStoreTexture64(texel, memory_01.xy);
    XeStoreTexture64(texel + uint2(1u, 0u), memory_01.zw);
    XeStoreTexture64(texel + uint2(2u, 0u), memory_23.xy);
    XeStoreTexture64(texel + uint2(3u, 0u), memory_23.zw);
  }
}

#else  // XE_MODE 0 and 1

uint XeLoadPacked(int2 p) {
  uint sample_index = xe_source_info & 0xFFu;
#if XE_MODE == 1
  float depth = XeLoad(p, sample_index);
  uint depth24;
  if (XeSourceFormat() == 0u) {
    // kD24S8: round to the nearest even, like the dump.
    depth24 = uint(round(depth * 16777215.0f));
  } else {
    // kD24FS8: DxbcShaderTranslator::PreClampedDepthTo20e4, remapped from [0, 0.5).
    uint f32 = asuint(depth);
    uint biased;
    if (f32 < 0x38000000u) {
      biased = ((f32 & 0x7FFFFFu) | 0x800000u) >> min(112u - (f32 >> 23u), 24u);
    } else {
      biased = f32 + 0xC8800000u;
    }
    if (xe_source_info & (1u << 16u)) {
      biased += 3u + ((biased >> 3u) & 1u);
    }
    depth24 = (biased >> 3u) & 0xFFFFFFu;
  }
  return (depth24 << 8u) | (XeLoadStencil(p, sample_index) & 0xFFu);
#else
  return XePackColor(XeLoad(p, sample_index), XeSourceFormat()).x;
#endif
}

uint4 XeSwapRedBlue(uint4 v) {
#if XE_MODE == 0
  if (xe_dest_info & (1u << 24u)) {
    if (XeEdramFormat() != 0u) {
      v = (v & ~0x3FF003FFu) | ((v & 0x3FFu) << 20u) | ((v >> 20u) & 0x3FFu);
    } else {
      v = (v & ~0xFF00FFu) | ((v & 0xFFu) << 16u) | ((v >> 16u) & 0xFFu);
    }
  }
#endif
  return v;
}

// 1 thread = 8 pixels in a row, 8x8 threads = 64x8 pixels (the SDK's group size for this copy).
[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
  if (thread_id.x >= ((xe_coordinate_info >> 5u) & 2047u)) {
    return;
  }
  uint2 pixel = uint2(thread_id.x << 3u, xe_dispatch_y + thread_id.y);
  int2 source = int2(xe_source_origin & 0xFFFFu, xe_source_origin >> 16u) +
                int2(pixel.x, thread_id.y);
  uint4 pixels_0123, pixels_4567;
  pixels_0123.x = XeLoadPacked(source);
  pixels_0123.y = XeLoadPacked(source + int2(1, 0));
  pixels_0123.z = XeLoadPacked(source + int2(2, 0));
  pixels_0123.w = XeLoadPacked(source + int2(3, 0));
  pixels_4567.x = XeLoadPacked(source + int2(4, 0));
  pixels_4567.y = XeLoadPacked(source + int2(5, 0));
  pixels_4567.z = XeLoadPacked(source + int2(6, 0));
  pixels_4567.w = XeLoadPacked(source + int2(7, 0));
  uint dest_index = XeDestAddress(pixel, 2u) >> 4u;
  uint endian = xe_dest_info & 7u;
  // 4 pixels = 16 bytes; X 4..7 of a micro tile is 32 bytes further (x is a multiple of 8 here).
  uint4 memory_0123 = XeEndianSwap32(XeSwapRedBlue(pixels_0123), endian);
  uint4 memory_4567 = XeEndianSwap32(XeSwapRedBlue(pixels_4567), endian);
  // Bit 5 of the texture info: texture-only resolve, guest memory is written back on demand
  // (write_back.cs.hlsl); with bit 6 a poison pattern is written instead (TF3_TEXONLY_POISON).
  if (!(xe_texture_info & 32u)) {
    xe_dest[dest_index] = memory_0123;
    xe_dest[dest_index + 2u] = memory_4567;
  } else if (xe_texture_info & 64u) {
    xe_dest[dest_index] = 0xF81FF81Fu.xxxx;
    xe_dest[dest_index + 2u] = 0xF81FF81Fu.xxxx;
  }
  if (XeTextureKind() != 0u) {
    uint2 texel = pixel + XeDestOffset();
    XeStoreTexture32(texel, memory_0123.x);
    XeStoreTexture32(texel + uint2(1u, 0u), memory_0123.y);
    XeStoreTexture32(texel + uint2(2u, 0u), memory_0123.z);
    XeStoreTexture32(texel + uint2(3u, 0u), memory_0123.w);
    XeStoreTexture32(texel + uint2(4u, 0u), memory_4567.x);
    XeStoreTexture32(texel + uint2(5u, 0u), memory_4567.y);
    XeStoreTexture32(texel + uint2(6u, 0u), memory_4567.z);
    XeStoreTexture32(texel + uint2(7u, 0u), memory_4567.w);
  }
}

#endif
