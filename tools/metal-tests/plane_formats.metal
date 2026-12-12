#include <metal_stdlib>
using namespace metal;
kernel void rdu(texture2d<uint, access::read> t [[texture(0)]], device uint4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { o[g.y*64+g.x] = t.read(g); }
kernel void rdf(texture2d<float, access::read> t [[texture(0)]], device float4 *o [[buffer(0)]], uint2 g [[thread_position_in_grid]]) { o[g.y*64+g.x] = t.read(g); }
