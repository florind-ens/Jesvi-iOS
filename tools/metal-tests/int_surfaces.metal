#include <metal_stdlib>
using namespace metal;
kernel void rd8(texture2d<uint, access::read> t [[texture(0)]], device uint4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { o[g.y*32+g.x] = t.read(g); }
kernel void wr8(texture2d<uint, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) { t.write(uint4((g.x*7+g.y*13+200)&255, 0,0,0), g); }
kernel void rd32(texture2d<uint, access::read> t [[texture(0)]], device uint4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { o[g.y*32+g.x] = t.read(g); }
kernel void wr32(texture2d<uint, access::write> t [[texture(0)]], uint2 g [[thread_position_in_grid]]) { t.write(uint4(0xA0000000u+g.x, 0x0B000000u+g.y, 0xFFFFFFFFu-g.x*g.y, 12345u), g); }
