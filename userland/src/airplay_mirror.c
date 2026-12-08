// bbd_mirror.dylib: a one-off experiment in backboardd for AirPlay mirroring on the S20 (iOS 16.5, 20F66 cache).
//
// QuartzCore copies the main display's frame into the wireless display's writeback surface through a virtual
// function (vtable slot 0x270, 0x188524e44 in the 20F66 cache, the same in five vtables). That function returns
// false at once unless IOService AppleM2ScalerCSCDriver reports IOSurfaceAcceleratorCapabilitiesDict.
// IOSurfaceAcceleratorCapabilitiesHDR; this port has no such scaler, and backboardd logs "CoreAnimation: failed to
// copy main layer". (A second, direct path can log the same line; if this hook never runs, that path is the one.)
//
// This library replaces the slot in those five vtables (they are data, made writable with vm_protect; no code page
// is touched). The replacement calls the original first; when that fails it converts the source surface (BGRA) to
// the destination (420f/420v, BT.709) on the CPU, scaled to fit, and returns true. Everything is logged to
// /var/tmp/bbd-mirror.log. BBD_MIRROR_TEST=1 runs it in any process, with a converter self-test.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
extern const char *getprogname(void);

static int logfd = -1;
static void out(const char *fmt, ...) {
	char b[700];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof b, fmt, ap);
	va_end(ap);
	if (logfd >= 0 && n > 0) write(logfd, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

/* 20F66 addresses (unslid). */
#define FN_COPY      0x188524e44UL /* the slot-0x270 function */
#define FN_FIRST_OP  0xa9ba6ffcU   /* its first instruction: stp x28, x27, [sp, #-0x60]! */
static const uintptr_t slots[] = { 0x1d5b35ee0, 0x1d5b366a0, 0x1d5b37aa0, 0x1d5b43f80, 0x1d5b447a0 };

typedef long (*copy_fn)(void *, void *, void *, void *, long, long, long, long, unsigned char);
static copy_fn orig_copy;
static Class surface_class;
static int cpu_copy_enabled = 1;

static int read_mem(uintptr_t a, void *buf, size_t n) {
	vm_size_t got = 0;
	return vm_read_overwrite(mach_task_self(), a, n, (vm_address_t)buf, &got) == KERN_SUCCESS && got == n;
}

static const char *where(uintptr_t a) {
	static char b[200];
	Dl_info i;
	if (a && dladdr((void *)a, &i) && i.dli_fname) {
		const char *base = strrchr(i.dli_fname, '/');
		snprintf(b, sizeof b, "%s+0x%lx", base ? base + 1 : i.dli_fname, (unsigned long)(a - (uintptr_t)i.dli_fbase));
	} else snprintf(b, sizeof b, "0x%lx", (unsigned long)a);
	return b;
}

/* The IOSurface a CA object returns from its vtable slot 0x98 (what the original passes to its copier), or NULL
 * when the result is not an IOSurface object (checked through the isa, read without faulting). */
static IOSurfaceRef surface_of(void *obj, uintptr_t *raw) {
	uintptr_t vt = 0, fn = 0;
	*raw = 0;
	if (!obj || !read_mem((uintptr_t)obj, &vt, 8) || !read_mem(vt + 0x98, &fn, 8) || !fn) return NULL;
	void *s = ((void *(*)(void *))fn)(obj);
	*raw = (uintptr_t)s;
	uintptr_t isa = 0;
	if (!s || !read_mem((uintptr_t)s, &isa, 8)) return NULL;
	return (Class)(isa & 0x0000000ffffffff8UL) == surface_class ? (IOSurfaceRef)s : NULL;
}

static const char *fourcc(uint32_t f) {
	static char b[4][8];
	static int k;
	char *s = b[k++ & 3];
	for (int i = 0; i < 4; i++) {
		char c = (char)(f >> (24 - 8 * i));
		s[i] = c >= 32 && c < 127 ? c : '?';
	}
	s[4] = 0;
	return s;
}

/* BGRA -> 420f/420v (BT.709), aspect fit, centred, black bars, bilinear scaling. Returns 0 on success.
 * Separable: each source row is read once (one memcpy: the surface may be mapped uncached) and filtered
 * horizontally into planar 8.8 rows (two kept); each output row blends two of them vertically. The per-row loops
 * run over contiguous arrays, which the compiler vectorises. */
static int grow(void *pp, size_t *cap, size_t need) {
	void **p = pp;
	if (*cap >= need && *p) return 1;
	free(*p);
	*p = malloc(need);
	*cap = *p ? need : 0;
	return *p != NULL;
}
/* 1: each output row from the nearest source row (no vertical blend; reads 2/3 of the rows); 0: bilinear both ways.
 * BBD_MIRROR_ROWS=nearest or blend sets it. */
static int rows_nearest = 0;
/* 1: copy each source row to a cached buffer first (BBD_MIRROR_COPY=0 reads the surface in place) */
static int copy_rows = 1;
static int convert(IOSurfaceRef src, IOSurfaceRef dst, char *why, size_t whylen) {
	uint32_t sf = IOSurfaceGetPixelFormat(src), df = IOSurfaceGetPixelFormat(dst);
	if (sf != 'BGRA') { snprintf(why, whylen, "source format %s", fourcc(sf)); return 1; }
	if ((df != '420f' && df != '420v') || IOSurfaceGetPlaneCount(dst) != 2) {
		snprintf(why, whylen, "destination format %s planes %zu", fourcc(df), IOSurfaceGetPlaneCount(dst));
		return 1;
	}
	int video = df == '420v';
	if (IOSurfaceLock(src, kIOSurfaceLockReadOnly, NULL)) { snprintf(why, whylen, "source lock"); return 1; }
	if (IOSurfaceLock(dst, 0, NULL)) { IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL); snprintf(why, whylen, "destination lock"); return 1; }
	const uint8_t *s = IOSurfaceGetBaseAddress(src);
	size_t sw = IOSurfaceGetWidth(src), sh = IOSurfaceGetHeight(src), sbpr = IOSurfaceGetBytesPerRow(src);
	uint8_t *y = IOSurfaceGetBaseAddressOfPlane(dst, 0), *c = IOSurfaceGetBaseAddressOfPlane(dst, 1);
	size_t dw = IOSurfaceGetWidthOfPlane(dst, 0), dh = IOSurfaceGetHeightOfPlane(dst, 0);
	size_t ybpr = IOSurfaceGetBytesPerRowOfPlane(dst, 0), cbpr = IOSurfaceGetBytesPerRowOfPlane(dst, 1);
	int rc = 0;
	if (!s || !y || !c || sw < 2 || sh < 2 || !dw || !dh) { snprintf(why, whylen, "no base address or size too small"); rc = 1; goto done; }
	size_t ow, oh;
	if (dw * sh <= dh * sw) { ow = dw; oh = sh * dw / sw; } else { oh = dh; ow = sw * dh / sh; }
	ow &= ~1UL; oh &= ~1UL;
	if (!ow || !oh) { snprintf(why, whylen, "fit is empty"); rc = 1; goto done; }
	size_t ox = ((dw - ow) / 2) & ~1UL, oy = ((dh - oh) / 2) & ~1UL;
	uint8_t black = video ? 16 : 0;

	/* Each source row used is copied once into a cached buffer (the surface may be mapped uncached) and turned into a
	 * row of luma at the source width (a contiguous loop, vectorised); two such rows are kept. Luma is then scaled
	 * bilinearly (one channel); chroma, at half resolution as 4:2:0 has it, comes from the averaged pair of source
	 * pixels under each output pair, on the nearer source row. */
	static uint32_t *sxi; static uint16_t *wx;
	static uint8_t *rgb[2], *lum[2], *ybuf, *cbuf;
	static size_t c_sxi, c_wx, c_rgb[2], c_lum[2], c_y, c_c;
	int ok = grow(&sxi, &c_sxi, ow * 4) && grow(&wx, &c_wx, ow * 2) && grow(&ybuf, &c_y, dw) && grow(&cbuf, &c_c, dw);
	for (int k = 0; k < 2; k++) ok = ok && grow(&rgb[k], &c_rgb[k], sw * 4) && grow(&lum[k], &c_lum[k], sw + 1);
	if (!ok) { snprintf(why, whylen, "malloc"); rc = 1; goto done; }
	for (size_t x = 0; x < ow; x++) {
		long fx = (long)(((2 * x + 1) * sw * 256) / (2 * ow)) - 128; /* centre, 8 fraction bits */
		if (fx < 0) fx = 0;
		size_t x0 = (size_t)(fx >> 8);
		if (x0 >= sw - 1) { x0 = sw - 2; fx = (long)((sw - 1) << 8); }
		sxi[x] = (uint32_t)x0;
		wx[x] = (uint16_t)(fx - ((long)x0 << 8));
	}
	size_t held[2] = { (size_t)-1, (size_t)-1 };
	const uint8_t *srow[2] = { NULL, NULL };
	memset(ybuf, black, dw);
	memset(cbuf, 128, dw);
	for (size_t row = 0; row < dh; row++) {
		int chroma = !(row & 1);
		if (row < oy || row >= oy + oh) {
			memset(ybuf + ox, black, ow);
			memcpy(y + row * ybpr, ybuf, dw);
			if (chroma) { memset(cbuf + ox, 128, ow); memcpy(c + (row / 2) * cbpr, cbuf, dw); }
			continue;
		}
		long fy = (long)(((2 * (row - oy) + 1) * sh * 256) / (2 * oh)) - 128;
		if (fy < 0) fy = 0;
		size_t y0 = (size_t)(fy >> 8);
		if (y0 >= sh - 1) { y0 = sh - 2; fy = (long)((sh - 1) << 8); }
		uint32_t wb = (uint32_t)(fy - ((long)y0 << 8));
		if (rows_nearest) { if (wb >= 128) y0++; wb = 0; }
		uint32_t wa = 256 - wb;
		size_t want[2] = { y0, y0 + 1 };
		if (held[0] != y0 && held[1] == y0) { /* slide down: slot 1 becomes slot 0 */
			uint8_t *t = rgb[0]; rgb[0] = rgb[1]; rgb[1] = t;
			const uint8_t *u = srow[0]; srow[0] = srow[1]; srow[1] = u;
			t = lum[0]; lum[0] = lum[1]; lum[1] = t;
			held[0] = y0; held[1] = (size_t)-1;
		}
		for (int k = 0; k < 2; k++) {
			if (held[k] == want[k] || (k == 1 && !wb)) continue; /* a zero weight needs no second row */
			const uint8_t *p = s + want[k] * sbpr;
			if (copy_rows) { memcpy(rgb[k], p, sw * 4); p = rgb[k]; }
			srow[k] = p;
			uint8_t *L = lum[k];
			for (size_t x = 0; x < sw; x++)
				L[x] = (uint8_t)((54 * p[4 * x + 2] + 183 * p[4 * x + 1] + 18 * p[4 * x] + 128) >> 8);
			L[sw] = L[sw - 1];
			held[k] = want[k];
		}
		const uint8_t *L0 = lum[0], *L1 = lum[1];
		uint8_t *yo = ybuf + ox;
		if (wb) {
			for (size_t x = 0; x < ow; x++) {
				uint32_t i = sxi[x], b = wx[x], a = 256 - b;
				uint32_t t0 = L0[i] * a + L0[i + 1] * b, t1 = L1[i] * a + L1[i + 1] * b;
				yo[x] = (uint8_t)((t0 * wa + t1 * wb + 32768) >> 16);
			}
		} else {
			for (size_t x = 0; x < ow; x++) {
				uint32_t i = sxi[x], b = wx[x], a = 256 - b;
				yo[x] = (uint8_t)((L0[i] * a + L0[i + 1] * b + 128) >> 8);
			}
		}
		if (video)
			for (size_t x = 0; x < ow; x++) yo[x] = (uint8_t)(16 + ((yo[x] * 219 + 128) >> 8));
		memcpy(y + row * ybpr, ybuf, dw);
		if (chroma) {
			const uint8_t *p = srow[wb >= 128 ? 1 : 0];
			uint8_t *co = cbuf + ox;
			for (size_t x = 0; x < ow; x += 2) {
				const uint8_t *q0 = p + 4 * sxi[x], *q1 = p + 4 * (sxi[x + 1] + 1 < sw ? sxi[x + 1] + 1 : sw - 1);
				int b = (q0[0] + q1[0] + 1) >> 1, g = (q0[1] + q1[1] + 1) >> 1, r = (q0[2] + q1[2] + 1) >> 1;
				int u = (-29 * r - 99 * g + 128 * b) >> 8, v = (128 * r - 116 * g - 12 * b) >> 8;
				if (video) { u = (u * 224) >> 8; v = (v * 224) >> 8; }
				u += 128; v += 128;
				co[x] = (uint8_t)(u < 0 ? 0 : u > 255 ? 255 : u);
				co[x + 1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
			}
			memcpy(c + (row / 2) * cbpr, cbuf, dw);
		}
	}
done:
	IOSurfaceUnlock(dst, 0, NULL);
	IOSurfaceUnlock(src, kIOSurfaceLockReadOnly, NULL);
	return rc;
}

static long calls, cpu_ok, cpu_fail;

/* The CPU copy for a refused copy, at most four times a second (each holds CoreAnimation's render thread for tens
 * of milliseconds; the rest are left refused). Returns 1 when it copied. */
static int cpu_fallback(const char *route, long n, IOSurfaceRef s, IOSurfaceRef d) {
	/* every frame while a copy is quick (~4 ms from a cached source); four a second once one takes over 30 ms
	 * (a display-pool source, read at ~20 MB/s) */
	static long last_us, skipped, gap;
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	long now = t0.tv_sec * 1000000L + t0.tv_nsec / 1000;
	if (last_us && now - last_us < gap) { skipped++; return 0; }
	last_us = now;
	char why[120] = "";
	int rc = convert(s, d, why, sizeof why);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long took = (t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000;
	gap = took > 30000 ? 250000 : 0;
	if (rc) {
		if (cpu_fail++ < 8) out("%s call %ld: CPU copy not done: %s\n", route, n, why);
		return 0;
	}
	cpu_ok++;
	if (cpu_ok <= 8 || cpu_ok % 40 == 0)
		out("%s call %ld: CPU copy done in %ld us (%ld done, %ld not, %ld skipped by the rate limit)\n", route, n,
		    (long)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000), cpu_ok, cpu_fail, skipped);
	return 1;
}

static long my_copy(void *self, void *src, void *dst, void *opts, long a4, long a5, long a6, long a7, unsigned char a8) {
	long n = __atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
	long r = orig_copy(self, src, dst, opts, a4, a5, a6, a7, a8);
	int verbose = n <= 8 || n % 600 == 0;
	if (r & 1) {
		if (verbose) out("call %ld: original copied\n", n);
		return r;
	}
	uintptr_t rs = 0, rd = 0;
	IOSurfaceRef s = src ? surface_of(src, &rs) : NULL, d = dst ? surface_of(dst, &rd) : NULL;
	if (verbose) {
		out("call %ld: original refused; this %s", n, where(self ? *(uintptr_t *)self : 0));
		out(" src obj %p surface 0x%lx%s dst obj %p surface 0x%lx%s a5 0x%lx a6 0x%lx a7 0x%lx a8 %u\n", src, rs,
		    s ? "" : " (not IOSurface)", dst, rd, d ? "" : " (not IOSurface)", a5, a6, a7, a8);
		if (s) out("  src %s %zux%zu bpr %zu id %u\n", fourcc(IOSurfaceGetPixelFormat(s)), IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), IOSurfaceGetBytesPerRow(s), IOSurfaceGetID(s));
		if (d) out("  dst %s %zux%zu planes %zu id %u\n", fourcc(IOSurfaceGetPixelFormat(d)), IOSurfaceGetWidth(d), IOSurfaceGetHeight(d), IOSurfaceGetPlaneCount(d), IOSurfaceGetID(d));
		uint32_t o[12];
		if (opts && read_mem((uintptr_t)opts, o, sizeof o)) {
			out("  opts");
			for (int k = 0; k < 12; k++) out(" %08x", o[k]);
			out("\n");
		}
	}
	if (!cpu_copy_enabled || !s || !d || !cpu_fallback("slot 0x270", n, s, d)) return r;
	/* what the original does to the source's flags byte on success: clear bit 1, clear bit 3 (copy failed) */
	uint8_t *flags = (uint8_t *)src + 0x3c;
	*flags &= (uint8_t)~0x0a;
	return 1;
}

