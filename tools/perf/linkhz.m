/* linkhz [SECONDS]: how often CoreAnimation ticks a client that asks for 120 (a CADisplayLink with the ProMotion
 * opt-in, as libredwood gives every app), and what CADisplay says about the main display. */
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>

@interface Ticker : NSObject
@property unsigned ticks;
@end
@implementation Ticker
- (void)tick:(CADisplayLink *)link { (void)link; self.ticks++; }
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        int seconds = argc > 1 ? atoi(argv[1]) : 3;
        CFDictionaryRef info = CFBundleGetInfoDictionary(CFBundleGetMainBundle());
        if (info && [(__bridge id)info isKindOfClass:NSMutableDictionary.class]) {
            CFDictionarySetValue((CFMutableDictionaryRef)info, CFSTR("CADisableMinimumFrameDurationOnPhone"), kCFBooleanTrue);
        } else {
            printf("no mutable info dictionary: the 60 fps app cap stays\n");
        }
        id display = ((id (*)(Class, SEL))objc_msgSend)(NSClassFromString(@"CADisplay"), sel_registerName("mainDisplay"));
        if (display) {
            double refresh = ((double (*)(id, SEL))objc_msgSend)(display, sel_registerName("refreshRate"));
            double heartbeat = ((double (*)(id, SEL))objc_msgSend)(display, sel_registerName("heartbeatRate"));
            double minimum = ((double (*)(id, SEL))objc_msgSend)(display, sel_registerName("minimumFrameDuration"));
            printf("CADisplay: refreshRate %.6f s, heartbeatRate %.6f s, minimumFrameDuration %.6f s\n", refresh, heartbeat, minimum);
        }
        Ticker *ticker = [Ticker new];
        CADisplayLink *link = [CADisplayLink displayLinkWithTarget:ticker selector:@selector(tick:)];
        link.preferredFrameRateRange = CAFrameRateRangeMake(120, 120, 120);
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        for (int second = 0; second < seconds; second++) {
            unsigned before = ticker.ticks;
            [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1]];
            printf("%2d s: %u ticks\n", second + 1, ticker.ticks - before);
        }
    }
    return 0;
}
