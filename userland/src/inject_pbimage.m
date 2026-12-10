/*
 * libredwood-pbimage.dylib: four fixes for the pictures PosterBoard makes (x1slte, 2026-12-08, -10).
 *
 * 1. Its picture of a view, drawn without Metal.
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
 * 2. Its snapshot files, replaced whole.
 *
 * PosterBoard ended with SIGBUS in ImageIO about ten seconds after one start in three. The thread is in
 * -[PBFPosterSnapshotter _lock_storeImage:definition:error:]: it saves a snapshot with -[PBUIImageEncoder
 * saveImage:error:] (CGImageDestinationCreateWithURL on the file itself, which empties the file and then
 * fills it) and reads it back through a mapping of the file (CPBitmapCreateMappedDataFromPath). Two
 * snapshotters that store the same file at the same time meet there: the second one's save empties the
 * file under the first one's mapping, and the first one's read of it faults. Two threads doing just that
 * in a test program fault within a few dozen rounds; on separate files they never do.
 *
 * The save now goes to a file of its own beside the snapshot and is renamed over it. A mapping made
 * before the rename keeps the file it was made of, whole, and one made after it sees the new one.
 *
 * 3. Its snapshot files, marked as what they hold.
 *
 * Settings > Wallpaper showed the current home-screen picture as plain magenta. PosterBoard's snapshots are
 * ATX files saved with kCGImagePropertyASTCPreTwiddle: ImageIO names their chunk "astc" and sets the twelfth
 * word of HEAD, meaning the blocks are already in the GPU's shuffled order. Here they are not: the blocks are
 * in plain row order (byte for byte what a Mac writes as "ASTC"). The GPU takes them as they are, but
 * ImageIO's own reader goes by the mark and draws magenta. So the saved file is marked as plain, before the
 * rename, and only if its block data has exactly the size of a plain 4x4 picture.
 *
 * 4. Its picture for the lock card in Settings, when that comes out white.
 *
 * Settings > Wallpaper showed the current lock screen as a blank white card. For it PosterBoard answers with
 * its SNAPSHOT_EDITING_CONFIRMATION picture, drawn when asked, and here that is white from edge to edge (why
 * is not known; the home card is made another way and is right). So a reply for the lock screen whose picture
 * is nothing but white gets the configuration's saved lock snapshot instead, drawn at the same size: the
 * wallpaper, without the clock. Any other picture is passed on as it is.
 *
 * Loaded through kern.exec_inject (the inject list in userland/build.sh: "/redwood/lib/libredwood-pbimage.dylib PosterBoard").
 */
#import <IOSurface/IOSurfaceObjC.h>
#import <IOSurface/IOSurfaceRef.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FRAMEWORK "/System/Library/PrivateFrameworks/PosterBoard.framework/PosterBoard"
#define PAPERBOARDUI "/System/Library/PrivateFrameworks/PaperBoardUI.framework/PaperBoardUI"
#define SERVICES "/System/Library/PrivateFrameworks/PosterBoardServices.framework/PosterBoardServices"

/* what this file uses of PBUIImageEncoder */
@protocol RedwoodImageEncoder
- (instancetype)initWithURL:(NSURL *)url format:(id)format;
- (NSURL *)url;
- (id)format;
@end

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

typedef id (*pbimage_save)(id, SEL, CGImageRef, NSError **);

static pbimage_save save_original;

/* a saved snapshot whose mark says "shuffled blocks" is marked as plain (the third fix above) */
static void
pbimage_mark_plain(const char *path)
{
	static _Atomic int said;
	uint8_t start[100], chunk[12];
	uint32_t head[21], length, held, plain = 0;
	off_t at = 8;
	int fd = open(path, O_RDWR | O_CLOEXEC);

	if (fd < 0) {
		return;
	}
	/* the signature, then the first chunk: HEAD, 21 words */
	if (pread(fd, start, sizeof(start), 0) == (ssize_t)sizeof(start) && memcmp(start, "AAPL\r\n\x1a\n", 8) == 0 &&
	    memcmp(start + 12, "HEAD", 4) == 0) {
		memcpy(head, start + 16, sizeof(head));
		/* ASTC 4x4, and marked as shuffled */
		if (head[4] == 0x93b0 && head[12] == 1 && head[6] <= 16384 && head[7] <= 16384) {
			plain = (head[6] + 3) / 4 * ((head[7] + 3) / 4) * 16;
		}
	}
	/* each chunk: length, name, body; the blocks' body begins with their size */
	while (plain != 0 && pread(fd, chunk, sizeof(chunk), at) == (ssize_t)sizeof(chunk)) {
		memcpy(&length, chunk, 4);
		memcpy(&held, chunk + 8, 4);
		if (memcmp(chunk + 4, "astc", 4) == 0) {
			const uint32_t none = 0;

			if (held == plain && length == plain + 4 && pwrite(fd, "ASTC", 4, at + 4) == 4 &&
			    pwrite(fd, &none, 4, 16 + 12 * 4) == 4 && atomic_fetch_add(&said, 1) == 0) {
				NSLog(@"redwood: snapshots are marked as holding plain ASTC blocks");
			}
			break;
		}
		at += 8 + (off_t)length;
	}
	(void)close(fd);
}