/* The plain route: QuartzCore's surface copy, vtable slot 0xa0 of the destination surface object (0x188321ff0 in
 * 20F66, one vtable): this->copy(source IOSurface, flags, ...). It needs an IOSurfaceAccelerator (the hardware
 * scaler) and returns false without one; its caller only tries the GPU when flags has 0x400. */
#define FN_SURFCOPY     0x188321ff0UL
#define FN_SURFCOPY_OP  0x6db733edU    /* stp d13, d12, [sp, #-0x90]! */
#define SLOT_SURFCOPY   0x1d5b38ad8UL
typedef long (*surfcopy_fn)(void *, void *, long, long, long, long, float);
static surfcopy_fn orig_surfcopy;
static long surf_calls;

static int is_surface(void *p) {
	uintptr_t isa = 0;
	return p && read_mem((uintptr_t)p, &isa, 8) && (Class)(isa & 0x0000000ffffffff8UL) == surface_class;
}

static long my_surfcopy(void *self, void *src, long flags, long a3, long a4, long a5, float scale) {
	long n = __atomic_add_fetch(&surf_calls, 1, __ATOMIC_RELAXED);
	long r = orig_surfcopy(self, src, flags, a3, a4, a5, scale);
	int verbose = n <= 8 || n % 600 == 0;
	if (r & 1) {
		if (verbose) out("surface copy %ld: original copied\n", n);
		return r;
	}
	uintptr_t rd = 0;
	IOSurfaceRef s = is_surface(src) ? (IOSurfaceRef)src : NULL, d = surface_of(self, &rd);
	if (verbose) {
		out("surface copy %ld: original refused; this %p (%s) flags 0x%lx a3 0x%lx a4 0x%lx a5 0x%lx scale %.3f src %p%s dst 0x%lx%s\n",
		    n, self, where(self ? *(uintptr_t *)self : 0), flags, a3, a4, a5, scale, src, s ? "" : " (not IOSurface)", rd,
		    d ? "" : " (not IOSurface)");
		if (s) out("  src %s %zux%zu bpr %zu id %u\n", fourcc(IOSurfaceGetPixelFormat(s)), IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), IOSurfaceGetBytesPerRow(s), IOSurfaceGetID(s));
		if (d) out("  dst %s %zux%zu planes %zu id %u\n", fourcc(IOSurfaceGetPixelFormat(d)), IOSurfaceGetWidth(d), IOSurfaceGetHeight(d), IOSurfaceGetPlaneCount(d), IOSurfaceGetID(d));
	}
	if (!cpu_copy_enabled || !s || !d) return r;
	/* only the mirroring case: a BGRA source into a 420f/420v destination */
	uint32_t df = IOSurfaceGetPixelFormat(d);
	if (IOSurfaceGetPixelFormat(s) != 'BGRA' || (df != '420f' && df != '420v')) return r;
	return cpu_fallback("slot 0xa0", n, s, d) ? 1 : r;
}

