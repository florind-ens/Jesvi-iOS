/*
 * libredwood-xr10.dylib: extended-range layer formats asked for as ordinary BGRA (x1slte, 2026-12-08).
 *
 * AegirPoster (the Astronomy wallpaper) ended with an uncaught exception at every launch, twice every ten
 * seconds while the wallpapers were prewarmed: "CAMetalLayerInvalid: unsupported extended range format",
 * thrown under -[CAMetalLayer setPixelFormat:] (QuartzCore 0x1882a3d38, called from ClockKitUI). That method
 * turns the ten-bit XR formats (MTLPixelFormat 550 to 555) into the surface codes 'b3a8', 'w40a' and 'w30r',
 * and its check (0x18836880c) raises unless the device answers YES to -supportsExtendedXR10Formats. This
 * port's device answers NO, and has to: the kernel makes a surface of those codes as plain BGRA of the same
 * geometry (MiniIOSurface.cpp), so src/redwooddrawable.m refuses a ten-bit texture over one.
 *
 * So the process is given what the surface would have been anyway. The three places a pixel format is
 * written -- the layer, a render pipeline's colour attachment, a texture descriptor -- take BGRA8Unorm for
 * 550, 552 and 554 and BGRA8Unorm_sRGB for their _sRGB twins 551, 553 and 555. Colours inside 0 to 1 are
 * the same; what is lost is the range beyond 1, which this panel path does not show.
 *
 * What was replaced is written once a kind to /var/tmp/xr10.<process>.<pid>.txt (at most eight lines).
 *
 * Loaded through kern.exec_inject (the inject list in userland/build.sh: "/redwood/lib/libredwood-xr10.dylib AegirPoster").
 */
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*xr10_setter)(id, SEL, unsigned long);

static xr10_setter layer_set, attachment_set, texture_set;
static _Atomic int said;

static void
xr10_say(const char *text)
{
	char path[128];
	int fd;

	if (atomic_fetch_add(&said, 1) >= 8) {
		return;
	}
	snprintf(path, sizeof(path), "/var/tmp/xr10.%s.%d.txt", getprogname(), (int)getpid());
	fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		(void)write(fd, text, strlen(text));
		close(fd);
	}
}

static unsigned long
xr10_served(const char *where, unsigned long format)
{
	unsigned long served;
	char line[96];

	switch (format) {
	case 550: case 552: case 554:
		served = 80;            /* MTLPixelFormatBGRA8Unorm */
		break;
	case 551: case 553: case 555:
		served = 81;            /* MTLPixelFormatBGRA8Unorm_sRGB */
		break;
	default:
		return format;
	}
	snprintf(line, sizeof(line), "%s: pixel format %lu asked, %lu set\n", where, format, served);
	xr10_say(line);
	return served;
}

static void
xr10_layer(id self, SEL _cmd, unsigned long format)
{
	layer_set(self, _cmd, xr10_served("layer", format));
}

static void
xr10_attachment(id self, SEL _cmd, unsigned long format)
{
	attachment_set(self, _cmd, xr10_served("pipeline attachment", format));
}

static void
xr10_texture(id self, SEL _cmd, unsigned long format)
{
	texture_set(self, _cmd, xr10_served("texture descriptor", format));
}

static void
xr10_hook(const char *class_name, xr10_setter *original, xr10_setter replacement)
{
	Class class = objc_getClass(class_name);
	Method method = class != Nil ? class_getInstanceMethod(class, sel_registerName("setPixelFormat:")) : NULL;
	char line[96];

	if (method == NULL) {
		snprintf(line, sizeof(line), "%s has no setPixelFormat: here, left alone\n", class_name);
		xr10_say(line);
		return;
	}
	*original = (xr10_setter)method_setImplementation(method, (IMP)replacement);
}

__attribute__((constructor))
static void
xr10_start(void)
{
	xr10_hook("CAMetalLayer", &layer_set, xr10_layer);
	xr10_hook("MTLRenderPipelineColorAttachmentDescriptorInternal", &attachment_set, xr10_attachment);
	xr10_hook("MTLTextureDescriptorInternal", &texture_set, xr10_texture);
}
