/*
 * libredwood-pbimage.dylib: PosterBoard's picture of a view, drawn without Metal (x1slte, 2026-12-08).
 *
 * PosterBoard ended with "-[__NSPlaceholderDictionary initWithObjects:forKeys:count:]: attempt to insert
 * nil object from objects[1]" when a wallpaper was opened in the picker. The dictionary is CARenderer's
 * options in -_imageForView: (PosterBoard.framework 0x1c0a0f8fc in 20F66, sent from a rendering-completion
 * block at 0x1c0a0f8b4): the method takes MTLCreateSystemDefaultDevice(), makes a BGRA texture over an
 * IOSurface the size of the view's layer, and puts [device newCommandQueue] into that dictionary without
 * looking at it. PosterBoard is one of the processes this port keeps without a Metal device
 * (redwood_graphics_policy.h), so the device is nil, the queue is nil, and the dictionary aborts.
 *
 * While the process has no device, the picture is made by CoreGraphics instead: the view's layer tree
 * rendered into a bitmap of the same size and scale. What only the render server can draw (a hosted
 * layer, a filter) is missing from it; the picture is the home-screen preview, and PosterBoard goes on.
 * With a device the method is Apple's own again.
 *
 * Loaded through kern.exec_inject (the inject list in userland/build.sh: "/redwood/lib/libredwood-pbimage.dylib PosterBoard").
 */
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <objc/runtime.h>

#define FRAMEWORK "/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard"

typedef UIImage *(*pbimage_method)(id, SEL, UIView *);

static pbimage_method original;

static UIImage *
pbimage_for_view(id self, SEL _cmd, UIView *view)
{
	static dispatch_once_t once;
	static BOOL metal;
	UIGraphicsImageRendererFormat *format;
	UIGraphicsImageRenderer *renderer;
	CALayer *layer;
	CGRect bounds;

	dispatch_once(&once, ^{
		metal = MTLCreateSystemDefaultDevice() != nil;
		if (!metal) {
			NSLog(@"redwood: no Metal device in this process: view pictures are drawn by CoreGraphics");
		}
	});
	if (metal || ![view isKindOfClass:[UIView class]]) {
		return original(self, _cmd, view);
	}
	[view layoutIfNeeded];
	[CATransaction flush];
	layer = view.layer;
	bounds = layer.bounds;
	if (bounds.size.width < 1 || bounds.size.height < 1) {
		return [UIImage new];
	}
	format = [UIGraphicsImageRendererFormat preferredFormat];
	format.scale = layer.contentsScale > 0 ? layer.contentsScale : 1;
	format.opaque = NO;
	renderer = [[UIGraphicsImageRenderer alloc] initWithBounds:bounds format:format];
	return [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
		[layer renderInContext:context.CGContext];
	}];
}

/* the method among `class`'s own (not inherited) ones */
static Method
pbimage_own_method(Class class, SEL selector)
{
	unsigned count = 0;
	Method *methods = class_copyMethodList(class, &count);
	Method found = NULL;

	for (unsigned i = 0; i < count && found == NULL; i++) {
		if (method_getName(methods[i]) == selector) {
			found = methods[i];
		}
	}
	free(methods);
	return found;
}

__attribute__((constructor))
static void
pbimage_start(void)
{
	SEL selector = sel_registerName("_imageForView:");
	unsigned count = 0;
	const char **names;

	(void)dlopen(FRAMEWORK, RTLD_LAZY);
	names = objc_copyClassNamesForImage(FRAMEWORK, &count);
	for (unsigned i = 0; i < count && original == NULL; i++) {
		Class class = objc_getClass(names[i]);
		Method method = class != Nil ? pbimage_own_method(class, selector) : NULL;

		if (method == NULL && class != Nil) {
			method = pbimage_own_method(object_getClass(class), selector);
		}
		if (method != NULL && method_getNumberOfArguments(method) == 3 && method_getTypeEncoding(method)[0] == '@') {
			original = (pbimage_method)method_setImplementation(method, (IMP)pbimage_for_view);
			NSLog(@"redwood: %s's _imageForView: has a CoreGraphics fallback", names[i]);
		}
	}
	free(names);
	if (original == NULL) {
		NSLog(@"redwood: no _imageForView: in PosterBoard.framework, nothing changed");
	}
}
