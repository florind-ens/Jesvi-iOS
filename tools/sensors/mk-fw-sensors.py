#!/usr/bin/env python3
"""Build bcm_sensorhub_a1.bin, the S20 sensor hub's RAM patch that bsd/dev/redwood_ssp.c loads at shub>=4 from fw/ of
the small image (userland/build.sh copies ../fw-sensors/bcm_sensorhub_a1.bin there), out of Samsung's
drivers/sensorhub/brcm/bbdpl/r_os/bbd_patch_file_picasso.h: the <Blob=...> hex, as is.

Checks it the way the kernel does (redwood_bcm_shub.h shub_patch_check: every record is
[0xF1][u16 le length 5..1000][u32 le address][data]), plus BlobLength, the ASIC (BCM4775 B1) and the PatchAddress the
kernel starts (PATCH_ENTRY 0x00800161). The output is Samsung's/Broadcom's: never commit it.

usage: mk-fw-sensors.py bbd_patch_file_picasso.h OUT.bin
"""
import re
import struct
import sys

SRC, OUT = sys.argv[1], sys.argv[2]
text = open(SRC, encoding="latin-1").read()
# the header is C string literals, each ending in a literal backslash-n: join them, drop those
body = "".join(re.findall(r'"([^"]*)"', text)).replace(chr(92) + "n", "")
head, _, rest = body.partition("<Blob=")
tag = dict(re.findall(r"<(\w+)=([^>]*)>", head))
blob = bytes.fromhex(rest.split(">", 1)[0])

assert tag["Name"] == "bcm_sensorhub_a1", tag.get("Name")
assert int(tag["AsicVersion"], 16) == 0x004775B1, tag["AsicVersion"]
assert int(tag["PatchAddress"], 16) == 0x00800161, tag["PatchAddress"]
assert len(blob) == int(tag["BlobLength"]), (len(blob), tag["BlobLength"])

at = records = data = 0
lo, hi = 0xFFFFFFFF, 0
while at < len(blob):
    assert at + 3 <= len(blob), ("cut short", at)
    rl = struct.unpack_from("<H", blob, at + 1)[0]
    assert blob[at] == 0xF1 and 5 <= rl <= 1000 and at + 3 + rl <= len(blob), ("bad record", at, blob[at], rl)
    addr = struct.unpack_from("<I", blob, at + 3)[0]
    lo, hi = min(lo, addr), max(hi, addr + rl - 4)
    records += 1
    data += rl - 4
    at += 3 + rl

with open(OUT, "wb") as f:
    f.write(blob)
print(f"{OUT}: {len(blob)} bytes, {records} writes, {data} data bytes, {lo:08x}-{hi:08x}; "
      f"customer version {tag['CustomerVersion']}")