/* -[PBUIImageEncoder saveImage:error:]: the same save, into a file beside the snapshot, then renamed over it */
static id
pbimage_save_image(id<RedwoodImageEncoder> self, SEL _cmd, CGImageRef image, NSError **error)
{
	static _Atomic unsigned serial;
	static _Atomic int said;
	static NSMutableSet *storing;
	static dispatch_once_t once;
	NSURL *url = [self url], *beside;
	NSString *path;
	BOOL shared;
	id<RedwoodImageEncoder> twin;
	id result;

	if (![url isKindOfClass:[NSURL class]] || !url.isFileURL || url.lastPathComponent.length == 0) {
		return save_original(self, _cmd, image, error);
	}
	beside = [url.URLByDeletingLastPathComponent URLByAppendingPathComponent:
	    [NSString stringWithFormat:@".redwood-%d-%u-%@", (int)getpid(), atomic_fetch_add(&serial, 1), url.lastPathComponent]];
	twin = [(id<RedwoodImageEncoder>)[object_getClass(self) alloc] initWithURL:beside format:[self format]];
	if (beside == nil || twin == nil) {
		return save_original(self, _cmd, image, error);
	}
	dispatch_once(&once, ^{
		storing = [NSMutableSet new];
	});
	path = url.path;
	@synchronized(storing) {
		shared = [storing containsObject:path];
		if (!shared) {
			[storing addObject:path];
		}
	}
	if (shared && atomic_fetch_add(&said, 1) == 0) {
		NSLog(@"redwood: two saves of %@ at once: each one replaces the file whole", url.lastPathComponent);
	}
	result = save_original(twin, _cmd, image, error);
	if (result != nil) {
		pbimage_mark_plain(beside.fileSystemRepresentation);
	}
	if (result != nil && rename(beside.fileSystemRepresentation, url.fileSystemRepresentation) != 0) {
		if (error != NULL) {
			*error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
		}
		result = nil;
	}
	if (result == nil) {
		(void)unlink(beside.fileSystemRepresentation);
	}
	if (!shared) {
		@synchronized(storing) {
			[storing removeObject:path];
		}
	}
	if (result == twin) {
		return self;
	}
	return [result isEqual:beside] ? url : result;
}

static void
pbimage_hook_save(void)
{
	SEL selector = sel_registerName("saveImage:error:");
	Class class;
	Method method;

	(void)dlopen(PAPERBOARDUI, RTLD_LAZY);
	class = objc_getClass("PBUIImageEncoder");
	method = class != Nil ? pbimage_own_method(class, selector) : NULL;
	if (method == NULL || method_getNumberOfArguments(method) != 4 || method_getTypeEncoding(method)[0] != '@' ||
	    ![class instancesRespondToSelector:@selector(initWithURL:format:)] || ![class instancesRespondToSelector:@selector(url)] ||
	    ![class instancesRespondToSelector:@selector(format)]) {
		NSLog(@"redwood: PBUIImageEncoder is not as expected here, its saves are left alone");
		return;
	}
	save_original = (pbimage_save)method_setImplementation(method, (IMP)pbimage_save_image);
}

/* is the reply's picture nothing but white? */
static BOOL
pbimage_all_white(IOSurface *surface)
{
	const uint8_t *base;
	BOOL white = YES;

	if (surface.pixelFormat != 'BGRA' || [surface lockWithOptions:kIOSurfaceLockReadOnly seed:NULL] != 0) {
		return NO;
	}
	base = surface.baseAddress;
	for (NSInteger y = 0; y < surface.height && white; y++) {
		const uint32_t *row = (const uint32_t *)(base + y * surface.bytesPerRow);

		for (NSInteger x = 0; x < surface.width && white; x++) {
			white = row[x] == 0xffffffffu;
		}
	}
	(void)[surface unlockWithOptions:kIOSurfaceLockReadOnly seed:NULL];
	return white;
}