static void hook_slot(uintptr_t slot, uintptr_t fn, uint32_t first_op, void *replacement, const char *what) {
	uint32_t op = 0;
	uintptr_t v = 0;
	if (!read_mem(fn, &op, 4) || op != first_op) { out("%s: function check failed (0x%08x), not hooked\n", what, op); return; }
	if (!read_mem(slot, &v, 8) || v != fn) { out("%s: slot @0x%lx holds 0x%lx, not hooked\n", what, slot, v); return; }
	vm_address_t page = slot & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr) { out("%s: vm_protect rw failed %d\n", what, kr); return; }
	*(uintptr_t *)slot = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ);
	out("%s: hooked (%s)\n", what, where(fn));
}

static uintptr_t quartzcore_slide(void) {
	for (uint32_t k = 0; k < _dyld_image_count(); k++) {
		const char *n = _dyld_get_image_name(k);
		if (n && strstr(n, "/QuartzCore.framework/QuartzCore")) return (uintptr_t)_dyld_get_image_vmaddr_slide(k);
	}
	return (uintptr_t)-1;
}

static void install(void) {
	uintptr_t slide = quartzcore_slide();
	if (slide == (uintptr_t)-1) { out("QuartzCore not loaded\n"); return; }
	uintptr_t fn = FN_COPY + slide;
	uint32_t op = 0;
	if (!read_mem(fn, &op, 4) || op != FN_FIRST_OP) { out("slide 0x%lx: copy function check failed (0x%08x), not hooked\n", slide, op); return; }
	int ok = 0;
	for (unsigned k = 0; k < sizeof slots / sizeof *slots; k++) {
		uintptr_t a = slots[k] + slide, v = 0;
		if (!read_mem(a, &v, 8) || v != fn) { out("slot %u @0x%lx holds 0x%lx, not the copy function; skipped\n", k, a, v); continue; }
		vm_address_t page = a & ~(vm_address_t)(vm_page_size - 1);
		kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
		if (kr) { out("slot %u: vm_protect rw failed %d\n", k, kr); continue; }
		*(uintptr_t *)a = (uintptr_t)my_copy;
		vm_protect(mach_task_self(), page, vm_page_size, 0, VM_PROT_READ);
		ok++;
	}
	orig_copy = (copy_fn)fn;
	out("slide 0x%lx: hooked %d of %zu vtable slots (copy function %s)\n", slide, ok, sizeof slots / sizeof *slots, where(fn));
	orig_surfcopy = (surfcopy_fn)(FN_SURFCOPY + slide);
	hook_slot(SLOT_SURFCOPY + slide, FN_SURFCOPY + slide, FN_SURFCOPY_OP, (void *)my_surfcopy, "surface copy (slot 0xa0)");
}

