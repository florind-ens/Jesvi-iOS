#!/bin/bash
# usage: install-promotion.sh [root@PHONE]
# Puts what tools/display/build-promotion.sh built on the phone over SSH, nothing flashed:
#   the two tweaks into /var/jb/usr/lib/TweakInject (they stay across reboots),
#   the tools into /var/jb/usr/bin,
#   RedwoodProMotionServer.dylib into /var/jb/usr/lib and onto kern.exec_inject for backboardd, SpringBoard and
#   the apps' folders (an entry of it already there is replaced). That sysctl entry is gone after a reboot: until
#   the image's libredwood has the gate (userland/src/promotion.h), run this again after a reboot for the ProMotion
#   switch to act.
# Old files are removed before the new ones are copied: this kernel keeps the signature of a file overwritten in
# place. Nothing is restarted here: Settings shows the switches from its next start, the counter and the frame
# clock come with the next SpringBoard / backboardd start (`killall backboardd` on the phone does both).
set -euo pipefail
cd "$(dirname "$0")/../.."
PHONE=${1:-root@192.168.0.63}
OUT=${PROMOTION_OUT:-$PWD/out/promotion}
for f in RedwoodProMotion.dylib RedwoodProMotion.plist RedwoodFPS.dylib RedwoodFPS.plist RedwoodProMotionServer.dylib \
    promotionctl fbfps linkhz; do
    [ -f "$OUT/$f" ] || { echo "install-promotion.sh: $OUT/$f missing (tools/display/build-promotion.sh)" >&2; exit 1; }
done
COPYFILE_DISABLE=1 tar -C "$OUT" -cf - . | ssh -o BatchMode=yes "$PHONE" '
set -e
export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/usr/sbin:/usr/bin:/bin:/sbin
tweaks=/var/jb/usr/lib/TweakInject; lib=/var/jb/usr/lib/RedwoodProMotionServer.dylib
stage=/var/root/promotion.new; rm -rf $stage; mkdir -p $stage; cd $stage
tar xf - 2>/dev/null
for t in RedwoodProMotion RedwoodFPS; do
    rm -f $tweaks/$t.dylib $tweaks/$t.plist
    cp $t.dylib $t.plist $tweaks/
    chown root:wheel $tweaks/$t.dylib $tweaks/$t.plist; chmod 755 $tweaks/$t.dylib; chmod 644 $tweaks/$t.plist
done
rm -f $lib; cp RedwoodProMotionServer.dylib $lib; chown root:wheel $lib; chmod 755 $lib
for t in promotionctl fbfps linkhz; do rm -f /var/jb/usr/bin/$t; cp $t /var/jb/usr/bin/; chmod 755 /var/jb/usr/bin/$t; done
entry="$lib backboardd SpringBoard /Applications/ /private/var/containers/Bundle/Application/ /var/containers/Bundle/Application/"
others=$(sysctl -n kern.exec_inject | tr ";" "\n" | grep -v "^$lib " | paste -sd ";" -)
sysctl -w kern.exec_inject="${others:+$others;}$entry" >/dev/null
echo "kern.exec_inject: $lib for backboardd, SpringBoard and the apps"
cd /; rm -rf $stage
echo "installed; restart backboardd (killall backboardd) for the counter and the frame clock"
'
