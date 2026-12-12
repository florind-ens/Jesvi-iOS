/* planes: single-plane textures over plane 0 / plane 1 of a 420f surface, as Photos asks (R8Uint luma,
 * R16Uint chroma), and the other one- and two-byte formats. Rows 128, 144 and a CoreVideo-made surface.
 * 12 December 2026: the CoreVideo and 144-row cases identical on an M4 and on the S20. The hand-made 128-row
 * surface was refused on the S20 because this test passed @('420f'), which boxes the char 'f' (0x66), as
 * its FourCC; the kernel kept what it was given. Fixed 13 December with the cast; plane_frag.m reads the same
 * surfaces with the fix and matches the M4 on all three. */
#import <Metal/Metal.h>
#include <IOSurface/IOSurfaceRef.h>
#include <CoreVideo/CoreVideo.h>
/* planes: single-plane textures over plane 0 / plane 1 of a 420f surface (as Photos asks): 10 R8Unorm,
 * 13 R8Uint, 20 R16Unorm, 23 R16Uint, 30 RG8Unorm, 33 RG8Uint. Rows 128 (64-aligned) and 144 (not). */
static uint32_t fnv(const void *p, size_t n, uint32_t h) { const uint8_t *b = p; while (n--) { h ^= *b++; h *= 16777619u; } return h; }
int main(int argc, char **argv) {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e;
  id<MTLLibrary> L = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argc > 1 ? argv[1] : "planes.metallib")] error:&e];
  if (!L) { printf("library: %s\n", e.description.UTF8String); return 1; }
  id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLBuffer> o = [d newBufferWithLength:64*64*16 options:0];
  int rows[] = {128, 144, 0};
  for (int r = 0; r < 3; r++) {
    int W = 126, H = 126, row = rows[r], crow = rows[r], csize = crow * 63;
    NSDictionary *p0 = @{(id)kIOSurfacePlaneWidth:@(W),(id)kIOSurfacePlaneHeight:@(H),(id)kIOSurfacePlaneBytesPerElement:@1,(id)kIOSurfacePlaneBytesPerRow:@(row),(id)kIOSurfacePlaneOffset:@0,(id)kIOSurfacePlaneSize:@(row*H)};
    NSDictionary *p1 = @{(id)kIOSurfacePlaneWidth:@(W/2),(id)kIOSurfacePlaneHeight:@(H/2),(id)kIOSurfacePlaneBytesPerElement:@2,(id)kIOSurfacePlaneBytesPerRow:@(crow),(id)kIOSurfacePlaneOffset:@(row*H),(id)kIOSurfacePlaneSize:@(csize)};
    IOSurfaceRef s = row == 0 ? NULL : IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(W),(id)kIOSurfaceHeight:@(H),(id)kIOSurfacePixelFormat:@((uint32_t)'420f'),(id)kIOSurfaceAllocSize:@(row*H+csize),(id)kIOSurfacePlaneInfo:@[p0,p1],(id)kIOSurfaceIsGlobal:@YES});
    if (row == 0) {   /* made by CoreVideo, as Photos' thumbnails are: the kernel knows its planes */
      CVPixelBufferRef pb = NULL;
      CVPixelBufferCreate(NULL, W, H, '420f', (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}}, &pb);
      s = pb ? CVPixelBufferGetIOSurface(pb) : NULL; if (s) CFRetain(s);
      row = s ? (int)IOSurfaceGetBytesPerRowOfPlane(s, 0) : 0;
    }
    if (!s) { printf("no surface\n"); return 1; }
    IOSurfaceLock(s, 0, NULL);
    uint8_t *y = IOSurfaceGetBaseAddressOfPlane(s, 0), *c = IOSurfaceGetBaseAddressOfPlane(s, 1);
    size_t yr = IOSurfaceGetBytesPerRowOfPlane(s, 0), cr = IOSurfaceGetBytesPerRowOfPlane(s, 1);
    for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) y[j*yr+i] = (uint8_t)(i*3 + j*5 + 1);
    for (int j = 0; j < H/2; j++) for (int i = 0; i < W; i++) c[j*cr+i] = (uint8_t)(i*7 + j*11 + 2);
    IOSurfaceUnlock(s, 0, NULL);
    struct { unsigned fmt, plane; int uint_; } cs[] = {{10,0,0},{13,0,1},{20,1,0},{23,1,1},{30,1,0},{33,1,1}};
    for (unsigned k = 0; k < 6; k++) {
      int w = cs[k].plane ? W/2 : W, h = cs[k].plane ? H/2 : H;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)cs[k].fmt width:w height:h mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
      id<MTLTexture> t = [d newTextureWithDescriptor:td iosurface:s plane:cs[k].plane];
      printf("row %d plane %u fmt %2u %dx%d: ", row, cs[k].plane, cs[k].fmt, w, h);
      if (!t) { printf("REFUSED\n"); continue; }
      id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:[L newFunctionWithName:cs[k].uint_ ? @"rdu" : @"rdf"] error:&e];
      memset(o.contents, 0xEE, o.length);
      id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:ps]; [ce setTexture:t atIndex:0]; [ce setBuffer:o offset:0 atIndex:0];
      [ce dispatchThreads:MTLSizeMake(w < 64 ? w : 64, h < 64 ? h : 64, 1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
      [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
      uint32_t *v = o.contents; uint32_t hsh = 2166136261u; int ww = w < 64 ? w : 64, hh = h < 64 ? h : 64;
      for (int j = 0; j < hh; j++) hsh = fnv(v + 4*(j*64), 16*ww, hsh);
      if (cs[k].uint_) printf("%08x (0,0)=%u,%u,%u,%u (5,3)=%u,%u,%u,%u\n", hsh, v[0],v[1],v[2],v[3], v[4*(3*64+5)],v[4*(3*64+5)+1],v[4*(3*64+5)+2],v[4*(3*64+5)+3]);
      else { float *f = o.contents; printf("%08x (0,0)=%.4f,%.4f,%.4f,%.4f (5,3)=%.4f,%.4f,%.4f,%.4f\n", hsh, f[0],f[1],f[2],f[3], f[4*(3*64+5)],f[4*(3*64+5)+1],f[4*(3*64+5)+2],f[4*(3*64+5)+3]); }
    }
  }
}