static IOSurfaceRef make_surface(size_t w, size_t h, uint32_t fmt) {
	CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int iw = (int)w, ih = (int)h, f = (int)fmt;
	CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &iw), nh = CFNumberCreate(NULL, kCFNumberIntType, &ih), nf = CFNumberCreate(NULL, kCFNumberIntType, &f);
	CFDictionarySetValue(d, kIOSurfaceWidth, nw);
	CFDictionarySetValue(d, kIOSurfaceHeight, nh);
	CFDictionarySetValue(d, kIOSurfacePixelFormat, nf);
	if (fmt == 'BGRA') {
		int bpe = 4;
		CFNumberRef nb = CFNumberCreate(NULL, kCFNumberIntType, &bpe);
		CFDictionarySetValue(d, kIOSurfaceBytesPerElement, nb);
		CFRelease(nb);
	} else {
		CFMutableArrayRef planes = CFArrayCreateMutable(NULL, 2, &kCFTypeArrayCallBacks);
		for (int p = 0; p < 2; p++) {
			CFMutableDictionaryRef pd = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			int pw = p ? iw / 2 : iw, ph = p ? ih / 2 : ih, pb = p ? 2 : 1, pr = ((pw * pb) + 63) & ~63;
			CFNumberRef a = CFNumberCreate(NULL, kCFNumberIntType, &pw), b = CFNumberCreate(NULL, kCFNumberIntType, &ph),
			            c = CFNumberCreate(NULL, kCFNumberIntType, &pb), e = CFNumberCreate(NULL, kCFNumberIntType, &pr);
			CFDictionarySetValue(pd, kIOSurfacePlaneWidth, a);
			CFDictionarySetValue(pd, kIOSurfacePlaneHeight, b);
			CFDictionarySetValue(pd, kIOSurfacePlaneBytesPerElement, c);
			CFDictionarySetValue(pd, kIOSurfacePlaneBytesPerRow, e);
			CFArrayAppendValue(planes, pd);
			CFRelease(a); CFRelease(b); CFRelease(c); CFRelease(e); CFRelease(pd);
		}
		CFDictionarySetValue(d, kIOSurfacePlaneInfo, planes);
		CFRelease(planes);
	}
	IOSurfaceRef s = IOSurfaceCreate(d);
	CFRelease(nw); CFRelease(nh); CFRelease(nf); CFRelease(d);
	return s;
}

