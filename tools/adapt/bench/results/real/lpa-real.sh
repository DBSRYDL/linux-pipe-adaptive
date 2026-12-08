#!/bin/bash
# 실제 프로그램 tar | pigz 를 가상머신(KVM)에서 5.4.214 원본 커널과 우리 커널로 비교한다.
# 기존 pipebench exec 와 analyze.py 를 그대로 쓴다. 두 커널은 같은 initramfs
# (같은 프로그램, 같은 데이터)로 부팅한다.
#
#   bash lpa-real.sh prep          데이터·프로그램·initramfs 준비 (10분쯤)
#   bash lpa-real.sh check         작은 입력으로 동작 확인 (5분쯤, 화면에 결과)
#   bash lpa-real.sh run A         예비 측정 roundA 를 백그라운드로 (40분쯤)
#   bash lpa-real.sh run B         다른 부팅에서 한 번 더 (커널 순서 반대)
#   bash lpa-real.sh status
#
# 설정: 원본 U64, U1M / 우리 A64, A1M, G3S1, G4S1.  준비 1회 + 측정 3회 (LPA_REPS, LPA_PREP).
# 결과와 로그는 $LAB (기본 ~/lpa-lab) 아래에만 쓴다.
set -uo pipefail

MODE=${1:-}
ARG=${2:-}
SELF=$(readlink -f "$0")
LAB=${LAB:-$HOME/lpa-lab}
REPO=${LPA_REPO:-$HOME/linux-pipe-adaptive}
VAN_SRC=${LPA_VANILLA:-$HOME/lpa-vanilla}
SRC=$LAB/src
BENCH=$SRC/tools/adapt/bench
R=$LAB/real
HC=${LPA_HOST_CPUS:-0,2,4,6}
REPS=${LPA_REPS:-3}
PREP=${LPA_PREP:-1}
TCG=${LPA_TCG:-0}
[ -d "$HOME/gcc11bin" ] && export PATH=$HOME/gcc11bin:$PATH

say() { printf '\n== %s\n' "$*"; }
die() { printf '\n중단: %s\n' "$*"; exit 1; }
cmdlog() { printf '%s  %s\n' "$(date '+%m/%d %H:%M:%S')" "$*" >> "$LAB/commands.log"; }
governor() { cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null || echo unknown; }
turbo() {
    if [ -r /sys/devices/system/cpu/intel_pstate/no_turbo ]; then
        [ "$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)" = 1 ] && echo off || echo on
    else
        echo unknown
    fi
}
accel() { if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then echo kvm; else echo tcg; fi; }
ksrc() { git -C "$1" log -1 --format=%h --abbrev=9 -- . ':(exclude)tools' ':(exclude)README.md' ':(exclude).gitignore'; }

case "$MODE" in
    prep|check|run|run-bg|status) ;;
    *) sed -n '2,14p' "$0"; exit 2 ;;
esac
mkdir -p "$LAB/logs" "$LAB/results/real" "$LAB/results/real-check" "$R/kernels" "$LAB/data"

# ---- 게스트 init: 설정을 바꿔 가며 pipebench exec 를 돌린다 -------------------
write_guest_files() {    # $1 = initramfs 뿌리
    cat > "$1/init" <<'GUEST'
#!/bin/busybox sh
# 실제 프로그램 게스트. 한 줄 = pipebench exec 한 번. 측정 뒤 출력 무결성을 확인한다.
BB=/bin/busybox
$BB mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
$BB mount -t proc proc /proc || exit 1
$BB mount -t sysfs sysfs /sys || exit 1
$BB mount -t debugfs debugfs /sys/kernel/debug
$BB mount -t tmpfs -o size=50% tmpfs /tmp
echo 5 >/proc/sys/kernel/printk
export LC_ALL=C
unset GZIP PIGZ
S=/proc/sys/fs
getarg() { for a in $($BB cat /proc/cmdline); do case "$a" in "$1"=*) echo "${a#*=}" ;; esac; done; }
REPS=$(getarg lpa.reps); REPS=${REPS:-3}
PREP=$(getarg lpa.prep); PREP=${PREP:-1}

