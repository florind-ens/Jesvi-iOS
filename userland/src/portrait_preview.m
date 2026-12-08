/*
 * Portrait's preview on the S20 (mediaserverd, linked into libredwood-media). In Portrait, CMCapture feeds the
 * camera's Preview output straight into a BWPixelTransferNode "Preview Scaler" that rotates 90 degrees; on the S20
 * every one of its transfers fails (BWDroppedSample reason PixelTransferFailure) and the preview freezes, while
 * Photo's identical scaler, fed through BWSynchronizerNode, works. Once a node has failed a transfer, its frames are
 * rotated here instead (VTPixelRotationSession, software) and emitted on the node's output. Tested 2026-12-08:
 * preview upright and moving, a Portrait photo saved, over 1,200 frames rotated without an error.
 * (There is no blur: the phone has no depth source, and the iPhone X's Vision segmentation models are not in the
 * image.)
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <unistd.h>

static void say(NSString *s) {
    NSString *l = [NSString stringWithFormat:@"redwood: portrait: %@\n", s];
    const char *c = l.UTF8String; write(2, c, strlen(c));
}

static IMP o_render, o_dropped;
static NSHashTable *failed;                 /* nodes seen failing */
static __thread void *current_node;         /* the node whose render is running on this thread */

static int ivar_int(id obj, const char *name) {
    Ivar iv = class_getInstanceVariable([obj class], name);
    return iv ? *(int *)((char *)(__bridge void *)obj + ivar_getOffset(iv)) : 0;
}

struct fallback { VTPixelRotationSessionRef rot; VTPixelTransferSessionRef xfer; CVPixelBufferPoolRef pool; int w, h, deg; OSType fmt; long frames, errors; };
static NSMapTable *states;                  /* node -> NSValue(struct fallback *) */

static struct fallback *state_for(id node, int w, int h, OSType fmt, int deg) {
    struct fallback *st = [[states objectForKey:node] pointerValue];
    if (st && (st->w != w || st->h != h || st->fmt != fmt || st->deg != deg)) {
        if (st->pool) CVPixelBufferPoolRelease(st->pool);
        st->pool = NULL;
    }
    if (!st) {
        st = calloc(1, sizeof(*st));
        VTPixelRotationSessionCreate(NULL, &st->rot);
        VTPixelTransferSessionCreate(NULL, &st->xfer);
        [states setObject:[NSValue valueWithPointer:st] forKey:node];
    }
    if (!st->pool) {
        NSDictionary *a = @{(id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h),
            (id)kCVPixelBufferPixelFormatTypeKey: @(fmt), (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        CVPixelBufferPoolCreate(NULL, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferPoolMinimumBufferCountKey: @6},
            (__bridge CFDictionaryRef)a, &st->pool);
        CFStringRef r = deg == 90 ? kVTRotation_CW90 : deg == 180 ? kVTRotation_180 : deg == 270 ? kVTRotation_CCW90 : kVTRotation_0;
        VTSessionSetProperty(st->rot, kVTPixelRotationPropertyKey_Rotation, r);
        st->w = w; st->h = h; st->fmt = fmt; st->deg = deg;
        say([NSString stringWithFormat:@"%@: fallback set up: %dx%d %.4s, rotation %d", node, w, h, (char *)&fmt, deg]);
    }
    return st;
}

static BOOL render_ourselves(id node, CMSampleBufferRef sb) {
    CVImageBufferRef in = CMSampleBufferGetImageBuffer(sb);
    if (!in) return NO;
    int deg = ivar_int(node, "_liveRotationDegrees") % 360; if (deg < 0) deg += 360;
    int ow = ivar_int(node, "_outputWidth"), oh = ivar_int(node, "_outputHeight");
    size_t iw = CVPixelBufferGetWidth(in), ih = CVPixelBufferGetHeight(in);
    size_t rw = (deg == 90 || deg == 270) ? ih : iw, rh = (deg == 90 || deg == 270) ? iw : ih;
    if (ow <= 0 || oh <= 0) { ow = (int)rw; oh = (int)rh; }
    OSType fmt = CVPixelBufferGetPixelFormatType(in);
    struct fallback *st = state_for(node, ow, oh, fmt, deg);
    CVPixelBufferRef out = NULL;
    if (CVPixelBufferPoolCreatePixelBuffer(NULL, st->pool, &out) != kCVReturnSuccess || !out) return NO;
    OSStatus e;
    if ((size_t)ow == rw && (size_t)oh == rh) {
        e = deg ? VTPixelRotationSessionRotateImage(st->rot, in, out) : VTPixelTransferSessionTransferImage(st->xfer, in, out);
    } else {
        CVPixelBufferRef mid = NULL;
        CVPixelBufferCreate(NULL, rw, rh, fmt, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &mid);
        e = deg ? VTPixelRotationSessionRotateImage(st->rot, in, mid) : VTPixelTransferSessionTransferImage(st->xfer, in, mid);
        if (!e) e = VTPixelTransferSessionTransferImage(st->xfer, mid, out);
        if (mid) CFRelease(mid);
    }
    if (e) {
        if (st->errors++ < 5) say([NSString stringWithFormat:@"%@: our rotation failed too: %d", node, (int)e]);
        CFRelease(out);
        return NO;
    }
    CMSampleTimingInfo timing; CMSampleBufferGetSampleTimingInfo(sb, 0, &timing);
    CMVideoFormatDescriptionRef fd = NULL; CMVideoFormatDescriptionCreateForImageBuffer(NULL, out, &fd);
    CMSampleBufferRef osb = NULL;
    CMSampleBufferCreateReadyWithImageBuffer(NULL, out, fd, &timing, &osb);
    BOOL ok = osb != NULL;
    if (osb) {
        CMPropagateAttachments(sb, osb);
        id output = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("output"));
        ((void (*)(id, SEL, id))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), (__bridge id)osb);
        if (++st->frames == 1 || st->frames % 300 == 0)
            say([NSString stringWithFormat:@"%@: %ld frames rotated here (%dx%d -> %dx%d, %d degrees)", node, st->frames,
                (int)iw, (int)ih, ow, oh, deg]);
        CFRelease(osb);
    }
    if (fd) CFRelease(fd);
    CFRelease(out);
    return ok;
}

