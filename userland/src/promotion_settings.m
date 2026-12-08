/* MIT. Two switches of this port in Settings, loaded only in Preferences by the port's tweak loader
 * (RedwoodProMotion.dylib):
 *
 *   Display & Brightness > ProMotion   120 or 60 frames a second. A boolean in com.redwood.display / ProMotion
 *                                      (absent: on), then com.redwood.display.promotion; the window server restarts
 *                                      with the new frame clock (userland/src/promotion.h). Only shown when the panel
 *                                      runs a 120 Hz mode (boot-arg fb_mode 1 or 3).
 *   Developer > Show FPS               com.redwood.display / ShowFPS (absent: off), then com.redwood.display.fps;
 *                                      SpringBoard draws the counter (userland/src/fps_overlay.m).
 */
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/sysctl.h>

/* Small declarations for the runtime API; no extracted Apple headers. The classes are only named as types
 * and looked up by name at run time, so the library links against nothing private. */
@interface PSSpecifier : NSObject
+ (instancetype)preferenceSpecifierNamed:(NSString *)name target:(id)target
    set:(SEL)set get:(SEL)get detail:(Class)detail cell:(NSInteger)cell edit:(Class)edit;
- (id)propertyForKey:(NSString *)key;
- (void)setProperty:(id)value forKey:(NSString *)key;
@end

@interface PSListController : UIViewController
- (void)reloadSpecifiers;
@end

static CFStringRef const RWDomain = CFSTR("com.redwood.display");
static CFStringRef const RWProMotionKey = CFSTR("ProMotion");
static CFStringRef const RWShowFPSKey = CFSTR("ShowFPS");
static const char *const RWProMotionChanged = "com.redwood.display.promotion";
static const char *const RWShowFPSChanged = "com.redwood.display.fps";

static BOOL saved_switch(CFStringRef key, BOOL otherwise)
{
    CFPreferencesAppSynchronize(RWDomain);
    CFPropertyListRef value = CFPreferencesCopyAppValue(key, RWDomain);
    BOOL on = otherwise;
    if (value) {
        if (CFGetTypeID(value) == CFBooleanGetTypeID()) on = CFBooleanGetValue(value);
        CFRelease(value);
    }
    return on;
}

static void save_switch(CFStringRef key, BOOL on, const char *changed)
{
    CFPreferencesSetAppValue(key, on ? kCFBooleanTrue : kCFBooleanFalse, RWDomain);
    CFPreferencesAppSynchronize(RWDomain);
    notify_post(changed);
}

/* The panel scans 120 times a second in the boot modes 1 (1080x2400) and 3 (720x1600) only. */
static BOOL panel_runs_120(void)
{
    char arguments[1024] = "";
    size_t size = sizeof(arguments) - 1;
    if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) return NO;
    const char *mode = strstr(arguments, "fb_mode=");
    return mode && (mode == arguments || mode[-1] == ' ') && (mode[8] == '1' || mode[8] == '3') &&
        (mode[9] == ' ' || mode[9] == 0);
}

/* The switches' target: one object for the life of Preferences (specifiers keep their target unretained). */
@interface RWDisplaySwitches : NSObject
@property (weak) PSListController *displayController;
@end

@implementation RWDisplaySwitches
- (NSNumber *)promotionEnabled:(PSSpecifier *)specifier
{
    (void)specifier;
    return @(saved_switch(RWProMotionKey, YES));
}
/* The frame clock changes with a restart of the window server, which takes the Home Screen and the open apps
 * with it: asked first, as Display Zoom does. */
- (void)setPromotionEnabled:(NSNumber *)value specifier:(PSSpecifier *)specifier
{
    (void)specifier;
    BOOL on = value.boolValue;
    PSListController *controller = self.displayController;
    if (on == saved_switch(RWProMotionKey, YES)) return;
    if (!controller) {
        save_switch(RWProMotionKey, on, RWProMotionChanged);
        return;
    }
    UIAlertController *alert = [UIAlertController
        alertControllerWithTitle:on ? @"Turn On ProMotion?" : @"Turn Off ProMotion?"
        message:@"The Home Screen restarts to change the frame rate. Open apps will close."
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
        handler:^(UIAlertAction *action) { (void)action; [controller reloadSpecifiers]; }]];
    [alert addAction:[UIAlertAction actionWithTitle:@"Restart" style:UIAlertActionStyleDefault
        handler:^(UIAlertAction *action) { (void)action; save_switch(RWProMotionKey, on, RWProMotionChanged); }]];
    [controller presentViewController:alert animated:YES completion:nil];
}
- (NSNumber *)showFPS:(PSSpecifier *)specifier
{
    (void)specifier;
    return @(saved_switch(RWShowFPSKey, NO));
}
- (void)setShowFPS:(NSNumber *)value specifier:(PSSpecifier *)specifier
{
    (void)specifier;
    save_switch(RWShowFPSKey, value.boolValue, RWShowFPSChanged);
}
@end

static RWDisplaySwitches *switches(void)
{
    static RWDisplaySwitches *target;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ target = [RWDisplaySwitches new]; });
    return target;
}

/* PSListController's table helpers consult its backing array as well as the
 * getter. Resolve the ivar by name, never by a private-layout offset. */
