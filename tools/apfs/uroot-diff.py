#!/usr/bin/env python3
"""uroot-diff.py IMAGE RECORD OUTDIR [CHECK]: the 1 MiB blocks of IMAGE that the phone does not hold yet.

For `x1slte.sh uroot` (2026-12-08; the idea is v2's tools/v2/apfs-diff.py, jesvi-eulah feat/ios27-v2 0d46b0b0).
IMAGE is hashed in 1 MiB blocks (SHA-1), 64 MiB pieces read on all cores. RECORD is the Mac's record of what the phone
holds, one "BLOCK SHA1" line per block, appended as runs are written and read back; the last line for a block wins, and
"-" means unknown (a run was being written). No RECORD: nothing is known, every block is sent.

Out:
  stdout           one line per run to send: "OFFSET LENGTH FIRST LAST" (byte offset and length in IMAGE, decimal;
                   first and last block). A run never crosses a 64 MiB piece, so no stage is larger than before.
  OUTDIR/now.blocks  "BLOCK SHA1" for every block of IMAGE (x1slte.sh copies a run's lines into RECORD once the phone
                   has read the run back)
  OUTDIR/check     CHECK random whole blocks that the record says the phone holds and that are not sent: x1slte.sh
                   reads them back from the phone first, so a record that does not match the phone stops the run.
  stderr           a summary.
Nothing is written to RECORD here.
"""
import hashlib
import os
import random
import sys
from concurrent.futures import ThreadPoolExecutor

PIECE = 64 << 20
BLOCK = 1 << 20

image, record, outdir = sys.argv[1], sys.argv[2], sys.argv[3]
check = int(sys.argv[4]) if len(sys.argv) > 4 else 0
size = os.path.getsize(image)
if size == 0:
    sys.exit('uroot-diff: %s is empty' % image)
os.makedirs(outdir, exist_ok=True)

rec = {}
if os.path.exists(record):
    with open(record) as f:
        for line in f:
            p = line.split()
            if len(p) == 2 and p[0].isdigit():
                rec[int(p[0])] = p[1]

fd = os.open(image, os.O_RDONLY)


def scan(i):
    want = min(PIECE, size - i * PIECE)
    buf = os.pread(fd, want, i * PIECE)
    if len(buf) != want:
        raise IOError('short read at piece %d' % i)
    return [hashlib.sha1(buf[k:k + BLOCK]).hexdigest() for k in range(0, len(buf), BLOCK)]


npieces = (size + PIECE - 1) // PIECE
with ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
    sums = [s for piece in ex.map(scan, range(npieces)) for s in piece]
os.close(fd)
nblocks = len(sums)
assert nblocks == (size + BLOCK - 1) // BLOCK

changed = [rec.get(b) != sums[b] for b in range(nblocks)]
runs = []
for b in range(nblocks):
    if not changed[b]:
        continue
    if runs and runs[-1][1] == b - 1 and b % (PIECE // BLOCK) != 0:
        runs[-1][1] = b
    else:
        runs.append([b, b])

with open(os.path.join(outdir, 'now.blocks'), 'w') as f:
    for b, s in enumerate(sums):
        f.write('%d %s\n' % (b, s))

# whole blocks only (the loader reads whole storage blocks; the image's last block may be short)
known = [b for b in range(nblocks) if not changed[b] and (b + 1) * BLOCK <= size]
picked = sorted(random.SystemRandom().sample(known, min(check, len(known))))
with open(os.path.join(outdir, 'check'), 'w') as f:
    for b in picked:
        f.write('%d %s\n' % (b, sums[b]))

send = 0
for a, z in runs:
    off = a * BLOCK
    length = min(size, (z + 1) * BLOCK) - off
    send += length
    print('%d %d %d %d' % (off, length, a, z))

print('uroot-diff: %d blocks of 1 MiB, %d already on the phone by the record, %d to send in %d runs (%d MiB)%s' % (
    nblocks, nblocks - sum(changed), sum(changed), len(runs), send >> 20,
    '' if rec else '; no record yet: the whole image goes'), file=sys.stderr)
