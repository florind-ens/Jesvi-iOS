/* plane_frag: plane_formats.m's single-plane textures over plane 0 / plane 1 of a 420f surface, read
 * from a FRAGMENT shader (read() and nearest sample()), and a Photos-like conversion (R8Uint luma +
 * R16Uint chroma -> RGBA8). Photos reads its thumbnails' planes in fragment_main; plane_formats.m
 * reads only in compute. Same surfaces and bytes as plane_formats.m. Output: one line a case, to be
 * compared between an Apple GPU and the S20. Build the shaders with xcrun -sdk iphoneos metal (or -sdk macosx
 * for the Mac) and pass the .metallib as the first argument. 13 December 2026: all 39 lines identical on an
 * M4 and on the S20 (driver 269ac7e3), the conversion included,
 * so fragment-shader plane reads are not what turns Photos red. */
#import <Metal/Metal.h>
#include <IOSurface/IOSurfaceRef.h>
#include <CoreVideo/CoreVideo.h>
static uint32_t fnv(const void *p, size_t n, uint32_t h) { const uint8_t *b = p; while (n--) { h ^= *b++; h *= 16777619u; } return h; }

static id<MTLRenderPipelineState> pipe_for(id<MTLDevice> d, id<MTLLibrary> L, NSString *frag, MTLPixelFormat out) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [L newFunctionWithName:@"vs"];
  pd.fragmentFunction = [L newFunctionWithName:frag];
  pd.colorAttachments[0].pixelFormat = out;
  NSError *e = nil;
  id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
  if (!ps) printf("pipeline %s: %s\n", frag.UTF8String, e.description.UTF8String);
  return ps;
}

/* draws one full-target triangle with textures t0 (and t1) and returns the target's bytes */
static int draw(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLRenderPipelineState> ps, id<MTLTexture> t0,
                id<MTLTexture> t1, MTLPixelFormat out, int w, int h, size_t bpp, void *bytes) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:out width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
  id<MTLTexture> rt = [d newTextureWithDescriptor:td];
  if (!rt) return -1;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  float sz[2] = { (float)w, (float)h };
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
  [re setRenderPipelineState:ps];
  [re setFragmentTexture:t0 atIndex:0];
  if (t1) [re setFragmentTexture:t1 atIndex:1];
  [re setFragmentBytes:sz length:sizeof(sz) atIndex:0];
  [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) return -2;
  [rt getBytes:bytes bytesPerRow:w * bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  return 0;
}