static void store_specifiers(id controller, NSArray *items)
{
    Ivar ivar = class_getInstanceVariable(NSClassFromString(@"PSListController"), "_specifiers");
    if (ivar && ivar_getTypeEncoding(ivar)[0] == '@') {
        object_setIvarWithStrongDefault(controller, ivar, items);
    }
}

/* base with a group of one switch put in front of the specifier `before` (or at `otherwise` without it) */
static NSArray *with_switch(id controller, NSArray *base, NSString *identifier, NSString *name, NSString *footer,
    SEL get, SEL set, BOOL preset, NSString *before, NSUInteger otherwise)
{
    Class specifier = NSClassFromString(@"PSSpecifier");
    if (![base isKindOfClass:NSArray.class] || !specifier) return base;
    NSUInteger index = MIN(otherwise, base.count);
    for (NSUInteger i = 0; i < base.count; i++) {
        if (![base[i] respondsToSelector:@selector(propertyForKey:)]) continue;
        NSString *existing = [(PSSpecifier *)base[i] propertyForKey:@"id"];
        if ([existing isEqual:identifier]) return base;
        if (before && [existing isEqual:before]) index = i;
    }
    PSSpecifier *group = [specifier preferenceSpecifierNamed:nil target:nil set:NULL get:NULL detail:Nil cell:0 edit:Nil];
    [group setProperty:[identifier stringByAppendingString:@"_GROUP"] forKey:@"id"];
    [group setProperty:footer forKey:@"footerText"];
    PSSpecifier *row = [specifier preferenceSpecifierNamed:name target:switches() set:set get:get detail:Nil cell:6 edit:Nil];
    [row setProperty:identifier forKey:@"id"];
    [row setProperty:@(preset) forKey:@"default"];
    NSMutableArray *items = [base mutableCopy];
    [items insertObjects:@[group, row] atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(index, 2)]];
    store_specifiers(controller, items);
    return items;
}

static NSArray *(*original_display)(id, SEL);
static NSArray *(*original_developer)(id, SEL);

/* Display & Brightness: ProMotion in front of Auto-Lock's group (LOCK_WAKE_GROUP), or last */
static NSArray *display_specifiers(PSListController *self, SEL cmd)
{
    NSArray *base = original_display(self, cmd);
    if (!panel_runs_120()) return base;
    switches().displayController = self;
    return with_switch(self, base, @"REDWOOD_PROMOTION", @"ProMotion",
        @"ProMotion shows up to 120 frames per second. Turn it off to limit the display to 60 frames per second, which runs cooler and uses less battery.",
        @selector(promotionEnabled:), @selector(setPromotionEnabled:specifier:), YES, @"LOCK_WAKE_GROUP", NSUIntegerMax);
}

/* Developer: Show FPS, first on the page */
static NSArray *developer_specifiers(PSListController *self, SEL cmd)
{
    return with_switch(self, original_developer(self, cmd), @"REDWOOD_SHOW_FPS", @"Show FPS",
        @"Shows the frames the display showed in the last second, and the frame rate iOS is running at (60 or 120), at the top of the screen.",
        @selector(showFPS:), @selector(setShowFPS:specifier:), NO, nil, 0);
}

static void refresh(UIViewController *controller, Class page, unsigned depth)
{
    if (!controller || depth > 16) return;
    if ([controller isKindOfClass:page] && [controller respondsToSelector:@selector(reloadSpecifiers)]) {
        [(PSListController *)controller reloadSpecifiers];
        return;
    }
    for (UIViewController *child in controller.childViewControllers) refresh(child, page, depth + 1);
    refresh(controller.presentedViewController, page, depth + 1);
}

/* 1: -specifiers of the page's class goes through `replacement` now (and a page already open has it) */
static BOOL hook(const char *name, IMP replacement, NSArray *(**original)(id, SEL))
{
    Class page = objc_getClass(name);
    if (!page) return NO;
    Method method = class_getInstanceMethod(page, @selector(specifiers));
    char type[16] = {0};
    if (!method || method_getNumberOfArguments(method) != 2) return NO;
    method_getReturnType(method, type, sizeof(type));
    if (type[0] != '@') return NO;
    *original = (void *)method_getImplementation(method);
    if (!class_addMethod(page, @selector(specifiers), replacement, method_getTypeEncoding(method))) {
        method_setImplementation(class_getInstanceMethod(page, @selector(specifiers)), replacement);
    }
    for (UIScene *scene in UIApplication.sharedApplication.connectedScenes) {
        if (![scene isKindOfClass:UIWindowScene.class]) continue;
        for (UIWindow *window in ((UIWindowScene *)scene).windows) refresh(window.rootViewController, page, 0);
    }
    return YES;
}

static BOOL display_hooked, developer_hooked;

/* The pages' classes arrive with their bundles, when a page is first opened. */
static void install(void)
{
    if (!display_hooked) display_hooked = hook("DBSSettingsController", (IMP)display_specifiers, &original_display);
    if (!developer_hooked) developer_hooked = hook("DTSettings", (IMP)developer_specifiers, &original_developer);
}

static atomic_bool queued;

static void image_added(const struct mach_header *header, intptr_t slide)
{
    (void)header; (void)slide;
    if ((display_hooked && developer_hooked) || atomic_exchange(&queued, true)) return;
    dispatch_async(dispatch_get_main_queue(), ^{ atomic_store(&queued, false); install(); });
}

__attribute__((constructor)) static void promotion_settings_start(void)
{
    _dyld_register_func_for_add_image(image_added);
}