echo "BENCH_META guest_kernel=$($BB uname -r)"
echo "BENCH_META boot_id=$($BB cat /proc/sys/kernel/random/boot_id)"
echo "BENCH_META guest_cpus=$($BB grep -c ^processor /proc/cpuinfo)"
echo "BENCH_META guest_mem_kb=$($BB awk '/MemTotal/ {print $2}' /proc/meminfo)"
echo "BENCH_META clocksource=$($BB cat /sys/devices/system/clocksource/clocksource0/current_clocksource)"
hyp=$($BB dmesg | $BB sed -n 's/.*Hypervisor detected: *//p' | $BB head -n 1)
echo "BENCH_META hypervisor=${hyp:-none}"
for f in $S/pipe-*; do
    echo "BENCH_META default.${f##*/}=$($BB cat "$f" | $BB tr '\t' ' ')"
done
echo "BENCH_META tar_version=$(/usr/bin/tar --version | $BB head -n 1)"
echo "BENCH_META pigz_version=$(/usr/bin/pigz --version 2>&1 | $BB head -n 1)"
echo "BENCH_META reps=$REPS"
echo "BENCH_META prep_runs=$PREP"

if [ -e $S/pipe-adaptive ]; then
    CONFIGS=$($BB cat /opt/lpa/configs-ours); KIND=ours
else
    CONFIGS=$($BB cat /opt/lpa/configs-orig); KIND=original
fi
echo "BENCH_META kernel_kind=$KIND"
echo "BENCH_META configs=$CONFIGS"

# 기준 tar 스트림: 길이와 해시. 압축 결과를 풀면 이 스트림과 같아야 한다.
TAR_BYTES=$(/usr/bin/tar --sort=name -cf - -C /data/src . | $BB wc -c)
REF=$(/usr/bin/tar --sort=name -cf - -C /data/src . | $BB sha256sum | $BB cut -d' ' -f1)
echo "BENCH_META tar_stream_bytes=$TAR_BYTES"
echo "BENCH_META tar_stream_sha256=$REF"
echo "BENCH_META data_files=$($BB find /data/src -type f | $BB wc -l)"

