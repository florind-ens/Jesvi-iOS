/* MIT. Show FPS (Settings > Developer > Show FPS, userland/src/promotion_settings.m): a small counter at the top
 * of the screen, over everything, drawn by SpringBoard (RedwoodFPS.dylib, loaded there by the port's tweak loader).
 *
 *   "112 / 120"   frames the display showed in the last second / the frame rate iOS runs at
 *
 * The first number is real output, not this process's own drawing: the display driver's shown surface
 * (sysctl kern.redwood_fb_shown_sid) changes with every frame the window server puts on the panel, whoever drew it.
 * It is read once per tick of a display link on a thread of its own, so a busy SpringBoard does not lose frames.
 * The second is UIScreen's maximumFramesPerSecond: 120 with ProMotion on, 60 with it off (userland/src/promotion.h).
 * A still screen shows 0 or 1 (the counter's own redraw). Off (the default) costs nothing: no window, no link.
 *
 * com.redwood.display / ShowFPS (absent: off); com.redwood.display.fps on a change.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <CoreFoundation/CoreFoundation.h>
#include <notify.h>
#include <sys/sysctl.h>

static CFStringRef const RWDomain = CFSTR("com.redwood.display");
static CFStringRef const RWShowFPSKey = CFSTR("ShowFPS");
static const char *const RWShowFPSChanged = "com.redwood.display.fps";

/* Touches go through it to whatever is underneath. */
@interface RWFPSWindow : UIWindow
@end

@implementation RWFPSWindow
- (BOOL)_ignoresHitTest { return YES; }
- (BOOL)canBecomeKeyWindow { return NO; }
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event { (void)point; (void)event; return nil; }
@end

@interface RWFPSMeter : NSObject
@end

@implementation RWFPSMeter {
    RWFPSWindow *_window;
    UILabel *_label;
    NSThread *_thread;
    CADisplayLink *_link;
    unsigned _sid, _frames;
    BOOL _counted;
    CFTimeInterval _since;
}

- (BOOL)showing { return _window != nil; }

/* NO: SpringBoard has no window scene yet (it is still starting) */
- (BOOL)show
{
    if (_window) return YES;
    UIWindowScene *scene = nil;
    for (UIScene *candidate in UIApplication.sharedApplication.connectedScenes) {
        if ([candidate isKindOfClass:UIWindowScene.class]) { scene = (UIWindowScene *)candidate; break; }
    }
    if (!scene) return NO;
    _window = [[RWFPSWindow alloc] initWithWindowScene:scene];
    _window.frame = CGRectMake(6, 46, 76, 18);              /* under the left half of the status bar */
    _window.windowLevel = UIWindowLevelStatusBar + 100000;
    _window.userInteractionEnabled = NO;
    _window.backgroundColor = UIColor.clearColor;
    _label = [[UILabel alloc] initWithFrame:_window.bounds];
    _label.font = [UIFont monospacedDigitSystemFontOfSize:11 weight:UIFontWeightSemibold];
    _label.textColor = UIColor.whiteColor;
    _label.textAlignment = NSTextAlignmentCenter;
    _label.backgroundColor = [UIColor colorWithWhite:0 alpha:0.6];
    _label.layer.cornerRadius = 9;
    _label.layer.masksToBounds = YES;
    _label.text = [NSString stringWithFormat:@"– / %ld", (long)UIScreen.mainScreen.maximumFramesPerSecond];
    [_window addSubview:_label];
    _window.hidden = NO;
    _thread = [[NSThread alloc] initWithTarget:self selector:@selector(count) object:nil];
    _thread.name = @"redwood.fps";
    _thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [_thread start];
    return YES;
}

- (void)hide
{
    [_thread cancel];
    _thread = nil;
    _window.hidden = YES;
    _window = nil;
    _label = nil;
}

/* the counting thread: a display link at the screen's full rate, until -hide cancels the thread */
- (void)count
{
    @autoreleasepool {
        NSThread *thread = NSThread.currentThread;
        size_t size = sizeof(_sid);
        _counted = sysctlbyname("kern.redwood_fb_shown_sid", &_sid, &size, NULL, 0) == 0;
        _frames = 0;
        _since = CACurrentMediaTime();
        _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
        _link.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
        [_link addToRunLoop:NSRunLoop.currentRunLoop forMode:NSDefaultRunLoopMode];
        while (!thread.cancelled) {
            @autoreleasepool {
                [NSRunLoop.currentRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.25]];
            }
        }
        [_link invalidate];
        _link = nil;
    }
}

- (void)tick:(CADisplayLink *)link
{
    (void)link;
    unsigned sid = 0;
    size_t size = sizeof(sid);
    CFTimeInterval now = CACurrentMediaTime();
    if (_counted && sysctlbyname("kern.redwood_fb_shown_sid", &sid, &size, NULL, 0) == 0 && sid != _sid) {
        _sid = sid;
        _frames++;
    }
    if (now - _since < 1) return;
    unsigned shown = (unsigned)(_frames / (now - _since) + 0.5);
    BOOL counted = _counted;
    _frames = 0;
    _since = now;
    dispatch_async(dispatch_get_main_queue(), ^{
        long rate = (long)UIScreen.mainScreen.maximumFramesPerSecond;
        NSString *text = counted ? [NSString stringWithFormat:@"%u / %ld", shown, rate] : [NSString stringWithFormat:@"– / %ld", rate];
        if (self->_label && ![self->_label.text isEqualToString:text]) self->_label.text = text;
    });
}
@end

static BOOL wanted(void)
{
    CFPreferencesAppSynchronize(RWDomain);
    CFPropertyListRef value = CFPreferencesCopyAppValue(RWShowFPSKey, RWDomain);
    BOOL on = NO;
    if (value) {
        if (CFGetTypeID(value) == CFBooleanGetTypeID()) on = CFBooleanGetValue(value);
        CFRelease(value);
    }
    return on;
}

/* main queue: the counter as the saved setting has it; while SpringBoard is starting, tried again for a minute */
static void apply(unsigned attempt)
{
    static RWFPSMeter *meter;
    if (!meter) meter = [RWFPSMeter new];
    if (!wanted()) {
        if (meter.showing) [meter hide];
    } else if (![meter show] && attempt < 60) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ apply(attempt + 1); });
    }
}

__attribute__((constructor)) static void fps_overlay_start(void)
{
    static int token;
    notify_register_dispatch(RWShowFPSChanged, &token, dispatch_get_main_queue(), ^(int unused) { (void)unused; apply(0); });
    dispatch_async(dispatch_get_main_queue(), ^{ apply(0); });
}
