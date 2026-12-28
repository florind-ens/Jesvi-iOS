/* MIT. Double tap to lock (RedwoodDoubleTapLock.dylib, loaded into SpringBoard by the port's tweak loader): two quick
 * taps on an empty place of the lock screen or of the home screen turn the display off, as a press of the side button
 * does. It is the way back from Tap to Wake (userland/src/inject.c, tap_wakes()).
 *
 * A two-tap recognizer on the lock screen's view (CSCoverSheetViewController, which is Notification Centre too) and
 * on the home screen's (SBHomeScreenViewController). It only watches: every touch still reaches what it always
 * reached, and no other recognizer waits for this one. An app on screen gets its touches from the window server
 * itself, so nothing here sees those.
 *
 * "Empty" is decided for each of the two taps, from the view it lands on and the views around that one up to ours.
 * Not empty: a control; an icon, a widget, a notification, the media player, the passcode keys, a search field, an
 * open folder (by the names of their classes, obstacle()); and, whatever its class, a view smaller than half the
 * screen that has a tap or long-press recognizer of its own. Nor is the home screen while its icons jiggle.
 *
 * The lock is -[SpringBoard _simulateLockButtonPress]: display off from the lock screen, locked and off from the
 * home screen. What a double tap did is said on the console, the first 200 times:
 *   redwood: double tap to lock: lock screen: locks (on CSMainPageView)
 *   redwood: double tap to lock: home screen: no, not an empty place: SBIconView (on SBDockView)
 *
 * com.redwood.display / DoubleTapToLock (absent: on), read at each double tap.
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UIKit/UIGestureRecognizerSubclass.h>
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static CFStringRef const RWDomain = CFSTR("com.redwood.display");
static CFStringRef const RWDoubleTapKey = CFSTR("DoubleTapToLock");

/* the standard error, which is the console's for SpringBoard */
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void say(const char *format, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof(line), format, ap);
    va_end(ap);
    if (n > (int)sizeof(line) - 1) n = sizeof(line) - 1;
    if (n > 0) (void)write(2, line, (size_t)n);
}

static BOOL wanted(void)
{
    CFPreferencesAppSynchronize(RWDomain);
    CFPropertyListRef value = CFPreferencesCopyAppValue(RWDoubleTapKey, RWDomain);
    BOOL on = YES;
    if (value) {
        if (CFGetTypeID(value) == CFBooleanGetTypeID()) on = CFBooleanGetValue(value);
        CFRelease(value);
    }
    return on;
}

/*
 * What makes the place of a tap not empty: the class of the first such view from the one the tap landed on up to
 * (not including) the view our recognizer is on, or NULL.
 */
static const char *obstacle(UIView *hit, UIView *top)
{
    static const char *const names[] = {
        "IconView",                                                     /* an app, a folder, a widget on the home screen */
        "Widget", "Complication",                                       /* the lock screen's */
        "Cell", "Platter", "ShortLook", "LongLook", "Header", "CountIndicator", "Summary",      /* notifications */
        "MediaControls", "MRU", "NowPlaying", "Adjunct", "Activity",    /* the player, live activities, the Focus */
        "Passcode", "NumberPad", "Keypad", "Dialer",
        "Search", "Spotlight", "TextField", "TextView", "Keyboard",
        "FloatyFolder", "FolderBackground",                             /* an open folder: a tap beside it closes it */
        "QuickAction", "Button",
    };
    CGSize screen = UIScreen.mainScreen.bounds.size;

    for (UIView *view = hit; view != nil && view != top; view = view.superview) {
        const char *name = class_getName([view class]);
        CGSize size = view.bounds.size;

        if ([view isKindOfClass:UIControl.class]) return name;
        for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (strstr(name, names[i]) != NULL) return name;
        }
        if (size.width * size.height >= 0.5 * screen.width * screen.height) continue;
        for (UIGestureRecognizer *other in view.gestureRecognizers) {
            if (other.enabled && ([other isKindOfClass:UITapGestureRecognizer.class] ||
                [other isKindOfClass:UILongPressGestureRecognizer.class])) return name;
        }
    }
    return NULL;
}

/* -[[SBIconController sharedInstance].iconManager isEditing]: the icons jiggle, and a tap beside them ends that */
static BOOL icons_jiggle(void)
{
    SEL shared = sel_registerName("sharedInstance"), icon_manager = sel_registerName("iconManager");
    SEL editing = sel_registerName("isEditing");
    id cls = objc_getClass("SBIconController");
    id controller = [cls respondsToSelector:shared] ? ((id (*)(id, SEL))objc_msgSend)(cls, shared) : nil;
    id manager = [controller respondsToSelector:icon_manager] ? ((id (*)(id, SEL))objc_msgSend)(controller, icon_manager) : nil;

    return [manager respondsToSelector:editing] && ((BOOL (*)(id, SEL))objc_msgSend)(manager, editing);
}

