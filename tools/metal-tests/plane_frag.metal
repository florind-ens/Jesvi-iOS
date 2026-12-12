#include <metal_stdlib>
using namespace metal;
/* plane_frag: the plane_formats reads again, from a fragment shader (Photos reads its thumbnails'
 * planes in fragment_main, plane_formats.m only in compute), plus a Photos-like 4:2:0 conversion. */
struct V { float4 p [[position]]; };
vertex V vs(uint vid [[vertex_id]]) {
  float2 q = float2((vid << 1) & 2, vid & 2);
  V o; o.p = float4(q * 2.0 - 1.0, 0.0, 1.0); return o;
}
/* read() at the fragment's pixel */
fragment uint4 fru(V in [[stage_in]], texture2d<uint, access::read> t [[texture(0)]]) { return t.read(uint2(in.p.xy)); }
fragment float4 frf(V in [[stage_in]], texture2d<float, access::read> t [[texture(0)]]) { return t.read(uint2(in.p.xy)); }
/* sample() with a nearest sampler at the pixel's centre */
fragment uint4 fsu(V in [[stage_in]], texture2d<uint> t [[texture(0)]], constant float2 &sz [[buffer(0)]]) {
  constexpr sampler s(filter::nearest, coord::normalized, address::clamp_to_edge);
  return t.sample(s, in.p.xy / sz);
}
fragment float4 fsf(V in [[stage_in]], texture2d<float> t [[texture(0)]], constant float2 &sz [[buffer(0)]]) {
  constexpr sampler s(filter::nearest, coord::normalized, address::clamp_to_edge);
  return t.sample(s, in.p.xy / sz);
}
/* as Photos lays them: luma R8Uint over plane 0, chroma R16Uint over plane 1 (Cb | Cr << 8),
 * full-range BT.601 to RGB */
fragment float4 yuv(V in [[stage_in]], texture2d<uint, access::read> y [[texture(0)]],
                    texture2d<uint, access::read> c [[texture(1)]]) {
  uint2 g = uint2(in.p.xy);
  float Y = float(y.read(g).r) / 255.0;
  uint cc = c.read(g / 2).r;
  float cb = float(cc & 0xffu) / 255.0 - 0.5, cr = float(cc >> 8) / 255.0 - 0.5;
  return float4(saturate(Y + 1.402 * cr), saturate(Y - 0.344136 * cb - 0.714136 * cr), saturate(Y + 1.772 * cb), 1.0);
}
