#!/bin/bash
# Build the fixed v3 kernel (396c0eaa3 = f6f0f4aba + internal splice pipe skip) with
# the same config and compiler as f6f0f4aba, and make ~/lpa-v3/realold31 for the V2 runner.
set -eu
K=396c0eaa3; SRC=$HOME/lpa-new; B=$HOME/lpa-v3/build-v31; R=$HOME/lpa-v3/realold31
[ "$(git -C "$SRC" log -1 --format=%h --abbrev=9 -- . ':(exclude)tools' ':(exclude)README.md' ':(exclude).gitignore')" = $K ] || { echo "source is not $K"; exit 1; }
mkdir -p "$B"; cp $HOME/lpa-v3/realold/real/kernels/config-ours-f6f0f4aba "$B/.config"
make -C "$SRC" O="$B" CC=gcc-11 HOSTCC=gcc-11 olddefconfig > "$B.log" 2>&1
make -C "$SRC" O="$B" CC=gcc-11 HOSTCC=gcc-11 -j12 bzImage >> "$B.log" 2>&1 || { tail -20 "$B.log"; exit 1; }
diff <(grep -v '^#' $HOME/lpa-v3/realold/real/kernels/config-ours-f6f0f4aba | sort) <(grep -v '^#' "$B/.config" | sort) && echo "config identical"
mkdir -p "$R/real/kernels"
cp "$B/arch/x86/boot/bzImage" "$R/real/kernels/bzImage-ours-$K"; cp "$B/.config" "$R/real/kernels/config-ours-$K"
cp $HOME/lpa-v3/realold/real/kernels/*orig* "$R/real/kernels/"
cp $HOME/lpa-v3/realold/real/orig "$R/real/orig"; echo $K > "$R/real/ours"
ln -sfn $HOME/lpa-lab/real/pipebench "$R/real/pipebench"; ln -sfn "$SRC" "$R/src"
(cd "$R/real/kernels" && sha256sum bzImage-* config-* > SHA256)
cp "$B/arch/x86/boot/bzImage" $HOME/lpa-v3/kernels/bzImage-new-$K
(cd $HOME/lpa-v3/kernels && sha256sum bzImage-* > SHA256)
strings "$B/vmlinux" | grep -m1 'Linux version'
