#!/bin/bash
# Build only the display switches, no system image:
#   RedwoodProMotion.dylib (+ filter)   Settings: Display & Brightness > ProMotion, Developer > Show FPS
#   RedwoodFPS.dylib (+ filter)         SpringBoard: the FPS counter
#   RedwoodProMotionServer.dylib        backboardd, SpringBoard, apps: the frame clock and QuartzCore's ProMotion
#                                       gate, for a phone whose image's libredwood does not have them yet
#   promotionctl, fbfps, linkhz         shell tools: the switch, frames shown per second, the display link rate
# Install: tools/display/install-promotion.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
PROMOTION_SDK=${PROMOTION_SDK:-$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || echo "${THEOS:-$HOME/theos}/sdks/iPhoneOS16.5.sdk")}
PROMOTION_OUT=${PROMOTION_OUT:-$PWD/out/promotion}
mkdir -p "$PROMOTION_OUT"
# an array: the SDK path may have a space in it (an Xcode on an external volume)
CC=("${CC:-clang}" -target arm64-apple-ios16.5 -isysroot "$PROMOTION_SDK" -O2 -Wall -Wextra -Werror -fblocks)
"${CC[@]}" -fobjc-arc -dynamiclib -framework Foundation -framework UIKit \
    -install_name /var/jb/usr/lib/TweakInject/RedwoodProMotion.dylib \
    userland/src/promotion_settings.m -o "$PROMOTION_OUT/RedwoodProMotion.dylib"
"${CC[@]}" -fobjc-arc -dynamiclib -framework Foundation -framework UIKit -framework QuartzCore \
    -install_name /var/jb/usr/lib/TweakInject/RedwoodFPS.dylib \
    userland/src/fps_overlay.m -o "$PROMOTION_OUT/RedwoodFPS.dylib"
"${CC[@]}" -dynamiclib -framework CoreFoundation -lobjc \
    -install_name /var/jb/usr/lib/RedwoodProMotionServer.dylib \
    tools/display/promotion_server.c -o "$PROMOTION_OUT/RedwoodProMotionServer.dylib"
"${CC[@]}" -framework CoreFoundation tools/display/promotionctl.c -o "$PROMOTION_OUT/promotionctl"
"${CC[@]}" -framework CoreFoundation tools/perf/fbfps.c -o "$PROMOTION_OUT/fbfps"
"${CC[@]}" -fobjc-arc -framework Foundation -framework QuartzCore tools/perf/linkhz.m -o "$PROMOTION_OUT/linkhz"
for f in RedwoodProMotion.dylib RedwoodFPS.dylib RedwoodProMotionServer.dylib promotionctl fbfps linkhz; do
    codesign -f -s - "$PROMOTION_OUT/$f"
done
cp tools/display/RedwoodProMotion.plist tools/display/RedwoodFPS.plist "$PROMOTION_OUT/"
printf 'Display switches: %s\n' "$PROMOTION_OUT" >&2
