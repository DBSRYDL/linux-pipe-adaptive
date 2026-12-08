#!/bin/bash
# Build ~/lpa-v3/real2/v2/{A,B,C2}-full.cpio.gz = V2 initramfs + overlay with a guest
# init that knows the -m2 configs (the 12/07 V2 images only know G3-S1/G4-S1 and
# silently ran G3-S1-m2/G4-S1-m2 with adaptive off).
set -eu
SRC=$HOME/lpa-final-v2/v2; DST=$HOME/lpa-v3/real2/v2; T=$(mktemp -d)
mkdir -p "$T/ov"
cd "$T" && zcat "$SRC/A-full.cpio.gz" | cpio -i --quiet init
python3 - "$T/init" "$T/ov/init" <<'PY'
import sys
s=open(sys.argv[1]).read()
a='''    G3-S1|G4-S1)
        put pipe-adaptive-max-slots 256
        put pipe-adaptive-min-slots 16
'''
b='''    G3-S1|G4-S1|G3-S1-m2|G4-S1-m2)
        put pipe-adaptive-max-slots 256
        case "$1" in *-m2) put pipe-adaptive-min-slots 2 ;; *) put pipe-adaptive-min-slots 16 ;; esac
'''
assert s.count(a)==1; s=s.replace(a,b)
a2='case "$1" in G3-S1) put pipe-adaptive-grow 3 ;;'
assert s.count(a2)==1; s=s.replace(a2,'case "$1" in G3-*) put pipe-adaptive-grow 3 ;;')
a3='''        put pipe-adaptive 1 ;;
    esac'''
assert s.count(a3)==1
s=s.replace(a3,'''        put pipe-adaptive 1 ;;
    A64|A1M|U64|U1M|off) ;;
    *) echo "BENCH_ERR unknown config $1"; failed=$((failed + 1)) ;;
    esac''')
open(sys.argv[2],'w').write(s)
PY
chmod +x "$T/ov/init"
for G in A B C2; do
    zcat "$SRC/$G-full.cpio.gz" | cpio -i --quiet --to-stdout init | cmp - "$T/init" || { echo "init of $G differs from A, stop"; exit 1; }
done
(cd "$T/ov" && echo init | cpio -o -H newc -R 0:0 --quiet | gzip -1) > "$T/ov.cpio.gz"
for G in A B C2; do
    cat "$SRC/$G-full.cpio.gz" "$T/ov.cpio.gz" > "$DST/$G-full.cpio.gz.tmp" && mv "$DST/$G-full.cpio.gz.tmp" "$DST/$G-full.cpio.gz"
    cp "$SRC/$G-full.manifest" "$DST/"; echo "overlay init-m2 $(sha256sum "$T/ov/init" | cut -c1-16)" >> "$DST/$G-full.manifest"
done
diff "$T/init" "$T/ov/init" || true
cp "$T/ov/init" "$HOME/lpa-v3/real2/guest-init-m2"
ls -la "$DST"