runs=0; failed=0; first=1
put() { echo "$2" >"$S/$1" 2>/dev/null || { echo "BENCH_ERR sysctl $1 $2"; failed=$((failed + 1)); }; }
setcfg() {
    [ -e $S/pipe-adaptive ] || return 0
    put pipe-adaptive 0
    case "$1" in
    G3S1|G4S1)
        put pipe-adaptive-max-slots 256
        put pipe-adaptive-min-slots 16
        put pipe-adaptive-window-ms 100
        put pipe-adaptive-params "0 0 0 0"
        case "$1" in G3S1) put pipe-adaptive-grow 3 ;; *) put pipe-adaptive-grow 4 ;; esac
        put pipe-adaptive-shrink 1
        put pipe-adaptive-debug 0
        put pipe-adaptive 1 ;;
    esac
}
# one PHASE CELL LEVEL THREADS CPUS CONFIG REP
one() {
    phase=$1 cell=$2 level=$3 threads=$4 cpus=$5 cfg=$6 rep=$7
    size=; case "$cfg" in U1M|A1M) size="--size 1m" ;; esac
    hdr=; prefix=PREP_ROW,
    if [ "$phase" = M ]; then
        prefix=BENCH_ROW,
        if [ "$first" = 1 ]; then hdr=--header; first=0; fi
    fi
    out=/tmp/out
    $BB rm -rf $out; $BB mkdir -p $out
    setcfg "$cfg"
    runs=$((runs + 1))
    # shellcheck disable=SC2086
    /usr/bin/taskset -c 3 /bin/pipebench exec --prefix "$prefix" $hdr --pin none \
        --config "$cfg" --label REAL --variant "$cell" \
        --bytes "$TAR_BYTES" --warmup 0 --reps 1 $size \
        -- /usr/bin/taskset -c 0 /usr/bin/tar --sort=name -cf - -C /data/src . \
        -- /usr/bin/taskset -c "$cpus" /opt/lpa/pigz-out $out/archive.tar.gz \
           "-$level" -b 128 -n -p "$threads" 2>$out/stderr </dev/null
    st=$?
    v=ok
    [ "$st" = 0 ] || v="FAIL(exit $st)"
    if [ "$v" = ok ]; then
        /usr/bin/pigz -t $out/archive.tar.gz 2>/dev/null || v="FAIL(pigz -t)"
    fi
    if [ "$v" = ok ]; then
        got=$(/usr/bin/pigz -dc $out/archive.tar.gz | $BB sha256sum | $BB cut -d' ' -f1)
        [ "$got" = "$REF" ] || v="FAIL(content differs)"
    fi
    ob=$($BB stat -c %s $out/archive.tar.gz 2>/dev/null)
    echo "REAL_VERIFY phase=$phase cell=$cell config=$cfg rep=$rep status=$v out_bytes=${ob:-0} stderr_bytes=$($BB stat -c %s $out/stderr)"
    if [ "$v" != ok ]; then
        echo "BENCH_ERR real $cell $cfg rep $rep: $v"; failed=$((failed + 1))
        $BB head -n 5 $out/stderr
    fi
    $BB rm -rf $out
}
rotate() {    # 설정 순서를 반복마다 한 칸씩 돌린다
    n=$1; shift
    k=0; while [ $k -lt "$n" ]; do x=$1; shift; set -- "$@" "$x"; k=$((k + 1)); done
    echo "$@"
}
ncfg=0; for c in $CONFIGS; do ncfg=$((ncfg + 1)); done
while read -r cell level threads cpus; do
    case "$cell" in ''|'#'*) continue ;; esac
    p=1
    while [ $p -le "$PREP" ]; do
        for c in $CONFIGS; do one P "$cell" "$level" "$threads" "$cpus" "$c" "$p"; done
        p=$((p + 1))
    done
    r=1
    while [ $r -le "$REPS" ]; do
        # shellcheck disable=SC2086
        order=$(rotate $(( (r - 1) % ncfg )) $CONFIGS)
        echo "REAL_ORDER cell=$cell rep=$r order=$order"
        for c in $order; do one M "$cell" "$level" "$threads" "$cpus" "$c" "$r"; done
        r=$((r + 1))
    done
done </opt/lpa/cells
setcfg off
echo "BENCH_DONE runs=$runs failed=$failed"
$BB sync
$BB sleep 1
$BB reboot -f
while :; do $BB sleep 1; done
GUEST
    mkdir -p "$1/opt/lpa"
    cat > "$1/opt/lpa/pigz-out" <<'GUEST'
#!/bin/busybox sh
# 출력만 파일로 돌리고 pigz 로 바뀐다 (pipe 를 더 만들지 않는다).
out=$1
shift
exec /usr/bin/pigz "$@" >"$out"
GUEST
    printf '%s\n' "tar-pigz-L6-P1 6 1 1" "tar-pigz-L1-P2 1 2 1,2" > "$1/opt/lpa/cells"
    echo "U64 U1M" > "$1/opt/lpa/configs-orig"
    echo "A64 A1M G3S1 G4S1" > "$1/opt/lpa/configs-ours"
    chmod +x "$1/init" "$1/opt/lpa/pigz-out"
}

# 실제 ELF 프로그램 경로 (셸 래퍼가 PATH 앞에 있어도 진짜 바이너리를 고른다)
prog() {
    local p
    for p in "/usr/bin/$1" "/bin/$1" "$(command -v "$1" 2>/dev/null)"; do
        [ -x "$p" ] && [ "$(head -c 4 "$p" | od -An -c | tr -d ' ')" = '177ELF' ] && { echo "$p"; return 0; }
    done
    return 1
}
# 프로그램과 그 공유 라이브러리를 initramfs 에 복사
add_prog() {    # $1 = 뿌리, $2 = 호스트 경로, $3 = 게스트 경로
    local root=$1 src=$2 dst=$3 lib
    mkdir -p "$root/$(dirname "$dst")" "$root/lib/x86_64-linux-gnu" "$root/lib64"
    cp -L "$src" "$root/$dst"
    ldd "$src" 2>/dev/null | awk '$3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' | while read -r lib; do
        case "$lib" in
            */ld-linux-x86-64.so.2) cp -Ln "$lib" "$root/lib64/" 2>/dev/null ;;
            *) cp -Ln "$lib" "$root/lib/x86_64-linux-gnu/" 2>/dev/null ;;
        esac
    done
}