/* the configuration's saved lock snapshot: it lies beside the "contents" directory */
static NSURL *
pbimage_lock_snapshot(id path)
{
	SEL selector = sel_registerName("contentsURL");
	NSURL *contents;

	if (![path respondsToSelector:selector]) {
		return nil;
	}
	contents = [path valueForKey:@"contentsURL"];
	for (NSURL *file in [NSFileManager.defaultManager contentsOfDirectoryAtURL:contents.URLByDeletingLastPathComponent
	    includingPropertiesForKeys:nil options:0 error:NULL]) {
		if ([file.lastPathComponent hasPrefix:@"SNAPSHOT_SWITCHER_FULLQUALITY-"] && [file.pathExtension isEqualToString:@"atx"]) {
			return file;
		}
	}
	return nil;
}

/* a new surface of the size given, with the file's picture drawn into it */
static IOSurface *
pbimage_surface_of(NSURL *file, NSInteger width, NSInteger height)
{
	CGImageSourceRef source;
	CGImageRef image;
	CGColorSpaceRef space;
	CGContextRef context = NULL;
	CFPropertyListRef profile;
	IOSurface *surface;

	/* a file saved before the third fix would be drawn magenta */
	pbimage_mark_plain(file.fileSystemRepresentation);
	source = CGImageSourceCreateWithURL((__bridge CFURLRef)file, NULL);
	image = source != NULL ? CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
	if (source != NULL) {
		CFRelease(source);
	}
	if (image == NULL) {
		return nil;
	}
	space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	surface = [[IOSurface alloc] initWithProperties:@{
		IOSurfacePropertyKeyWidth : @(width),
		IOSurfacePropertyKeyHeight : @(height),
		IOSurfacePropertyKeyBytesPerElement : @4,
		IOSurfacePropertyKeyPixelFormat : @((uint32_t)'BGRA'),
	}];
	if (surface != nil && [surface lockWithOptions:0 seed:NULL] == 0) {
		context = CGBitmapContextCreate(surface.baseAddress, (size_t)width, (size_t)height, 8, (size_t)surface.bytesPerRow,
		    space, (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
		if (context != NULL) {
			CGContextDrawImage(context, CGRectMake(0, 0, width, height), image);
			CGContextRelease(context);
		}
		(void)[surface unlockWithOptions:0 seed:NULL];
	}
	if (context != NULL && (profile = CGColorSpaceCopyPropertyList(space)) != NULL) {
		IOSurfaceSetValue((__bridge IOSurfaceRef)surface, CFSTR("IOSurfaceColorSpace"), profile);
		CFRelease(profile);
	}
	CGColorSpaceRelease(space);
	CGImageRelease(image);
	return context != NULL ? surface : nil;
}

/* self and the result are untyped, so an init's ownership passes through as it is */
typedef void *(*pbimage_snapshot_init)(void *, SEL, void *, id, id, NSInteger, NSInteger);

static pbimage_snapshot_init snapshot_original;

/* -[PRSPosterSnapshot initWithIOSurface:...]: variant 0 is the lock screen (the fourth fix above) */
static void *
pbimage_snapshot(void *self, SEL _cmd, void *given, id switcher, id home, NSInteger variant, NSInteger type)
{
	static _Atomic int said;
	IOSurface *surface = (__bridge IOSurface *)given, *saved = nil;

	if (variant == 0 && switcher != nil && surface != nil && pbimage_all_white(surface)) {
		NSURL *file = pbimage_lock_snapshot(switcher);

		if (file != nil) {
			saved = pbimage_surface_of(file, surface.width, surface.height);
		}
		if (saved != nil && atomic_fetch_add(&said, 1) == 0) {
			NSLog(@"redwood: a white lock-screen picture was replaced by the saved lock snapshot");
		}
	}
	return snapshot_original(self, _cmd, saved != nil ? (__bridge void *)saved : given, switcher, home, variant, type);
}

static void
pbimage_hook_lock_card(void)
{
	SEL selector = sel_registerName("initWithIOSurface:switcherConfigurationPath:homeScreenConfigurationPath:variant:configurationType:");
	Class class;
	Method method;

	(void)dlopen(SERVICES, RTLD_LAZY);
	class = objc_getClass("PRSPosterSnapshot");
	method = class != Nil ? pbimage_own_method(class, selector) : NULL;
	if (method == NULL || method_getNumberOfArguments(method) != 7 || method_getTypeEncoding(method)[0] != '@') {
		NSLog(@"redwood: PRSPosterSnapshot is not as expected here, its pictures are left alone");
		return;
	}
	snapshot_original = (pbimage_snapshot_init)method_setImplementation(method, (IMP)pbimage_snapshot);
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
	pbimage_hook_save();
	pbimage_hook_lock_card();
}