static void press_lock(void)
{
    UIApplication *app = UIApplication.sharedApplication;
    SEL press = sel_registerName("_simulateLockButtonPress");

    if (![app respondsToSelector:press]) {
        say("redwood: double tap to lock: SpringBoard has no _simulateLockButtonPress: nothing done\n");
        return;
    }
    ((void (*)(id, SEL))objc_msgSend)(app, press);
}

@interface RWLockTaps : UITapGestureRecognizer <UIGestureRecognizerDelegate>
- (instancetype)initWithPlace:(const char *)place home:(BOOL)home;
@end

@implementation RWLockTaps {
    const char *_place;                 /* "lock screen", "home screen" */
    BOOL _home;
    const char *_on[2], *_spoiled[2];   /* the last two touches: the view's class, and what was in the way */
}

- (instancetype)initWithPlace:(const char *)place home:(BOOL)home
{
    if ((self = [super initWithTarget:nil action:NULL])) {
        _place = place;
        _home = home;
        self.numberOfTapsRequired = 2;
        self.cancelsTouchesInView = NO;
        self.delaysTouchesBegan = NO;
        self.delaysTouchesEnded = NO;
        self.delegate = self;
        [self addTarget:self action:@selector(tapped)];
    }
    return self;
}

/* every touch is taken, and judged: a double tap is then the last two */
- (BOOL)gestureRecognizer:(UIGestureRecognizer *)recognizer shouldReceiveTouch:(UITouch *)touch
{
    (void)recognizer;
    _on[0] = _on[1];
    _spoiled[0] = _spoiled[1];
    _on[1] = touch.view ? class_getName([touch.view class]) : "nothing";
    _spoiled[1] = obstacle(touch.view, self.view);
    /* (asked at each tap: the first tap beside jiggling icons ends the jiggling, and the second would find none) */
    if (_spoiled[1] == NULL && _home && icons_jiggle()) _spoiled[1] = "the icons jiggle";
    return YES;
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)recognizer
    shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)other
{
    (void)recognizer; (void)other;
    return YES;
}

/* it only watches */
- (BOOL)canPreventGestureRecognizer:(UIGestureRecognizer *)other { (void)other; return NO; }
- (BOOL)canBePreventedByGestureRecognizer:(UIGestureRecognizer *)other { (void)other; return NO; }

- (void)tapped
{
    static unsigned said;
    const char *spoiled = _spoiled[0] ? _spoiled[0] : _spoiled[1];
    const char *on = _on[1] ? _on[1] : "nothing";
    BOOL off = !wanted();

    if (self.state != UIGestureRecognizerStateEnded) return;
    if (said++ < 200) {
        if (off) say("redwood: double tap to lock: %s: no, it is switched off\n", _place);
        else if (spoiled != NULL) say("redwood: double tap to lock: %s: no, not an empty place: %s (on %s)\n", _place, spoiled, on);
        else say("redwood: double tap to lock: %s: locks (on %s)\n", _place, on);
    }
    if (!off && spoiled == NULL) press_lock();
}
@end

/* our recognizer on the view of every controller of this class, as soon as that view is made */
static void watch(const char *class_name, const char *place, BOOL home)
{
    Class cls = objc_getClass(class_name);
    SEL loaded = @selector(viewDidLoad);
    Method method = cls ? class_getInstanceMethod(cls, loaded) : NULL;

    if (method == NULL) {
        say("redwood: double tap to lock: no %s here: nothing on the %s\n", class_name, place);
        return;
    }
    __block IMP original = method_getImplementation(method);   /* the class's own, or the one it inherits */
    IMP ours = imp_implementationWithBlock(^(UIViewController *controller) {
        ((void (*)(id, SEL))original)(controller, loaded);
        [controller.view addGestureRecognizer:[[RWLockTaps alloc] initWithPlace:place home:home]];
        say("redwood: double tap to lock: watching the %s (%s)\n", place, class_getName([controller.view class]));
    });
    if (!class_addMethod(cls, loaded, ours, method_getTypeEncoding(method))) {
        original = method_setImplementation(method, ours);
    }
}

__attribute__((constructor)) static void double_tap_lock_start(void)
{
    watch("CSCoverSheetViewController", "lock screen", NO);
    watch("SBHomeScreenViewController", "home screen", YES);
}