static void self_test(void) {
	IOSurfaceRef s = make_surface(750, 1624, 'BGRA'), d = make_surface(500, 1080, '420f');
	out("self-test: src %p dst %p\n", s, d);
	if (!s || !d) return;
	uintptr_t isa = 0;
	read_mem((uintptr_t)s, &isa, 8);
	out("self-test: surface class %s, matches %d\n", class_getName((Class)(isa & 0x0000000ffffffff8UL)), (Class)(isa & 0x0000000ffffffff8UL) == surface_class);
	IOSurfaceLock(s, 0, NULL);
	uint8_t *p = IOSurfaceGetBaseAddress(s);
	size_t bpr = IOSurfaceGetBytesPerRow(s);
	for (size_t r = 0; r < 1624; r++)
		for (size_t x = 0; x < 750; x++) {
			uint8_t *q = p + r * bpr + x * 4;
			q[0] = 0; q[1] = 0; q[2] = r < 812 ? 255 : 0; q[3] = 255; /* top half red, bottom black */
		}
	IOSurfaceUnlock(s, 0, NULL);
	char why[120] = "";
	struct timespec t0, t1;
	int rc = 0;
	for (int k = 0; k < 12; k++) { /* 12 runs: the clock speed varies, the best one counts */
		clock_gettime(CLOCK_MONOTONIC, &t0);
		rc = convert(s, d, why, sizeof why);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		out("self-test: run %d %ld us\n", k, (long)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000));
	}
	IOSurfaceLock(d, kIOSurfaceLockReadOnly, NULL);
	uint8_t *y = IOSurfaceGetBaseAddressOfPlane(d, 0), *c = IOSurfaceGetBaseAddressOfPlane(d, 1);
	size_t yb = IOSurfaceGetBytesPerRowOfPlane(d, 0), cb = IOSurfaceGetBytesPerRowOfPlane(d, 1);
	out("self-test: rc %d %s, %ld us; Y(250,100)=%u CbCr=%u,%u (red: 54,99,255); Y(250,1000)=%u; Y(0,540)=%u\n", rc, why,
	    (long)((t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000), y[100 * yb + 250],
	    c[50 * cb + 250], c[50 * cb + 251], y[1000 * yb + 250], y[540 * yb + 0]);
	IOSurfaceUnlock(d, kIOSurfaceLockReadOnly, NULL);
	CFRelease(s);
	CFRelease(d);
}

__attribute__((constructor)) static void start(void) {
	int test = getenv("BBD_MIRROR_TEST") != NULL;
	if (getenv("BBD_MIRROR_COPY")) copy_rows = atoi(getenv("BBD_MIRROR_COPY"));
	if (getenv("BBD_MIRROR_ROWS")) rows_nearest = strcmp(getenv("BBD_MIRROR_ROWS"), "blend") != 0;
	if (strcmp(getprogname(), "backboardd") != 0 && !test) return;
	logfd = open("/var/tmp/bbd-mirror.log", O_WRONLY | O_CREAT | O_APPEND, 0666);
	out("\n=== %ld mirror hook loaded in %s pid %d\n", (long)time(NULL), getprogname(), getpid());
	if (test) dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_NOW);
	IOSurfaceRef probe = make_surface(16, 16, 'BGRA');
	uintptr_t isa = 0;
	if (probe && read_mem((uintptr_t)probe, &isa, 8)) surface_class = (Class)(isa & 0x0000000ffffffff8UL);
	if (probe) CFRelease(probe);
	out("IOSurface class %s\n", surface_class ? class_getName(surface_class) : "(none)");
	install();
	if (test) self_test();
}