build_ir() {    # $1 = 이름(full|small), $2 = 데이터 폴더
    local ir=$R/ir-$1
    rm -rf "$ir"
    mkdir -p "$ir/bin" "$ir/dev" "$ir/proc" "$ir/sys" "$ir/tmp" "$ir/data"
    cp "${ADAPT_BUSYBOX:-$(command -v busybox)}" "$ir/bin/busybox"
    cp "$R/pipebench" "$ir/bin/pipebench"
    chmod +x "$ir/bin/busybox" "$ir/bin/pipebench"
    write_guest_files "$ir"
    add_prog "$ir" "$(prog tar)" /usr/bin/tar
    add_prog "$ir" "$(prog pigz)" /usr/bin/pigz
    add_prog "$ir" "$(prog taskset)" /usr/bin/taskset
    cp -al "$2" "$ir/data/src" 2>/dev/null || cp -a "$2" "$ir/data/src"
    (cd "$ir" && find . | cpio -o -H newc -R 0:0 --quiet | pigz -1 > "$R/initramfs-$1.cpio.gz")
    rm -rf "$ir"
    echo "initramfs-$1: $(du -h "$R/initramfs-$1.cpio.gz" | cut -f1), sha256 $(sha256sum "$R/initramfs-$1.cpio.gz" | cut -c1-16)..."
}

# ---- prep ------------------------------------------------------------------
if [ "$MODE" = prep ]; then
    [ -d "$REPO/.git" ] || die "$REPO 저장소가 없습니다"
    [ -d "$VAN_SRC" ] || die "$VAN_SRC (5.4.214 원본 소스)가 없습니다"
    for t in busybox cpio; do command -v $t > /dev/null || die "$t 가 없습니다"; done
    prog pigz > /dev/null || die "pigz 가 없습니다. 설치: sudo apt install pigz"
    prog tar > /dev/null && prog taskset > /dev/null || die "tar 또는 taskset 바이너리를 찾지 못했습니다"
    "$(prog tar)" --version | head -n 1 | grep -q 'GNU tar' || die "tar 가 GNU tar 가 아닙니다"
    if [ ! -s "$LAB/main-sha" ]; then
        if [ -n "${LPA_SHA:-}" ]; then echo "$LPA_SHA" > "$LAB/main-sha"
        else git -C "$REPO" rev-parse origin/main > "$LAB/main-sha"; fi
    fi
    SHA=$(cat "$LAB/main-sha")
    if [ ! -d "$SRC" ]; then
        git -C "$REPO" worktree add --detach "$SRC" "$SHA" > "$LAB/logs/worktree.log" 2>&1 ||
            die "worktree 생성 실패 ($LAB/logs/worktree.log)"
    fi
    [ "$(git -C "$SRC" rev-parse HEAD)" = "$SHA" ] || die "$SRC 가 고정한 SHA 가 아닙니다"
    OK=$(ksrc "$SRC"); VK=$(ksrc "$VAN_SRC")
    echo "우리 구현: main $(git -C "$SRC" rev-parse --short=9 HEAD) (커널 코드 $OK), 원본: $VK"
    BO=${LPA_BUILD_OURS:-$REPO/.adapt-build/bench-$OK}
    BV=${LPA_BUILD_VAN:-$REPO/.adapt-build/bench-$VK}
    for b in "$BO" "$BV"; do
        [ -s "$b/arch/x86/boot/bzImage" ] || die "$b 에 빌드된 커널이 없습니다. 2차 측정 때의 빌드 폴더가 필요합니다."
    done
    cp "$BO/arch/x86/boot/bzImage" "$R/kernels/bzImage-ours-$OK"
    cp "$BV/arch/x86/boot/bzImage" "$R/kernels/bzImage-orig-$VK"
    cp "$BO/.config" "$R/kernels/config-ours-$OK"; cp "$BV/.config" "$R/kernels/config-orig-$VK"
    echo "$OK" > "$R/ours"; echo "$VK" > "$R/orig"
    (cd "$R/kernels" && sha256sum bzImage-* config-* > SHA256)
    gcc -O2 -Wall -Wextra -Werror -static -o "$R/pipebench" "$BENCH/pipebench.c" || die "pipebench 빌드 실패"
    # 데이터: 5.4.214 소스 전체 (.git, 빌드 결과 없음)
    D=$LAB/data/src-5.4.214
    if [ ! -s "$D.manifest" ]; then
        echo "데이터를 준비합니다 (5.4.214 소스, 1분쯤)..."
        rm -rf "$D"; mkdir -p "$D"
        git -C "$VAN_SRC" archive --format=tar "$VK" | tar -x -C "$D" || die "소스 추출 실패"
        {
            echo "source=git archive of $VAN_SRC at $(git -C "$VAN_SRC" rev-parse "$VK")"
            echo "files=$(find "$D" -type f | wc -l)"
            echo "bytes=$(find "$D" -type f -printf '%s\n' | awk '{s += $1} END {print s}')"
            echo "content_sha256=$(cd "$D" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1)"
            echo "tar_stream_bytes=$("$(prog tar)" --sort=name -cf - -C "$D" . | wc -c)"
        } > "$D.manifest"
    fi
    cat "$D.manifest"
    S=$LAB/data/small
    rm -rf "$S"; mkdir -p "$S"; cp -a "$D/${LPA_SMALL_SUBDIR:-Documentation}" "$S/"
    {
        echo "# programs copied into the guest"
        for t in tar pigz taskset; do
            echo "$t $(prog $t) $(sha256sum "$(prog $t)" | cut -d' ' -f1) $(dpkg -S "$(readlink -f "$(prog $t)")" 2>/dev/null | cut -d: -f1)"
        done
        echo "busybox $(command -v busybox) $(sha256sum "$(command -v busybox)" | cut -d' ' -f1)"
        echo "pipebench $(sha256sum "$R/pipebench" | cut -d' ' -f1) (static, from $BENCH/pipebench.c)"
        "$(prog tar)" --version | head -n 1; "$(prog pigz)" --version 2>&1 | head -n 1
    } > "$R/binaries.manifest"
    build_ir full "$D"
    build_ir small "$S"
    cmdlog "lpa-real prep: kernels $OK / $VK, data $D, initramfs $(sha256sum "$R/initramfs-full.cpio.gz" | cut -c1-16)"
    echo "준비 끝. 다음: bash $0 check"
    exit 0
