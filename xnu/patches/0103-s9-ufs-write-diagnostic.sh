#!/bin/sh
# 0103: diagnose persistent UFS writes without changing GPU behavior.
set -eu
f=bsd/dev/sweet_ufs.c
[ -f "$f" ] || exit 0
python3 - "$f" <<'PY'
import sys
p=sys.argv[1]
s=open(p).read()
repls=[
("\t\t\terror = ufs_write_blocks(base + 1 + blk, n);", "\t\t\terror = ufs_write_blocks(base + 1 + blk, n);\n\t\t\tprintf(\"SWEET LOG DIAG: ring lba 0x%llx blocks %u err %d\\n\", base + 1 + blk, n, error);"),
("\t\t\terror = ufs_write_blocks(base, 1);", "\t\t\terror = ufs_write_blocks(base, 1);\n\t\t\tprintf(\"SWEET LOG DIAG: header lba 0x%llx err %d\\n\", base, error);"),
("\t\t\terror = ufs_sync_cache();", "\t\t\terror = ufs_sync_cache();\n\t\t\tprintf(\"SWEET LOG DIAG: sync err %d\\n\", error);"),
("\tprintf(\"SWEET LOG: console log to the last %u KiB of the partition (block 0x%llx)\\n\",", "\tprintf(\"SWEET LOG DIAG: start writable %d blocks %llu secs %u\\n\", su.writable, (unsigned long long)su.nblocks, sweet_log_secs);\n\tprintf(\"SWEET LOG: console log to the last %u KiB of the partition (block 0x%llx)\\n\",")]
for old,new in repls:
    if old not in s:
        raise SystemExit('missing target: '+old[:60])
    s=s.replace(old,new,1)
open(p,'w').write(s)
PY