int main(int argc, char **argv) {
  @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e;
  id<MTLLibrary> L = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argc > 1 ? argv[1] : "plane_frag.metallib")] error:&e];
  if (!L) { printf("library: %s\n", e.description.UTF8String); return 1; }
  id<MTLCommandQueue> q = [d newCommandQueue];
  id<MTLRenderPipelineState> P[5] = {
    pipe_for(d, L, @"fru", MTLPixelFormatRGBA32Uint), pipe_for(d, L, @"frf", MTLPixelFormatRGBA32Float),
    pipe_for(d, L, @"fsu", MTLPixelFormatRGBA32Uint), pipe_for(d, L, @"fsf", MTLPixelFormatRGBA32Float),
    pipe_for(d, L, @"yuv", MTLPixelFormatRGBA8Unorm) };
  static uint8_t out[126 * 126 * 16];
  int rows[] = {128, 144, 0};
  for (int r = 0; r < 3; r++) {
    int W = 126, H = 126, row = rows[r], crow = rows[r], csize = crow * 63;
    NSDictionary *p0 = @{(id)kIOSurfacePlaneWidth:@(W),(id)kIOSurfacePlaneHeight:@(H),(id)kIOSurfacePlaneBytesPerElement:@1,(id)kIOSurfacePlaneBytesPerRow:@(row),(id)kIOSurfacePlaneOffset:@0,(id)kIOSurfacePlaneSize:@(row*H)};
    NSDictionary *p1 = @{(id)kIOSurfacePlaneWidth:@(W/2),(id)kIOSurfacePlaneHeight:@(H/2),(id)kIOSurfacePlaneBytesPerElement:@2,(id)kIOSurfacePlaneBytesPerRow:@(crow),(id)kIOSurfacePlaneOffset:@(row*H),(id)kIOSurfacePlaneSize:@(csize)};
    IOSurfaceRef s = row == 0 ? NULL : IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(W),(id)kIOSurfaceHeight:@(H),(id)kIOSurfacePixelFormat:@((uint32_t)'420f'),(id)kIOSurfaceAllocSize:@(row*H+csize),(id)kIOSurfacePlaneInfo:@[p0,p1],(id)kIOSurfaceIsGlobal:@YES});
    const char *kind = "hand";
    if (row == 0) {   /* made by CoreVideo, as Photos' thumbnails are */
      CVPixelBufferRef pb = NULL;
      CVPixelBufferCreate(NULL, W, H, '420f', (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}}, &pb);
      s = pb ? CVPixelBufferGetIOSurface(pb) : NULL; if (s) CFRetain(s);
      row = s ? (int)IOSurfaceGetBytesPerRowOfPlane(s, 0) : 0; kind = "cv";
    }
    if (!s) { printf("no surface\n"); return 1; }
    IOSurfaceLock(s, 0, NULL);
    uint8_t *y = IOSurfaceGetBaseAddressOfPlane(s, 0), *c = IOSurfaceGetBaseAddressOfPlane(s, 1);
    size_t yr = IOSurfaceGetBytesPerRowOfPlane(s, 0), cr = IOSurfaceGetBytesPerRowOfPlane(s, 1);
    for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) y[j*yr+i] = (uint8_t)(i*3 + j*5 + 1);
    for (int j = 0; j < H/2; j++) for (int i = 0; i < W; i++) c[j*cr+i] = (uint8_t)(i*7 + j*11 + 2);
    IOSurfaceUnlock(s, 0, NULL);
    struct { unsigned fmt, plane; int uint_; } cs[] = {{10,0,0},{13,0,1},{20,1,0},{23,1,1},{30,1,0},{33,1,1}};
    for (int how = 0; how < 2; how++) for (unsigned k = 0; k < 6; k++) {
      int w = cs[k].plane ? W/2 : W, h = cs[k].plane ? H/2 : H;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)cs[k].fmt width:w height:h mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
      id<MTLTexture> t = [d newTextureWithDescriptor:td iosurface:s plane:cs[k].plane];
      printf("%s row %d %s plane %u fmt %2u %dx%d: ", kind, row, how ? "sample" : "read  ", cs[k].plane, cs[k].fmt, w, h);
      if (!t) { printf("REFUSED\n"); continue; }
      int pi = how * 2 + (cs[k].uint_ ? 0 : 1);
      MTLPixelFormat of = cs[k].uint_ ? MTLPixelFormatRGBA32Uint : MTLPixelFormatRGBA32Float;
      memset(out, 0xEE, sizeof(out));
      int rc = P[pi] ? draw(d, q, P[pi], t, nil, of, w, h, 16, out) : -3;
      if (rc) { printf("DRAW FAILED %d\n", rc); continue; }
      uint32_t hsh = fnv(out, (size_t)w * h * 16, 2166136261u);
      uint32_t *v = (uint32_t *)out; float *f = (float *)out; size_t p53 = 4 * (3 * w + 5);
      if (cs[k].uint_) printf("%08x (0,0)=%u,%u,%u,%u (5,3)=%u,%u,%u,%u\n", hsh, v[0],v[1],v[2],v[3], v[p53],v[p53+1],v[p53+2],v[p53+3]);
      else printf("%08x (0,0)=%.4f,%.4f,%.4f,%.4f (5,3)=%.4f,%.4f,%.4f,%.4f\n", hsh, f[0],f[1],f[2],f[3], f[p53],f[p53+1],f[p53+2],f[p53+3]);
    }
    /* Photos' way: R8Uint luma + R16Uint chroma, converted to RGB in the fragment shader */
    {
      MTLTextureDescriptor *ty = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Uint width:W height:H mipmapped:NO];
      MTLTextureDescriptor *tc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:W/2 height:H/2 mipmapped:NO];
      ty.usage = tc.usage = MTLTextureUsageShaderRead; ty.storageMode = tc.storageMode = MTLStorageModeShared;
      id<MTLTexture> a = [d newTextureWithDescriptor:ty iosurface:s plane:0], b = [d newTextureWithDescriptor:tc iosurface:s plane:1];
      printf("%s row %d yuv  R8Uint+R16Uint -> RGBA8 %dx%d: ", kind, row, W, H);
      if (!a || !b) { printf("REFUSED (%s)\n", !a ? "luma" : "chroma"); continue; }
      memset(out, 0xEE, sizeof(out));
      int rc = P[4] ? draw(d, q, P[4], a, b, MTLPixelFormatRGBA8Unorm, W, H, 4, out) : -3;
      if (rc) { printf("DRAW FAILED %d\n", rc); continue; }
      double sum[3] = {0, 0, 0};
      for (int i = 0; i < W * H; i++) for (int ch = 0; ch < 3; ch++) sum[ch] += out[i * 4 + ch];
      size_t p53 = 4 * (3 * W + 5), p9 = 4 * (90 * W + 100);
      printf("%08x mean RGB %.1f,%.1f,%.1f (0,0)=%u,%u,%u (5,3)=%u,%u,%u (100,90)=%u,%u,%u\n",
        fnv(out, (size_t)W * H * 4, 2166136261u), sum[0]/(W*H), sum[1]/(W*H), sum[2]/(W*H),
        out[0], out[1], out[2], out[p53], out[p53+1], out[p53+2], out[p9], out[p9+1], out[p9+2]);
    }
  }
  }
  return 0;
}