fi

[ -s "$R/initramfs-full.cpio.gz" ] && [ -s "$R/ours" ] || die "먼저 bash $0 prep 을 실행하세요"
OK=$(cat "$R/ours"); VK=$(cat "$R/orig")

# ---- 한 번 부팅하고 CSV 로 꺼낸다 ---------------------------------------------
# $1 = orig|ours, $2 = initramfs 이름, $3 = 결과 폴더, $4 = tag, $5 = reps, $6 = prep
boot() {
    local kind=$1 ir=$2 outdir=$3 tag=$4 reps=$5 prep=$6 k kimg ac st stamp log out rows ncfg
    local -a qemu meta
    if [ "$kind" = ours ]; then k=$OK; ncfg=4; else k=$VK; ncfg=2; fi
    kimg=$R/kernels/bzImage-$kind-$k
    rows=$(( 2 * ncfg * reps ))
    ac=$(accel)
    qemu=(qemu-system-x86_64)
    if [ "$ac" = kvm ]; then qemu+=(-enable-kvm -cpu host)
    elif [ "$TCG" != 1 ]; then echo "REAL_RESULT: FAIL (/dev/kvm 을 쓸 수 없음)"; return 1; fi
    [ "$TCG" = 1 ] || qemu=(taskset -c "$HC" "${qemu[@]}")
    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    log=$LAB/logs/real-$kind-$k-$tag-$stamp.log
    out=$outdir/real-$kind-$k-$tag
    [ "$ac" = kvm ] || out=$out-tcg
    out=$out.csv
    echo "REAL: $kind kernel $k, $ac, initramfs-$ir, $rows rows expected"
    cmdlog "real $kind: qemu -kernel $kimg -initrd $R/initramfs-$ir.cpio.gz lpa.reps=$reps lpa.prep=$prep (taskset $HC, $ac) -> $out"
    timeout "${BENCH_TIMEOUT:-10800}" "${qemu[@]}" \
        -kernel "$kimg" -initrd "$R/initramfs-$ir.cpio.gz" \
        -append "console=ttyS0 panic=-1 oops=panic lpa.reps=$reps lpa.prep=$prep" \
        -m "${BENCH_MEM:-4G}" -smp 4,sockets=4,cores=1,threads=1 -no-reboot \
        -display none -monitor none -serial stdio < /dev/null > "$log" 2>&1
    st=$?
    [ "$st" = 0 ] || { echo "REAL_RESULT: FAIL (QEMU exit $st; $log)"; return 1; }
    grep -a '^REAL_VERIFY\|^REAL_ORDER' "$log" > "${out%.csv}.verify.txt"
    meta=(--meta "kernel_commit=$k" --meta "kernel_source_commit=$k" --meta "kernel_kind=$kind"
          --meta "kernel_sha256=$(sha256sum "$kimg" | cut -d' ' -f1)"
          --meta "accel=$ac" --meta "date_utc=$stamp" --meta "workloads=real1"
          --meta "initramfs=$ir $(sha256sum "$R/initramfs-$ir.cpio.gz" | cut -d' ' -f1)"
          --meta "tools_commit=$(git -C "$SRC" rev-parse --short=9 HEAD)"
          --meta "host_cpu=$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -n 1)"
          --meta "host_governor=$(governor)" --meta "host_turbo=$(turbo)" --meta "host_cpus=$HC"
          --meta "qemu=$(qemu-system-x86_64 --version | head -n 1)"
          --meta "guest=${BENCH_MEM:-4G} smp 4,sockets=4,cores=1,threads=1"
          --meta "guest_cpu_use=tar 0, pigz 1 or 1-2, pipebench 3" --meta "tag=$tag")
    [ "$ac" = kvm ] || meta+=(--meta "WARNING=tcg run, not a measurement")
    if python3 "$BENCH/analyze.py" extract "$log" --out "$out" --rows "$rows" "${meta[@]}"; then
        echo "REAL_RESULT: OK ($rows rows, 무결성 $(grep -c 'status=ok' "${out%.csv}.verify.txt")/$(grep -c '^REAL_VERIFY' "${out%.csv}.verify.txt") -> $out)"
    else
        echo "REAL_RESULT: FAIL ($log)"
        grep -a 'BENCH_ERR\|BENCH_DONE\|FAIL' "$log" | tail -n 6
        return 1
    fi
}

