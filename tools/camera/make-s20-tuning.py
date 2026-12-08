#!/usr/bin/env python3
"""The S20 rear main camera's (S5K2LD, logical name s5khm2sd) colour tuning for libredwood-media: RWCISP02.

No stock Samsung tuning is decoded yet (docs/devices/x1slte/camera/tuning-format.md), and without a file the
camera has no colour matrix at all: a grey picture. What this writes, compared on the phone on 2026-12-08 against
an S24 Ultra photo of the same scene:
  * colour matrix: camera_device.c read_ccm()'s generic phone sensor's. The matrix measured from a screen chart
    (tools/camera/REAR-CAMERA.md) took the blue out of magentas: pink keys came out pure red.
  * lens shading: none yet (gains of 1); measure with redwood-lsc-capture and a white sheet over the lens.
  * reference lights (R/G, B/G of grey, colour temperature): typical phone sensor ratios, anchored to this sensor's
    measured grey under a monitor-lit room (R/G 0.47-0.50, B/G 0.61-0.63). Not measured per illuminant. They
    keep the white balance on real lights: a big coloured object can no longer pull it green or magenta.
Usage: make-s20-tuning.py OUTPUT.isp
"""
import struct
import sys

CCM = (1.72, -0.56, -0.16, -0.28, 1.58, -0.30, 0.02, -0.66, 1.64)
REFS = ((0.95, 0.31, 2300), (0.80, 0.37, 2850), (0.63, 0.47, 4000), (0.55, 0.54, 5000), (0.48, 0.63, 6500),
        (0.44, 0.69, 7500))
LSC_W, LSC_H = 17, 13      # userland/src/camera_isp.h
ANY = struct.pack('<ff', -1e9, 1e9)


def tuning():
    one = struct.pack('<I', 1)
    out = b'RWCISP02'
    out += one + ANY + one + ANY + struct.pack('<9f', *CCM)               # one light range, one temperature range
    out += one + ANY + one + ANY + struct.pack('<%df' % (4 * LSC_W * LSC_H), *([1.0] * (4 * LSC_W * LSC_H)))
    out += struct.pack('<I', len(REFS)) + b''.join(struct.pack('<3f', *r) for r in REFS)
    return out


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1], 'wb') as f:
        f.write(tuning())
