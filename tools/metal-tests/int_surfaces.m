/* intrw: R8Uint (13) and RGBA32Uint (123) textures over IOSurfaces, the FourCC given and 0, rows the Mali
 * imports in place and rows it copies. Mac: swap the header for <IOSurface/IOSurface.h> and build the kernels
 * in intrw.metal with -sdk macosx. 12 December 2026: output identical on an M4 and on the S20, all 8 cases. */
#import <Metal/Metal.h>
#include <IOSurface/IOSurfaceRef.h>
/* intrw: R8Uint (13) and RGBA32Uint (123) textures over IOSurfaces, read and written by kernels.
 * Cases: FourCC 'L008'/'RGfA' and 0, rows aligned to 64 (imported in place on the phone) and not (copied).
 * Prints a checksum of what read() returned and of the surface's bytes after write(), per case. */
static uint32_t fnv(const void *p, size_t n, uint32_t h) { const uint8_t *b = p; while (n--) { h ^= *b++; h *= 16777619u; } return h; }
int main(int argc, char **argv) {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  NSError *e; id<MTLLibrary> L = [d newLibraryWithURL:[NSURL fileURLWithPath:@(argc > 1 ? argv[1] : "intrw.metallib")] error:&e];
  if (!L) { printf("library: %s\n", e.description.UTF8String); return 1; }
  id<MTLCommandQueue> q = [d newCommandQueue];
  id<MTLBuffer> o = [d newBufferWithLength:32*32*16 options:0];
  struct { unsigned fmt; uint32_t four; int bpe, w, h, row; } cs[] = {
    {13, 'L008', 1, 32, 8, 64}, {13, 0, 1, 32, 8, 64}, {13, 'L008', 1, 20, 8, 32}, {13, 0, 1, 20, 8, 32},
    {123, 'RGfA', 16, 8, 4, 128}, {123, 0, 16, 8, 4, 128}, {123, 'RGfA', 16, 3, 4, 48}, {123, 0, 16, 3, 4, 48},
  };
  for (unsigned c = 0; c < sizeof cs / sizeof *cs; c++) {
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(cs[c].w),(id)kIOSurfaceHeight:@(cs[c].h),
      (id)kIOSurfaceBytesPerElement:@(cs[c].bpe),(id)kIOSurfaceBytesPerRow:@(cs[c].row),(id)kIOSurfacePixelFormat:@(cs[c].four),
      (id)kIOSurfaceIsGlobal:@YES});
    if (!s) { printf("case %u: no surface\n", c); continue; }
    size_t row = IOSurfaceGetBytesPerRow(s);
    IOSurfaceLock(s, 0, NULL); uint8_t *b = IOSurfaceGetBaseAddress(s);
    for (int y = 0; y < cs[c].h; y++) for (int x = 0; x < cs[c].w * cs[c].bpe; x++) b[y*row + x] = (uint8_t)(x*31 + y*17 + 3);
    IOSurfaceUnlock(s, 0, NULL);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)cs[c].fmt width:cs[c].w height:cs[c].h mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td iosurface:s plane:0];
    char f4[5] = {cs[c].four>>24, cs[c].four>>16, cs[c].four>>8, cs[c].four, 0}; for (int i=0;i<4;i++) if (!f4[i]) f4[i]='.';
    printf("case %u: fmt %u '%s' %dx%d row %zu: ", c, cs[c].fmt, f4, cs[c].w, cs[c].h, row);
    if (!t) { printf("REFUSED\n"); continue; }
    for (int pass = 0; pass < 2; pass++) {
      NSString *fn = cs[c].fmt == 13 ? (pass ? @"wr8" : @"rd8") : (pass ? @"wr32" : @"rd32");
      id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:[L newFunctionWithName:fn] error:&e];
      memset(o.contents, 0xEE, o.length);
      id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:ps]; [ce setTexture:t atIndex:0]; [ce setBuffer:o offset:0 atIndex:0];
      [ce dispatchThreads:MTLSizeMake(cs[c].w, cs[c].h, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
      [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
      if (!pass) {
        uint32_t *v = o.contents; uint32_t h = 2166136261u;
        for (int y = 0; y < cs[c].h; y++) h = fnv(v + 4*(y*32), 16 * cs[c].w, h);
        printf("read %08x [(0,0)=%u,%u,%u,%u (1,1)=%u,%u,%u,%u] ", h, v[0], v[1], v[2], v[3], v[4*33], v[4*33+1], v[4*33+2], v[4*33+3]);
      } else {
        IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL); uint32_t h = 2166136261u;
        for (int y = 0; y < cs[c].h; y++) h = fnv(b + y*row, cs[c].w * cs[c].bpe, h);
        printf("write status %ld surface %08x first %02x %02x %02x %02x\n", (long)cb.status, h, b[0], b[1], b[2], b[3]);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
      }
    }
  }
}