# 두 커널의 CSV 를 한 표로: 설정별 중앙값과 비율
table() {    # $1 = 결과 폴더, $2 = tag
    python3 - "$1" "$2" <<'PY'
import csv, glob, statistics, sys
d, tag = sys.argv[1], sys.argv[2]
rows = []
for path in sorted(glob.glob(f'{d}/real-*-{tag}*.csv')):
    lines = [l for l in open(path, newline='').read().splitlines() if not l.startswith('#')]
    rows += list(csv.DictReader(lines))
cells = sorted({r['variant'] for r in rows})
order = ['U64', 'U1M', 'A64', 'A1M', 'G3S1', 'G4S1']
for cell in cells:
    print(f'\n{cell}')
    print('| 설정 | n | 시간 ms 중앙값 (최소-최대) | MiB/s | U64 대비 시간 | 예약 평균 slot | 최대 | grow | shrink | 예약 출처 |')
    print('|---|---|---|---|---|---|---|---|---|---|')
    med = {}
    for c in order:
        g = [r for r in rows if r['variant'] == cell and r['config'] == c]
        if not g:
            continue
        el = [float(r['elapsed_ms']) for r in g]
        med[c] = statistics.median(el)
        f = lambda k: statistics.median(float(r[k]) for r in g)
        base = f"{100 * med[c] / med['U64']:.1f}%" if 'U64' in med else '-'
        print(f"| {c} | {len(g)} | {med[c]:.0f} ({min(el):.0f}-{max(el):.0f}) | {f('throughput_MBps'):.1f} | {base}"
              f" | {f('reserved_avg_slots'):.1f} | {f('reserved_peak_slots'):.0f} | {f('grow'):.0f} | {f('shrink'):.0f} | {g[0]['reserved_src']} |")
    if 'U64' in med and 'U1M' in med:
        print(f"R = 처리량(U1M) / 처리량(U64) = {med['U64'] / med['U1M']:.3f}"
              + ('  (1.05 이상이면 큰 pipe 가 이득인 조건)' ))
PY
}