static void h_render(id node, SEL sel, id sbuf, id input) {
    BOOL known; @synchronized (failed) { known = [failed containsObject:node]; }
    if (known) {
        BOOL done = NO;
        @try { done = render_ourselves(node, (__bridge CMSampleBufferRef)sbuf); }
        @catch (NSException *e) { say([NSString stringWithFormat:@"exception %@ %@", e.name, e.reason]); }
        if (done) return;
    }
    void *saved = current_node; current_node = (__bridge void *)node;
    ((void (*)(id, SEL, id, id))o_render)(node, sel, sbuf, input);
    current_node = saved;
}

/* A transfer failure inside the node's render: remember the node; its next frames come from us. */
static void h_dropped(id out, SEL sel, id sample) {
    void *node = current_node;
    if (node) {
        NSString *reason = nil; id owner = nil;
        @try { reason = [sample valueForKey:@"reason"]; owner = ((id (*)(id, SEL))objc_msgSend)(out, sel_registerName("node")); } @catch (id e) {}
        if ((__bridge void *)owner == node && [reason isEqual:@"PixelTransferFailure"]) {
            id n = (__bridge id)node;
            BOOL first; @synchronized (failed) { first = ![failed containsObject:n]; [failed addObject:n]; }
            if (first) say([NSString stringWithFormat:@"%@ failed a transfer (rotation %d); its frames are rotated here from now on",
                n, ivar_int(n, "_liveRotationDegrees")]);
        }
    }
    ((void (*)(id, SEL, id))o_dropped)(out, sel, sample);
}

static void install(void) {
    Class c = objc_getClass("BWPixelTransferNode");
    if (!c) { dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_global_queue(0, 0), ^{ install(); }); return; }
    failed = [NSHashTable weakObjectsHashTable]; states = [NSMapTable weakToStrongObjectsMapTable];
    Method m = class_getInstanceMethod(c, sel_registerName("renderSampleBuffer:forInput:"));
    Method d = class_getInstanceMethod(objc_getClass("BWNodeOutput"), sel_registerName("emitDroppedSample:"));
    if (!m || !d) { say(@"methods not found; nothing done"); return; }
    o_render = method_setImplementation(m, (IMP)h_render);
    o_dropped = method_setImplementation(d, (IMP)h_dropped);
    say(@"installed (BWPixelTransferNode fallback for failed transfers)");
}

__attribute__((constructor)) static void init(void) {
    if (strcmp(getprogname(), "mediaserverd")) return;
    install();
}
