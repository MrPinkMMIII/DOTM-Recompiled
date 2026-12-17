// TF3 texture-only resolves (2026-11-06): a direct resolve that also writes the sampled host texture
// may skip writing guest memory; before anything reads that memory (texture loads, vertex/index
// fetch, CPU uploads), this shader writes the texels back from the texture. It is the exact inverse
// of XeStoreTexture32/64 in direct_resolve.cs.hlsl - kinds 1-3 hold the memory bits losslessly
// (depth kinds 4/5 do not, so their resolves always write memory).
// Exclusions: later resolves of other formats/textures that overwrote parts of the record (up to 4).
// A dword inside one of their rectangles is newer data and is not written back. Dwords are written
// one by one (R32 UAV), so a 64bpp texel half-covered by a 32bpp exclusion keeps the newer half.
// Compile: compile.ps1 (fxc, cs_5_1).

cbuffer XeWriteBackConstants : register(b0) {
  uint xe_wb_dest_base;  // bytes in the shared memory (the resolve's dest base)
  uint xe_wb_pitch;      // pitch in 32-texel macro tiles (ResolveCopyDestCoordinateInfo)
  uint xe_wb_origin;     // first texel, x | y << 16
  uint xe_wb_size;       // width | height << 16
  // kind (1 = k_8_8_8_8, 2 = k_2_10_10_10, 3 = k_16_16_16_16_FLOAT) | texture endian << 3 |
  // exclusion count << 5
  uint xe_wb_info;
  uint xe_wb_padding_0;  // scalars, so the array starts at dword 8 (a uint3 would move it)
  uint xe_wb_padding_1;
  uint xe_wb_padding_2;
  // Per exclusion: dest base, pitch | bytes per texel log2 << 16, origin x | y << 16, size w | h << 16.
  uint4 xe_wb_exclusions[4];
};

Texture2D<uint4> xe_wb_texture : register(t0);
RWBuffer<uint> xe_wb_dest : register(u0);

// Xenia texture_address.xesli (BSD license, Copyright 2022 Ben Vanik), as in direct_resolve.cs.hlsl.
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

// The inverse for 4 (log2 2) and 8 (log2 3) bytes per texel: the texel holding byte offset `rel`.
// From the address bits above - 4 bytes: 2-3 x0-1, 4 y0, 5 x2, 6-7 pipe, 8-10 y1-3, 11 y4 (bank),
// 12+ macro tile; 8 bytes: 3 x0, 4 y0, 5 x1, 6-7 pipe, 8 x2, 9-10 y1-2, 11 y4, 12 y3, 13+ macro tile;
// pipe = x3-4 ^ (y3 << 1).
uint2 XenosTextureUntile2D(uint rel, uint pitch_macro_tiles, uint bytes_per_block_log2) {
  uint x, y, macro;
  if (bytes_per_block_log2 == 3u) {
    y = ((rel >> 4u) & 1u) | (((rel >> 9u) & 3u) << 1u) | (((rel >> 12u) & 1u) << 3u) |
        (((rel >> 11u) & 1u) << 4u);
    x = ((rel >> 3u) & 1u) | (((rel >> 5u) & 1u) << 1u) | (((rel >> 8u) & 1u) << 2u);
    macro = rel >> 13u;
  } else {
    y = ((rel >> 4u) & 1u) | (((rel >> 8u) & 7u) << 1u) | (((rel >> 11u) & 1u) << 4u);
    x = ((rel >> 2u) & 3u) | (((rel >> 5u) & 1u) << 2u);
    macro = rel >> 12u;
  }
  x |= (((rel >> 6u) & 3u) ^ (((y >> 3u) & 1u) << 1u)) << 3u;
  return uint2((macro % pitch_macro_tiles) * 32u + x, (macro / pitch_macro_tiles) * 32u + y);
}

// Whether a later resolve (an exclusion) wrote the dword at this byte address.
bool XeExcluded(uint address) {
  uint count = (xe_wb_info >> 5u) & 7u;
  for (uint i = 0u; i < count; ++i) {
    uint4 e = xe_wb_exclusions[i];
    if (address < e.x) {
      continue;
    }
    uint pitch = e.y & 0xFFFFu;
    uint bpp_log2 = e.y >> 16u;
    uint2 p = XenosTextureUntile2D((address - e.x) & ~((1u << bpp_log2) - 1u), pitch, bpp_log2);
    uint2 origin = uint2(e.z & 0xFFFFu, e.z >> 16u);
    uint2 size = uint2(e.w & 0xFFFFu, e.w >> 16u);
    if (all(p >= origin) && all(p < origin + size)) {
      return true;
    }
  }
  return false;
}

// Same as in direct_resolve.cs.hlsl; each mode is its own inverse.
uint XeEndianSwap32(uint v, uint endian) {
  if (endian == 1u || endian == 2u) {
    v = ((v & 0x00FF00FFu) << 8u) | ((v & 0xFF00FF00u) >> 8u);
  }
  if (endian == 2u || endian == 3u) {
    v = (v << 16u) | (v >> 16u);
  }
  return v;
}

void XeWriteDword(uint address, uint v) {
  if (!XeExcluded(address)) {
    xe_wb_dest[address >> 2u] = v;
  }
}

[numthreads(8, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
  if (thread_id.x >= (xe_wb_size & 0xFFFFu) || thread_id.y >= (xe_wb_size >> 16u)) {
    return;
  }
  uint2 texel = uint2(xe_wb_origin & 0xFFFFu, xe_wb_origin >> 16u) + thread_id.xy;
  uint4 t = xe_wb_texture.Load(int3(texel, 0));
  uint kind = xe_wb_info & 7u;
  uint endian = (xe_wb_info >> 3u) & 3u;
  if (kind == 3u) {
    uint address = uint(XenosTextureTiledAddress2D(int2(texel), xe_wb_pitch, 3u)) + xe_wb_dest_base;
    XeWriteDword(address, XeEndianSwap32((t.x & 0xFFFFu) | (t.y << 16u), endian));
    XeWriteDword(address + 4u, XeEndianSwap32((t.z & 0xFFFFu) | (t.w << 16u), endian));
  } else {
    uint v;
    if (kind == 2u) {
      v = (t.x & 1023u) | ((t.y & 1023u) << 10u) | ((t.z & 1023u) << 20u) | ((t.w & 3u) << 30u);
    } else {
      v = (t.x & 255u) | ((t.y & 255u) << 8u) | ((t.z & 255u) << 16u) | ((t.w & 255u) << 24u);
    }
    uint address = uint(XenosTextureTiledAddress2D(int2(texel), xe_wb_pitch, 2u)) + xe_wb_dest_base;
    XeWriteDword(address, XeEndianSwap32(v, endian));
  }
}