host_ready() {
    pgrep qemu-system > /dev/null && die "QEMU 가 돌고 있습니다 (다른 측정이 끝난 뒤에 실행하세요)"
    if [ "$TCG" != 1 ] && [ "${FORCE:-0}" != 1 ] && { [ "$(governor)" != performance ] || [ "$(turbo)" = on ]; }; then
        echo "호스트 설정이 안 돼 있습니다 (governor=$(governor), turbo=$(turbo)). 아래를 먼저 실행:"
        echo "  echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor > /dev/null"
        echo "  echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo"
        exit 1
    fi
}

# ---- status ----------------------------------------------------------------
if [ "$MODE" = status ]; then
    date '+지금 %m/%d %H:%M'
    if pgrep qemu-system > /dev/null; then echo "QEMU 실행 중"; else echo "QEMU 없음"; fi
    for f in "$LAB"/logs/real-round-*.log; do
        [ -e "$f" ] || continue
        echo "--- $(basename "$f")"; grep -E '^(START|REAL|ALL DONE|R = |\||tar-pigz)' "$f" | tail -n 40
    done
    L=$(ls -t "$LAB"/logs/real-o*.log 2>/dev/null | head -n 1)
    [ -n "$L" ] && echo "지금 부팅: $(basename "$L"), 끝난 실행 $(grep -ac '^REAL_VERIFY' "$L")개"
    exit 0
fi

# ---- check: 작은 입력, 화면에 바로 ---------------------------------------------
if [ "$MODE" = check ]; then
    FORCE=1 host_ready
    say "작은 입력(Documentation 폴더)으로 두 커널에서 동작 확인"
    boot orig small "$LAB/results/real-check" check 1 1 && boot ours small "$LAB/results/real-check" check 1 1 || die "동작 확인 실패. 위 출력을 붙여 주세요."
    table "$LAB/results/real-check" check
    echo
    echo "동작 확인 통과 (성능 값은 작은 입력이라 참고용). 다음: bash $0 run A"
    exit 0
fi

# ---- run -------------------------------------------------------------------
case "$ARG" in [A-Za-z0-9]*) ;; *) die "round 이름을 주세요: bash $0 run A" ;; esac
TAG=round$ARG
RLOG=$LAB/logs/real-round-$ARG.log
if [ "$MODE" = run ]; then
    host_ready
    [ -e "$RLOG" ] && grep -q '^ALL DONE' "$RLOG" && die "$TAG 는 이미 끝났습니다. 다른 이름을 쓰세요 (예: run C)"
    INHIBIT=()
    systemd-inhibit --what=sleep:idle true > /dev/null 2>&1 &&
        INHIBIT=(systemd-inhibit --what=sleep:idle --why="lpa real $TAG")
    nohup "${INHIBIT[@]}" bash "$SELF" run-bg "$ARG" > /dev/null 2>&1 &
    echo "$TAG 를 백그라운드로 시작했습니다. 확인: bash $0 status"
    exit 0
fi
{
    echo "START $(date '+%m/%d %H:%M') $TAG ours $OK orig $VK reps $REPS prep $PREP host-cpus $HC"
    ORDER="orig ours"; [ "$ARG" = B ] && ORDER="ours orig"
    for kind in $ORDER; do
        boot "$kind" full "$LAB/results/real" "$TAG" "$REPS" "$PREP"
    done
    table "$LAB/results/real" "$TAG"
    echo "ALL DONE $(date '+%m/%d %H:%M')"
} >> "$RLOG" 2>&1
