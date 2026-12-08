#!/bin/bash
# 최종 실제 워크로드 비교 (지시서 V2). 원본 5.4.214 와 수정 커널을 같은 QEMU/KVM 조건에서
# 번갈아 부팅해 pipebench exec 로 잰다. PR #32 의 lpa-real.sh 를 그룹 A, B, C2 로 넓힌 것이다.
# 기존 측정(~/lpa-lab)의 커널 이미지, pipebench, analyze.py, Linux 소스 데이터를 그대로 쓴다.
#
#   bash lpa-v2.sh env                 환경 확인 (KVM, CPU, RAM, 디스크, 도구, 기존 빌드)
#   bash lpa-v2.sh prep A|B|C1|C2      그룹별 데이터와 initramfs 준비 (C1 은 커널 두 개도 다시 빌드)
#   bash lpa-v2.sh check A|B|C1|C2     작은 입력으로 실행과 무결성 확인 (화면에 결과)
#   bash lpa-v2.sh run A p1            Phase 1: 원본 U64/U1M, 준비 1 + 측정 3 (백그라운드)
#   bash lpa-v2.sh run A p2            Phase 2: 여섯 설정, 준비 2 + 측정 10 (백그라운드)
#   bash lpa-v2.sh run A p4            독립 부팅 재측정: p2 와 같고 부팅 순서 반대
#   bash lpa-v2.sh queue A:p1 B:p1 A:p2 B:p2     여러 개를 차례로 (백그라운드)
#   bash lpa-v2.sh status              진행 상황과 끝난 표
#   bash lpa-v2.sh table A p2          표만 다시 출력
#
# 그룹 A (Linux 소스): A1 tar|pigz (L1P2, L6P1), A2 tar|lz4, A3 lz4 -dc|tar -xf, A4 tar|split
# 그룹 B (Silesia):    B1 tar|pigz (L1P2, L6P1), B2 tar|lz4, B3 lz4 -dc|tar -xf
# 그룹 C1:             pg_dump | pigz (PostgreSQL, pgbench -i 데이터). CONFIG_NET/UNIX 를 켠 별도 커널 두 개로만 비교한다.
# 그룹 C2:             minimap2 | samtools sort
# 설정: 원본 U64, U1M / 수정 A64, A1M, G3-S1, G4-S1.
# 줄이기: LPA_CELLS="A2 A3", LPA_REPS, LPA_PREP.  결과와 로그는 $LAB (기본 ~/lpa-final-v2) 아래에만 쓴다.
set -uo pipefail

MODE=${1:-}
SELF=$(readlink -f "$0")
LAB=${LAB:-$HOME/lpa-final-v2}
OLD=${LPA_OLD:-$HOME/lpa-lab}
V=$LAB/v2
HC=${LPA_HOST_CPUS:-0,2,4,6}
TCG=${LPA_TCG:-0}
BENCH=${LPA_BENCH:-$OLD/src/tools/adapt/bench}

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
# 실제 ELF 프로그램 경로 (셸 래퍼가 PATH 앞에 있어도 진짜 바이너리를 고른다)
prog() {
    local p
    for p in "/usr/bin/$1" "/bin/$1" "$(command -v "$1" 2>/dev/null)"; do
        [ -x "$p" ] && [ "$(head -c 4 "$p" | od -An -c | tr -d ' ')" = '177ELF' ] && { echo "$p"; return 0; }
    done
    return 1
}
group_ok() { case "${1:-}" in A|B|C1|C2) ;; *) die "그룹은 A, B, C1, C2 중 하나입니다" ;; esac; }
default_cells() {
    case "$1" in
        A) echo "A1-L1P2 A1-L6P1 A2 A3 A4" ;;
        B) echo "B1-L1P2 B1-L6P1 B2 B3" ;;
        C1) echo "C1" ;;
        C2) echo "C2" ;;
    esac
}

# 그룹의 셀 목록. LPA_CELLS 가 있으면 그 그룹에 속한 것만 고른다.
cells_for() {
    local c d out=
    d=$(default_cells "$1")
    for c in ${LPA_CELLS:-}; do case " $d " in *" $c "*) out="$out $c" ;; esac; done
    out=${out# }
    echo "${out:-$d}"
}

case "$MODE" in
    env|prep|check|run|run-bg|queue|queue-bg|status|table) ;;
    *) sed -n '2,23p' "$0"; exit 2 ;;
esac
mkdir -p "$LAB/logs" "$LAB/results" "$LAB/data" "$V"

# ---- env -------------------------------------------------------------------
if [ "$MODE" = env ]; then
    {
        echo "# lpa-v2 env $(date '+%Y-%m-%d %H:%M:%S %Z')"
        echo "host_kernel=$(uname -r)"
        echo "kvm=$(accel) ($(ls -l /dev/kvm 2>&1))"
        echo "cpu=$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -n 1)"
        echo "governor=$(governor) turbo=$(turbo) host_cpus_for_qemu=$HC"
        echo "--- lscpu -e"
        lscpu -e=CPU,CORE,SOCKET,MAXMHZ,ONLINE 2>&1
        echo "--- memory"
        free -m
        echo "--- disk"
        df -h "$LAB" "$HOME" /tmp 2>&1
        echo "--- power"
        cat /sys/class/power_supply/A*/online 2>/dev/null | sed 's/^/ac_online=/'
        echo "--- tools"
        for t in qemu-system-x86_64 busybox cpio tar pigz lz4 split taskset setpriv python3 gcc git curl minimap2 samtools psql; do
            p=$(command -v $t 2>/dev/null)
            if [ -n "$p" ]; then echo "$t=$p | $($t --version 2>&1 | head -n 1)"; else echo "$t=없음"; fi
        done
        ls -d /usr/lib/postgresql/* 2>/dev/null | sed 's/^/postgresql_dir=/'
        echo "--- existing lab ($OLD)"
        if [ -s "$OLD/real/kernels/SHA256" ]; then
            (cd "$OLD/real/kernels" && sha256sum -c SHA256 2>&1)
            echo "ours=$(cat "$OLD/real/ours" 2>/dev/null) orig=$(cat "$OLD/real/orig" 2>/dev/null)"
            echo "main_sha=$(cat "$OLD/main-sha" 2>/dev/null)"
        else
            echo "기존 lab 의 커널 이미지가 없습니다"
        fi
        [ -x "$OLD/real/pipebench" ] && echo "pipebench=$(sha256sum "$OLD/real/pipebench" | cut -d' ' -f1)"
        [ -s "$BENCH/analyze.py" ] && echo "analyze.py=$(sha256sum "$BENCH/analyze.py" | cut -d' ' -f1)"
        [ -s "$OLD/data/src-5.4.214.manifest" ] && sed 's/^/linux_data: /' "$OLD/data/src-5.4.214.manifest"
        for f in "$OLD"/results/real/*.csv; do
            [ -e "$f" ] || continue
            echo "previous A1 pilot: $(basename "$f")"
            grep -E '^# (kernel_sha256|tar_stream_sha256|tar_stream_bytes|initramfs|host_cpus|guest_cpu_use|boot_id)=' "$f" | sed 's/^# /    /'
        done
        echo "--- network"
        for u in https://github.com/zlib-ng/corpora https://ftp.sra.ebi.ac.uk/vol1/fastq/SRR065/SRR065390/ https://ftp.ncbi.nlm.nih.gov/genomes/all/GCF/000/002/985/; do
            echo "$u -> $(curl -sS -o /dev/null -m 15 -w '%{http_code}' -I "$u" 2>&1 | tail -n 1)"
        done
    } 2>&1 | tee "$LAB/env.txt"
    echo
    echo "저장: $LAB/env.txt"
    exit 0
fi

# ---- 게스트 init -------------------------------------------------------------
write_guest_files() {    # $1 = initramfs 뿌리
    mkdir -p "$1/opt/lpa"
    cat > "$1/init" <<'GUEST'
#!/bin/busybox sh
# V2 게스트. 한 줄 = pipebench exec 한 번. 측정 뒤 출력 무결성을 확인하고 출력을 지운다.
BB=/bin/busybox
$BB mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
$BB mount -t proc proc /proc || exit 1
$BB mount -t sysfs sysfs /sys || exit 1
$BB mount -t debugfs debugfs /sys/kernel/debug
$BB mount -t tmpfs -o size=50% tmpfs /tmp
echo 5 >/proc/sys/kernel/printk
export LC_ALL=C PATH=/usr/bin:/bin
unset GZIP PIGZ
S=/proc/sys/fs
SIG=/sys/kernel/debug/pipe_adapt/signal
getarg() { for a in $($BB cat /proc/cmdline); do case "$a" in "$1"=*) echo "${a#*=}" ;; esac; done; }
REPS=$(getarg lpa.reps); REPS=${REPS:-3}
PREP=$(getarg lpa.prep); PREP=${PREP:-1}
SEED=$(getarg lpa.seed); SEED=${SEED:-1}
GROUP=$($BB cat /opt/lpa/group)
CELLS=$(getarg lpa.cells | $BB tr ',' ' '); CELLS=${CELLS:-$($BB cat /opt/lpa/cells)}
if [ -e $S/pipe-adaptive ]; then KIND=ours; DEF="A64 A1M G3-S1 G4-S1"; else KIND=original; DEF="U64 U1M"; fi
CFGS=$(getarg lpa.cfgs | $BB tr ',' ' '); CFGS=${CFGS:-$DEF}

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
echo "BENCH_META kernel_kind=$KIND"
echo "BENCH_META group=$GROUP"
echo "BENCH_META cells=$CELLS"
echo "BENCH_META configs=$CFGS"
echo "BENCH_META reps=$REPS"
echo "BENCH_META prep_runs=$PREP"
echo "BENCH_META seed=$SEED"
echo "BENCH_META tmp_df=$($BB df -k /tmp | $BB tail -n 1 | $BB tr -s ' ' ' ')"
for t in /usr/bin/tar /usr/bin/pigz /usr/bin/lz4 /usr/bin/split /usr/bin/minimap2 /usr/bin/samtools; do
    [ -x $t ] && echo "BENCH_META version.${t##*/}=$($t --version 2>&1 | $BB head -n 1)"
done
[ -x /usr/bin/tar ] && echo "BENCH_META tar_defaults=$(/usr/bin/tar --show-defaults 2>&1)"
# 압축 해제용 tar (A3/B3): xtar 가 있으면 그것, 없으면 BusyBox tar
if [ -x /usr/bin/xtar ]; then XT=/usr/bin/xtar; XTK=gnu; else XT="$BB tar"; XTK=busybox; fi
[ -r /opt/lpa/xtar.note ] && echo "BENCH_META extract_tar=$($BB cat /opt/lpa/xtar.note)"

failed=0
# 그룹별 입력과 기준값
IN=; ARCH=; TAR_BYTES=0; REF=; ARCH_BYTES=0; ARCH_FILES=0
case "$GROUP" in
A|B)
    IN=/data/in; ARCH=/data/in.tar.lz4
    # 기준 tar 스트림: 길이와 해시. 압축 결과를 풀거나 조각을 이으면 이 스트림과 같아야 한다.
    TAR_BYTES=$(/usr/bin/tar --sort=name -cf - -C $IN . | $BB wc -c)
    REF=$(/usr/bin/tar --sort=name -cf - -C $IN . | $BB sha256sum | $BB cut -d' ' -f1)
    echo "BENCH_META tar_stream_bytes=$TAR_BYTES"
    echo "BENCH_META tar_stream_sha256=$REF"
    echo "BENCH_META data_files=$($BB find $IN -type f | $BB wc -l)"
    ARCH_BYTES=$($BB cat /opt/lpa/arch.bytes)
    ARCH_FILES=$($BB cat /opt/lpa/arch.files)
    asha=$(/usr/bin/lz4 -dc $ARCH | $BB sha256sum | $BB cut -d' ' -f1)
    echo "BENCH_META archive_bytes=$($BB stat -c %s $ARCH)"
    echo "BENCH_META archive_stream_bytes=$ARCH_BYTES"
    echo "BENCH_META archive_stream_sha256=$asha"
    if ! /usr/bin/lz4 -t $ARCH 2>/dev/null || [ "$asha" != "$($BB cat /opt/lpa/arch.sha256)" ]; then
        echo "BENCH_ERR archive check failed"; failed=$((failed + 1))
    fi ;;
C2)
    MMI=/data/c2/ref.mmi; R1=/data/c2/reads_1.fq; R2=/data/c2/reads_2.fq
    FQ_BYTES=$(( $($BB stat -c %s $R1) + $($BB stat -c %s $R2) ))
    C2REF=$($BB cat /opt/lpa/c2.sha256)
    echo "BENCH_META fastq_bytes=$FQ_BYTES"
    echo "BENCH_META fastq_reads=$(( $($BB wc -l < $R1) / 4 )) pairs"
    echo "BENCH_META mmi_bytes=$($BB stat -c %s $MMI)"
    echo "BENCH_META sam_multiset_sha256_host=$C2REF" ;;
C1)
    # PostgreSQL 전용 인스턴스: 일반 계정 lpapg(1000), 로컬 Unix socket 만, 서버는 CPU 2
    . /opt/lpa/pg.env
    $BB mkdir -p /dev/shm && $BB mount -t tmpfs -o mode=1777 tmpfs /dev/shm
    export PGHOST=/tmp/lpa-pgsock PGUSER=lpapg PGPORT=55432 TZ=UTC
    PGDATA=/tmp/lpa-pgdata
    $BB mkdir -p $PGDATA $PGHOST && $BB chown 1000:1000 $PGDATA $PGHOST
    pg_owner() { /usr/bin/setpriv --reuid=1000 --regid=1000 --clear-groups "$@"; }
    echo "BENCH_META version.postgres=$($PG_BIN/postgres --version)"
    echo "BENCH_META version.pg_dump=$($PG_BIN/pg_dump --version)"
    echo "BENCH_META pg_scale=$SCALE"
    if ! pg_owner $PG_BIN/initdb -D $PGDATA -L $PG_SHARE -U lpapg --locale=C --encoding=UTF8 -A trust > /tmp/initdb.log 2>&1; then
        echo "BENCH_ERR initdb failed"; $BB tail -n 15 /tmp/initdb.log; failed=$((failed + 1))
    fi
    if ! pg_owner /usr/bin/taskset -c 2 $PG_BIN/pg_ctl -D $PGDATA -l $PGDATA/server.log \
            -o "-k $PGHOST -p $PGPORT -c listen_addresses='' -c shared_buffers=128MB -c autovacuum=off -c jit=off" -w start > /tmp/pgctl.log 2>&1; then
        echo "BENCH_ERR pg_ctl start failed"; $BB tail -n 10 /tmp/pgctl.log; $BB tail -n 20 $PGDATA/server.log; failed=$((failed + 1))
    fi
    $PG_BIN/createdb lpa_bench || { echo "BENCH_ERR createdb"; failed=$((failed + 1)); }
    $PG_BIN/pgbench -i -s "$SCALE" -q lpa_bench > /tmp/pgbench.log 2>&1 || { echo "BENCH_ERR pgbench -i"; $BB tail -n 10 /tmp/pgbench.log; failed=$((failed + 1)); }
    PSQL="$PG_BIN/psql -X -At -v ON_ERROR_STOP=1"
    echo "BENCH_META pg_database_size=$($PSQL -d lpa_bench -c 'SELECT pg_database_size(current_database())')"
    echo "BENCH_META pg_rows=$($PSQL -d lpa_bench -c 'SELECT (SELECT count(*) FROM pgbench_accounts) || chr(32) || (SELECT count(*) FROM pgbench_tellers) || chr(32) || (SELECT count(*) FROM pgbench_branches) || chr(32) || (SELECT count(*) FROM pgbench_history)')"
    echo "BENCH_META pgdata_kb=$($BB du -sk $PGDATA | $BB cut -f1)"
    # 비교 기준: 덤프 내용(매번 바뀌는 \restrict 줄은 뺀다)과 테이블 내용
    pgdump() { $PG_BIN/pg_dump -Fp -Z 0 --no-owner --no-privileges "$@"; }
    filt() { $BB grep -Ev '^\\(un)?restrict '; }
    tabsha() {    # $1 = DB
        for tk in accounts:aid tellers:tid branches:bid; do
            printf '%s=' "${tk%%:*}"
            $PSQL -d "$1" -c "COPY (SELECT * FROM pgbench_${tk%%:*} ORDER BY ${tk##*:}) TO STDOUT" | sha
        done | $BB tr '\n' ' '
        printf 'history=%s' "$($PSQL -d "$1" -c 'SELECT count(*) FROM pgbench_history')"
    }
    sha() { $BB sha256sum | $BB cut -d' ' -f1; }
    SQL_BYTES=$(pgdump lpa_bench | $BB wc -c)
    PGREF=$(pgdump lpa_bench | filt | sha)
    TABREF=$(tabsha lpa_bench)
    echo "BENCH_META sql_stream_bytes=$SQL_BYTES"
    echo "BENCH_META sql_stream_sha256_without_restrict=$PGREF"
    echo "BENCH_META table_sha256=$TABREF" ;;
esac

runs=0; first=1
put() { echo "$2" >"$S/$1" 2>/dev/null || { echo "BENCH_ERR sysctl $1 $2"; failed=$((failed + 1)); }; }
setcfg() {
    [ -e $S/pipe-adaptive ] || return 0
    put pipe-adaptive 0
    case "$1" in
    G3-S1|G4-S1|G3-S1-m2|G4-S1-m2)
        # -m2: 최소 2 slot (Linux 기본 16 slot 보다 작게 줄일 수 있음)
        put pipe-adaptive-max-slots 256
        case "$1" in *-m2) put pipe-adaptive-min-slots 2 ;; *) put pipe-adaptive-min-slots 16 ;; esac
        put pipe-adaptive-window-ms 100
        put pipe-adaptive-params "0 0 0 0"
        case "$1" in G3-*) put pipe-adaptive-grow 3 ;; *) put pipe-adaptive-grow 4 ;; esac
        put pipe-adaptive-shrink 1
        put pipe-adaptive-debug 0
        put pipe-adaptive 1 ;;
    A64|A1M|off) ;;
    *) echo "BENCH_ERR unknown config $1"; failed=$((failed + 1)) ;;
    esac
}
sig() { if [ -r $SIG/$1 ]; then $BB cat $SIG/$1; else echo NA; fi; }
delta() { if [ "$1" = NA ] || [ "$2" = NA ]; then echo NA; else echo $(( $2 - $1 )); fi; }
sha() { $BB sha256sum | $BB cut -d' ' -f1; }

# one PHASE REP CELL CONFIG
one() {
    phase=$1 rep=$2 cell=$3 cfg=$4
    wl=${cell%%-*}
    size=; case "$cfg" in U1M|A1M) size="--size 1m" ;; esac
    hdr=; prefix=PREP_ROW,
    if [ "$phase" = M ]; then
        prefix=BENCH_ROW,
        if [ "$first" = 1 ]; then hdr=--header; first=0; fi
    fi
    lvl=1; thr=2; rd=1,2
    case "$cell" in *-L6P1) lvl=6; thr=1; rd=1 ;; esac
    out=/tmp/out
    $BB rm -rf $out; $BB mkdir -p $out
    setcfg "$cfg"
    runs=$((runs + 1))
    fw0=$(sig full_wait_ns); ew0=$(sig empty_wait_ns)
    PB="/usr/bin/taskset -c 3 /bin/pipebench exec --prefix $prefix $hdr --pin none --config $cfg --label $wl --variant $cell --warmup 0 --reps 1 $size"
    # shellcheck disable=SC2086
    case "$wl" in
    A1|B1)
        $PB --bytes "$TAR_BYTES" \
            -- /usr/bin/taskset -c 0 /usr/bin/tar --sort=name -cf - -C $IN . \
            -- /usr/bin/taskset -c "$rd" /opt/lpa/out-to $out/archive.tar.gz \
               /usr/bin/pigz "-$lvl" -b 128 -n -p "$thr" 2>/tmp/stderr </dev/null ;;
    A2|B2)
        $PB --bytes "$TAR_BYTES" \
            -- /usr/bin/taskset -c 0 /usr/bin/tar --sort=name -cf - -C $IN . \
            -- /usr/bin/taskset -c 1 /opt/lpa/out-to $out/archive.tar.lz4 \
               /usr/bin/lz4 -1 -q -zc - 2>/tmp/stderr </dev/null ;;
    A3|B3)
        $BB mkdir -p $out/tree
        $PB --bytes "$ARCH_BYTES" \
            -- /usr/bin/taskset -c 0 /usr/bin/lz4 -dc $ARCH \
            -- /usr/bin/taskset -c 1 $XT -xf - -C $out/tree 2>/tmp/stderr </dev/null ;;
    A4)
        $PB --bytes "$TAR_BYTES" \
            -- /usr/bin/taskset -c 0 /usr/bin/tar --sort=name -cf - -C $IN . \
            -- /usr/bin/taskset -c 1 /usr/bin/split -b 128M -d -a 5 - $out/part- 2>/tmp/stderr </dev/null ;;
    C2)
        $PB --bytes "$FQ_BYTES" \
            -- /usr/bin/taskset -c 0,1 /usr/bin/minimap2 -t 2 -ax sr $MMI $R1 $R2 \
            -- /usr/bin/taskset -c 2 /usr/bin/samtools sort -@ 1 -m 256M -O BAM \
               -T $out/sorttmp -o $out/aligned.bam - 2>/tmp/stderr </dev/null ;;
    C1)
        $PB --bytes "$SQL_BYTES" \
            -- /usr/bin/taskset -c 0 $PG_BIN/pg_dump -Fp -Z 0 --no-owner --no-privileges lpa_bench \
            -- /usr/bin/taskset -c 1 /opt/lpa/out-to $out/backup.sql.gz \
               /usr/bin/pigz -1 -b 128 -n -p 1 2>/tmp/stderr </dev/null ;;
    *)
        echo "BENCH_ERR unknown cell $cell"; failed=$((failed + 1)); return ;;
    esac
    st=$?
    fw1=$(sig full_wait_ns); ew1=$(sig empty_wait_ns)
    v=ok; note=
    [ "$st" = 0 ] || v="FAIL(exit_$st)"
    ob=0
    if [ "$v" = ok ]; then
        case "$wl" in
        A1|B1)
            ob=$($BB stat -c %s $out/archive.tar.gz)
            /usr/bin/pigz -t $out/archive.tar.gz 2>/dev/null || v="FAIL(pigz_-t)"
            [ "$v" != ok ] || [ "$(/usr/bin/pigz -dc $out/archive.tar.gz | sha)" = "$REF" ] || v="FAIL(content_differs)" ;;
        A2|B2)
            ob=$($BB stat -c %s $out/archive.tar.lz4)
            /usr/bin/lz4 -t $out/archive.tar.lz4 2>/dev/null || v="FAIL(lz4_-t)"
            [ "$v" != ok ] || [ "$(/usr/bin/lz4 -dc $out/archive.tar.lz4 | sha)" = "$REF" ] || v="FAIL(content_differs)" ;;
        A3|B3)
            ob=$(( $($BB du -sk $out/tree | $BB cut -f1) * 1024 ))
            nf=$($BB find $out/tree -type f | $BB wc -l)
            note="files=$nf"
            [ "$nf" = "$ARCH_FILES" ] || v="FAIL(file_count_${nf}_of_$ARCH_FILES)"
            if [ "$v" = ok ] && [ "$XTK" = gnu ]; then
                d=$(/usr/bin/lz4 -dc $ARCH | $XT -df - -C $out/tree 2>&1); ds=$?
                [ "$ds" = 0 ] && [ -z "$d" ] || { v="FAIL(tar_-d)"; echo "$d" | $BB head -n 5; }
            elif [ "$v" = ok ]; then
                d=$($BB diff -r -q $IN $out/tree 2>&1); ds=$?
                [ "$ds" = 0 ] && [ -z "$d" ] || { v="FAIL(diff_-r)"; echo "$d" | $BB head -n 5; }
            fi ;;
        A4)
            ob=$($BB cat $out/part-* | $BB wc -c)
            note="parts=$($BB ls $out | $BB grep -c '^part-')"
            [ "$($BB cat $out/part-* | sha)" = "$REF" ] || v="FAIL(content_differs)" ;;
        C2)
            ob=$($BB stat -c %s $out/aligned.bam)
            /usr/bin/samtools quickcheck -v $out/aligned.bam || v="FAIL(quickcheck)"
            if [ "$v" = ok ]; then
                nrec=$(/usr/bin/samtools view -c $out/aligned.bam)
                got=$(/usr/bin/samtools view $out/aligned.bam | $BB sort | sha)
                note="records=$nrec"
                [ "$got" = "$C2REF" ] || v="FAIL(sam_multiset_differs)"
            fi ;;
        C1)
            ob=$($BB stat -c %s $out/backup.sql.gz)
            /usr/bin/pigz -t $out/backup.sql.gz 2>/dev/null || v="FAIL(pigz_-t)"
            [ "$v" != ok ] || [ "$(/usr/bin/pigz -dc $out/backup.sql.gz | filt | sha)" = "$PGREF" ] || v="FAIL(content_differs)"
            # 설정마다 첫 측정 실행은 새 DB 에 실제로 복원해 테이블 내용을 비교한다
            if [ "$v" = ok ] && [ "$phase" = M ] && [ "$rep" = 1 ]; then
                $PG_BIN/dropdb --if-exists lpa_verify 2>/dev/null
                $PG_BIN/createdb lpa_verify || v="FAIL(createdb_verify)"
                if [ "$v" = ok ]; then
                    /usr/bin/pigz -dc $out/backup.sql.gz | $PSQL -q -d lpa_verify > /tmp/restore.log 2>&1 || { v="FAIL(restore)"; $BB tail -n 5 /tmp/restore.log; }
                fi
                if [ "$v" = ok ]; then
                    [ "$(tabsha lpa_verify)" = "$TABREF" ] || v="FAIL(restored_tables_differ)"
                fi
                note="restored=1"
                $PG_BIN/dropdb --if-exists lpa_verify 2>/dev/null
            fi ;;
        esac
    fi
    echo "REAL_VERIFY phase=$phase cell=$cell config=$cfg rep=$rep status=$v out_bytes=${ob:-0} stderr_bytes=$($BB stat -c %s /tmp/stderr) full_wait_ns=$(delta "$fw0" "$fw1") empty_wait_ns=$(delta "$ew0" "$ew1") $note"
    if [ "$v" != ok ]; then
        echo "BENCH_ERR real $cell $cfg rep $rep: $v"; failed=$((failed + 1))
        $BB head -n 5 /tmp/stderr
    fi
    $BB rm -rf $out
}

# 실행 순서: 준비 실행은 차례대로, 측정은 반복마다 워크로드 순서를 섞고(seed 고정) 설정 순서를 한 칸씩 돌린다.
$BB awk -v seed="$SEED" -v reps="$REPS" -v prep="$PREP" -v cells="$CELLS" -v cfgs="$CFGS" 'BEGIN {
    srand(seed); nc = split(cells, C, " "); nf = split(cfgs, F, " ")
    for (p = 1; p <= prep; p++) for (i = 1; i <= nc; i++) for (j = 1; j <= nf; j++) print "P", p, C[i], F[j]
    for (r = 1; r <= reps; r++) {
        for (i = 1; i <= nc; i++) o[i] = i
        for (i = nc; i > 1; i--) { k = int(rand() * i) + 1; t = o[i]; o[i] = o[k]; o[k] = t }
        for (i = 1; i <= nc; i++) { sh = (r - 1 + i - 1) % nf; for (j = 0; j < nf; j++) print "M", r, C[o[i]], F[(j + sh) % nf + 1] }
    }
}' > /tmp/schedule
echo "BENCH_META schedule_lines=$($BB wc -l < /tmp/schedule)"
$BB awk '$1 == "M" { k = $2; s[k] = s[k] " " $3 ":" $4 } END { for (r = 1; r in s; r++) print "REAL_ORDER rep=" r " order=" s[r] }' /tmp/schedule
while read -r ph rep cell cfg; do
    one "$ph" "$rep" "$cell" "$cfg"
done < /tmp/schedule
setcfg off
[ "$GROUP" = C1 ] && pg_owner $PG_BIN/pg_ctl -D $PGDATA -m fast -w stop > /dev/null 2>&1
echo "BENCH_META mem_available_end_kb=$($BB awk '/MemAvailable/ {print $2}' /proc/meminfo)"
echo "BENCH_DONE runs=$runs failed=$failed"
$BB sync
$BB sleep 1
$BB reboot -f
while :; do $BB sleep 1; done
GUEST
    cat > "$1/opt/lpa/out-to" <<'GUEST'
#!/bin/busybox sh
# 표준 출력만 파일로 돌리고 프로그램으로 바뀐다 (pipe 를 더 만들지 않는다).
out=$1
shift
exec "$@" >"$out"
GUEST
    chmod +x "$1/init" "$1/opt/lpa/out-to"
}

# 프로그램과 그 공유 라이브러리를 initramfs 에 복사하고 기록을 남긴다
add_prog() {    # $1 = 뿌리, $2 = 게스트에서의 이름, $3 = manifest, $4 = 호스트 경로(없으면 이름으로 찾는다)
    local root=$1 name=$2 src lib
    src=${4:-$(prog "$name")}
    [ -x "$src" ] || die "$name 실행 파일을 찾지 못했습니다"
    mkdir -p "$root/usr/bin" "$root/lib/x86_64-linux-gnu" "$root/lib64"
    cp -L "$src" "$root/usr/bin/$name"
    if ldd "$src" 2>/dev/null | grep -q 'not found'; then die "$name: ldd 에 not found 가 있습니다"; fi
    ldd "$src" 2>/dev/null | awk '$3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' | while read -r lib; do
        case "$lib" in
            */ld-linux-x86-64.so.2) cp -Ln "$lib" "$root/lib64/" 2>/dev/null ;;
            *) cp -Ln "$lib" "$root/lib/x86_64-linux-gnu/" 2>/dev/null ;;
        esac
        echo "  lib $lib $(sha256sum "$lib" | cut -d' ' -f1)" >> "$3"
    done
    {
        echo "$name $src $(sha256sum "$src" | cut -d' ' -f1) pkg=$(dpkg -S "$(readlink -f "$src")" 2>/dev/null | cut -d: -f1)"
        echo "  version $("$src" --version 2>&1 | head -n 1)"
    } >> "$3"
}

# 압축 해제(A3/B3)용 tar. 배포판 tar 가 extract 에서 openat2()(Linux 5.6 이상)를 쓰면 5.4 게스트에서
# "Function not implemented" 로 실패한다. 그래서 openat2 를 쓰지 않는 GNU tar 1.35 원본을 빌드해 쓴다.
# 빌드가 안 되면 BusyBox tar 로 대신하고 그 사실을 기록한다. LPA_XTAR=경로 로 직접 줄 수도 있다.
XTAR=; XTAR_NOTE=
build_xtar() {
    local t=$LAB/tools
    if [ -n "${LPA_XTAR:-}" ]; then XTAR=$LPA_XTAR; XTAR_NOTE="user-supplied $LPA_XTAR"; return 0; fi
    XTAR=$t/tar-1.35/src/tar
    if [ ! -x "$XTAR" ]; then
        mkdir -p "$t"
        echo "압축 해제용 GNU tar 1.35 를 원본 소스로 빌드합니다 (2-3분)..."
        (
            [ -d "$HOME/gcc11bin" ] && export PATH=$HOME/gcc11bin:$PATH
            cd "$t" || exit 1
            [ -s tar-1.35.tar.xz ] || curl -fsSL --retry 3 -o tar-1.35.tar.xz https://ftp.gnu.org/gnu/tar/tar-1.35.tar.xz ||
                curl -fsSL --retry 3 -o tar-1.35.tar.xz https://ftpmirror.gnu.org/tar/tar-1.35.tar.xz || exit 1
            rm -rf tar-1.35 && mkdir tar-1.35 && "$(prog tar)" -xJf tar-1.35.tar.xz --strip-components=1 -C tar-1.35 || exit 1
            cd tar-1.35 || exit 1
            FORCE_UNSAFE_CONFIGURE=1 ./configure --disable-nls --without-selinux --without-posix-acls --without-xattrs \
                CFLAGS="-O2 -std=gnu17" > ../tar-configure.log 2>&1 || exit 1
            make -j"$(nproc)" > ../tar-make.log 2>&1 || exit 1
        )
    fi
    if [ -x "$XTAR" ] && "$XTAR" --version | head -n 1 | grep -q 'GNU tar'; then
        XTAR_NOTE="GNU tar 1.35 built from $(sha256sum "$t/tar-1.35.tar.xz" 2>/dev/null | cut -d' ' -f1) tar-1.35.tar.xz (ftp.gnu.org), configure --disable-nls --without-selinux --without-posix-acls --without-xattrs CFLAGS=-O2 -std=gnu17, $(gcc --version | head -n 1)"
        return 0
    fi
    echo "주의: GNU tar 빌드 실패 ($t/tar-configure.log, $t/tar-make.log). 압축 해제는 BusyBox tar 로 대신합니다."
    XTAR=; XTAR_NOTE="busybox tar (GNU tar build failed)"
    return 0
}

# ---- C1: PostgreSQL 과 C1 전용 커널 -------------------------------------------------
PGM=; PG_BIN=; PG_SHARE=; PG_LIB=
pg_paths() {
    PGM=${LPA_PG_MAJOR:-$(ls /usr/lib/postgresql 2>/dev/null | sort -V | tail -n 1)}
    PG_BIN=/usr/lib/postgresql/$PGM/bin; PG_SHARE=/usr/share/postgresql/$PGM; PG_LIB=/usr/lib/postgresql/$PGM/lib
    local t
    [ -n "$PGM" ] || die "PostgreSQL 이 없습니다. 설치: sudo apt install postgresql"
    for t in postgres initdb pg_ctl pg_dump psql createdb dropdb pgbench; do
        [ -x "$PG_BIN/$t" ] || die "$PG_BIN/$t 가 없습니다. 설치: sudo apt install postgresql postgresql-contrib"
    done
    [ -s "$PG_SHARE/postgres.bki" ] || die "$PG_SHARE/postgres.bki 가 없습니다"
    [ -s "$PG_LIB/plpgsql.so" ] || die "$PG_LIB/plpgsql.so 가 없습니다"
    prog setpriv > /dev/null || die "setpriv 가 없습니다 (util-linux)"
}
# 프로그램을 같은 절대 경로로 복사 (PostgreSQL 은 자기 위치로 share/lib 경로를 찾는다)
add_abs() {    # $1 = 뿌리, $2 = 호스트 경로, $3 = manifest
    local root=$1 src=$2 lib
    mkdir -p "$root/$(dirname "$src")" "$root/lib/x86_64-linux-gnu" "$root/lib64"
    cp -L "$src" "$root/$src"
    if ldd "$src" 2>/dev/null | grep -q 'not found'; then die "$src: ldd 에 not found 가 있습니다"; fi
    ldd "$src" 2>/dev/null | awk '$3 ~ /^\// { print $3 } $1 ~ /^\// { print $1 }' | while read -r lib; do
        case "$lib" in
            */ld-linux-x86-64.so.2) cp -Ln "$lib" "$root/lib64/" 2>/dev/null ;;
            *) [ -e "$root/lib/x86_64-linux-gnu/$(basename "$lib")" ] ||
                   { cp -Ln "$lib" "$root/lib/x86_64-linux-gnu/" 2>/dev/null; echo "  lib $lib $(sha256sum "$lib" | cut -d' ' -f1)" >> "$3"; } ;;
        esac
    done
    echo "$src $(sha256sum "$src" | cut -d' ' -f1) pkg=$(dpkg -S "$(readlink -f "$src")" 2>/dev/null | cut -d: -f1)" >> "$3"
}
add_pg() {    # $1 = 뿌리, $2 = manifest, $3 = scale 파일 폴더
    local root=$1 mf=$2 t
    pg_paths
    add_prog "$root" setpriv "$mf"
    for t in postgres initdb pg_ctl pg_dump psql createdb dropdb pgbench; do add_abs "$root" "$PG_BIN/$t" "$mf"; done
    mkdir -p "$root/$PG_LIB" "$root/$(dirname "$PG_SHARE")" "$root/usr/share" "$root/etc"
    for t in plpgsql.so dict_snowball.so; do add_abs "$root" "$PG_LIB/$t" "$mf"; done
    cp -a "$PG_SHARE" "$root/$PG_SHARE"
    cp -a /usr/share/zoneinfo "$root/usr/share/zoneinfo"
    ln -sf busybox "$root/bin/sh"
    printf 'root:x:0:0:root:/root:/bin/sh\nlpapg:x:1000:1000:lpa postgres:/tmp:/bin/sh\n' > "$root/etc/passwd"
    printf 'root:x:0:\nlpapg:x:1000:\n' > "$root/etc/group"
    printf 'passwd: files\ngroup: files\nshadow: files\nhosts: files\n' > "$root/etc/nsswitch.conf"
    {
        echo "PG_BIN=$PG_BIN"; echo "PG_SHARE=$PG_SHARE"; echo "SCALE=$(cat "$3/scale")"
    } > "$root/opt/lpa/pg.env"
    echo "postgresql major $PGM: $("$PG_BIN/postgres" --version), share $PG_SHARE ($(du -sk "$PG_SHARE" | cut -f1) KB), scale $(cat "$3/scale")" >> "$mf"
    apt-cache policy "postgresql-$PGM" 2>/dev/null | head -n 3 | sed 's/^/  /' >> "$mf"
}
ksrc() { git -C "$1" log -1 --format=%h --abbrev=9 -- . ':(exclude)tools' ':(exclude)README.md' ':(exclude).gitignore'; }
# 기존 측정 커널 설정에 CONFIG_NET, CONFIG_UNIX 만 켜서 두 커널을 같은 방식으로 다시 빌드한다
build_c1_kernels() {
    local kind src k base b out t gp
    gp=${LPA_GCC_BIN:-$HOME/gcc11bin}
    mkdir -p "$LAB/kernels"
    for kind in orig ours; do
        if [ "$kind" = ours ]; then k=$OK; src=${LPA_SRC_OURS:-$OLD/src}; else k=$VK; src=${LPA_VANILLA:-$HOME/lpa-vanilla}; fi
        out=$LAB/kernels/bzImage-c1-$kind-$k
        [ -s "$out" ] && [ -s "$LAB/kernels/config-c1-$kind-$k" ] && { echo "C1 커널 $kind 이미 있음: $out"; continue; }
        [ -d "$src" ] || die "$kind 커널 소스 $src 가 없습니다"
        [ "$(ksrc "$src")" = "$k" ] || die "$src 의 커널 코드($(ksrc "$src"))가 측정 커널($k)과 다릅니다"
        base=$OLD/real/kernels/config-$kind-$k
        b=$LAB/build-c1-$kind
        echo "C1 커널($kind, $k)을 빌드합니다: CONFIG_NET=y CONFIG_UNIX=y 추가 (10-20분)..."
        mkdir -p "$b"; cp "$base" "$b/.config"
        "$src/scripts/config" --file "$b/.config" -e NET -e UNIX
        (
            [ -d "$gp" ] && export PATH=$gp:$PATH
            make -C "$src" O="$b" olddefconfig > "$LAB/logs/c1-kernel-$kind.log" 2>&1 &&
                make -C "$src" O="$b" -j"$(nproc)" bzImage >> "$LAB/logs/c1-kernel-$kind.log" 2>&1
        ) || { tail -n 15 "$LAB/logs/c1-kernel-$kind.log"; die "C1 커널($kind) 빌드 실패 ($LAB/logs/c1-kernel-$kind.log)"; }
        for t in NET UNIX; do
            grep -q "^CONFIG_$t=y" "$b/.config" || die "C1 커널($kind)에 CONFIG_$t=y 가 없습니다"
        done
        cp "$b/arch/x86/boot/bzImage" "$out"
        cp "$b/.config" "$LAB/kernels/config-c1-$kind-$k"
        "$src/scripts/diffconfig" "$base" "$b/.config" > "$LAB/kernels/diffconfig-c1-$kind.txt" 2>&1
        echo "  toolchain: $( ( [ -d "$gp" ] && export PATH=$gp:$PATH; gcc --version | head -n 1 ) )" >> "$LAB/kernels/diffconfig-c1-$kind.txt"
    done
    "${LPA_VANILLA:-$HOME/lpa-vanilla}/scripts/diffconfig" "$LAB/kernels/config-c1-orig-$VK" "$LAB/kernels/config-c1-ours-$OK" \
        > "$LAB/kernels/diffconfig-c1-orig-vs-ours.txt" 2>&1
    (cd "$LAB/kernels" && sha256sum bzImage-c1-* config-c1-* > SHA256-c1)
    echo "C1 커널: $(cut -c1-16 "$LAB/kernels/SHA256-c1" | tr '\n' ' ')"
    echo "기존 측정 커널 대비 바뀐 설정 수: orig $(grep -c . "$LAB/kernels/diffconfig-c1-orig.txt"), ours $(grep -c . "$LAB/kernels/diffconfig-c1-ours.txt") (줄 수, toolchain 줄 포함)"
}

# $1 = 이미지 이름, $2 = 그룹, $3 = 입력 폴더(또는 c2 폴더), $4 = 아카이브(A/B), $5.. = 프로그램
build_ir() {
    local name=$1 group=$2 data=$3 arch=$4 ir=$V/ir-$1 mf=$V/$1.manifest p
    shift 4
    rm -rf "$ir"; : > "$mf"
    mkdir -p "$ir/bin" "$ir/dev" "$ir/proc" "$ir/sys" "$ir/tmp" "$ir/data" "$ir/usr/bin"
    cp "${ADAPT_BUSYBOX:-$(command -v busybox)}" "$ir/bin/busybox"
    cp "$OLD/real/pipebench" "$ir/bin/pipebench"
    chmod +x "$ir/bin/busybox" "$ir/bin/pipebench"
    write_guest_files "$ir"
    echo "$group" > "$ir/opt/lpa/group"
    default_cells "$group" > "$ir/opt/lpa/cells"
    echo "busybox $(command -v busybox) $(sha256sum "$ir/bin/busybox" | cut -d' ' -f1)" >> "$mf"
    echo "pipebench $OLD/real/pipebench $(sha256sum "$ir/bin/pipebench" | cut -d' ' -f1)" >> "$mf"
    for p in "$@"; do add_prog "$ir" "$p" "$mf"; done
    # glibc 가 스레드 종료 때 실행 중에 여는 라이브러리 (ldd 에 안 나온다)
    for p in /lib/x86_64-linux-gnu/libgcc_s.so.1 /usr/lib/x86_64-linux-gnu/libgcc_s.so.1; do
        if [ -e "$p" ]; then
            cp -Ln "$p" "$ir/lib/x86_64-linux-gnu/" 2>/dev/null
            echo "  lib $p $(sha256sum "$p" | cut -d' ' -f1) (dlopen)" >> "$mf"
            break
        fi
    done
    if [ "$group" = A ] || [ "$group" = B ]; then
        if [ -n "$XTAR" ]; then add_prog "$ir" xtar "$mf" "$XTAR"; fi
        echo "extract_tar: $XTAR_NOTE" >> "$mf"
        echo "$XTAR_NOTE" > "$ir/opt/lpa/xtar.note"
    fi
    if [ "$group" = C1 ]; then
        add_pg "$ir" "$mf" "$data"
    elif [ "$group" = C2 ]; then
        mkdir -p "$ir/data/c2"
        cp -l "$data/ref.mmi" "$data/reads_1.fq" "$data/reads_2.fq" "$ir/data/c2/" 2>/dev/null ||
            cp "$data/ref.mmi" "$data/reads_1.fq" "$data/reads_2.fq" "$ir/data/c2/"
        cp "$data/sam.sha256" "$ir/opt/lpa/c2.sha256"
    else
        cp -al "$data" "$ir/data/in" 2>/dev/null || cp -a "$data" "$ir/data/in"
        cp -l "$arch" "$ir/data/in.tar.lz4" 2>/dev/null || cp "$arch" "$ir/data/in.tar.lz4"
        cp "$arch.sha256" "$ir/opt/lpa/arch.sha256"
        cp "$arch.bytes" "$ir/opt/lpa/arch.bytes"
        cp "$arch.files" "$ir/opt/lpa/arch.files"
    fi
    (cd "$ir" && find . | cpio -o -H newc -R 0:0 --quiet | pigz -1 > "$V/$name.cpio.gz")
    rm -rf "$ir"
    echo "initramfs $name.cpio.gz $(sha256sum "$V/$name.cpio.gz" | cut -d' ' -f1)" >> "$mf"
    echo "$name: $(du -h "$V/$name.cpio.gz" | cut -f1), sha256 $(sha256sum "$V/$name.cpio.gz" | cut -c1-16)..."
}

# 입력 폴더로 lz4 아카이브를 한 번 만든다 (A3/B3 의 고정 입력)
make_archive() {    # $1 = 입력 폴더, $2 = 아카이브 경로
    local tar lz4
    tar=$(prog tar); lz4=$(prog lz4)
    if [ ! -s "$2.sha256" ] || [ ! -s "$2" ]; then
        "$tar" --sort=name -cf - -C "$1" . | "$lz4" -1 -q -zc - > "$2" || die "아카이브 생성 실패"
        "$lz4" -t "$2" 2>/dev/null || die "lz4 -t 실패: $2"
        "$lz4" -dc "$2" | sha256sum | cut -d' ' -f1 > "$2.sha256"
        "$lz4" -dc "$2" | wc -c > "$2.bytes"
        find "$1" -type f | wc -l > "$2.files"
    fi
    echo "archive $2: $(stat -c %s "$2") bytes, stream $(cat "$2.bytes") bytes, files $(cat "$2.files"), stream sha256 $(cut -c1-16 "$2.sha256")..., file sha256 $(sha256sum "$2" | cut -c1-16)..."
}

data_manifest() {    # $1 = 폴더
    echo "files=$(find "$1" -type f | wc -l)"
    echo "bytes=$(find "$1" -type f -printf '%s\n' | awk '{s += $1} END {print s}')"
    echo "content_sha256=$(cd "$1" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1)"
    echo "tar_stream_bytes=$("$(prog tar)" --sort=name -cf - -C "$1" . | wc -c)"
}

need_old() {
    [ -s "$OLD/real/kernels/SHA256" ] || die "$OLD/real/kernels 에 기존 커널 이미지가 없습니다 (lpa-real.sh prep 결과가 필요)"
    (cd "$OLD/real/kernels" && sha256sum -c --quiet SHA256) || die "기존 커널 이미지의 해시가 기록과 다릅니다"
    [ -x "$OLD/real/pipebench" ] || die "$OLD/real/pipebench 가 없습니다"
    [ -s "$BENCH/analyze.py" ] || die "$BENCH/analyze.py 가 없습니다"
    OK=$(cat "$OLD/real/ours"); VK=$(cat "$OLD/real/orig")
}

# ---- prep ------------------------------------------------------------------
if [ "$MODE" = prep ]; then
    G=${2:-}; group_ok "$G"
    need_old
    [ "${FORCE:-0}" = 1 ] || ! pgrep qemu-system > /dev/null || die "측정(QEMU)이 돌고 있습니다. 준비 작업은 측정을 흔들어서 끝난 뒤에 하세요"
    for t in busybox cpio pigz; do command -v $t > /dev/null || die "$t 가 없습니다"; done
    "$(prog tar)" --version | head -n 1 | grep -q 'GNU tar' || die "tar 가 GNU tar 가 아닙니다"
    echo "커널: 수정 $OK, 원본 $VK (기존 이미지 재사용, 해시 확인됨)"
    case "$G" in
    A)
        prog lz4 > /dev/null || die "lz4 가 없습니다. 설치: sudo apt install lz4"
        D=$OLD/data/src-5.4.214
        [ -s "$D.manifest" ] || die "$D 데이터가 없습니다 (lpa-real.sh prep 결과가 필요)"
        cat "$D.manifest"
        build_xtar
        make_archive "$D" "$LAB/data/linux-src.tar.lz4"
        S=$LAB/data/A-small
        rm -rf "$S"; mkdir -p "$S"; cp -a "$D/${LPA_SMALL_SUBDIR:-Documentation}" "$S/"
        rm -f "$LAB/data/A-small.tar.lz4"*; make_archive "$S" "$LAB/data/A-small.tar.lz4"
        build_ir A-full A "$D" "$LAB/data/linux-src.tar.lz4" tar pigz lz4 split taskset
        build_ir A-small A "$S" "$LAB/data/A-small.tar.lz4" tar pigz lz4 split taskset ;;
    B)
        prog lz4 > /dev/null || die "lz4 가 없습니다. 설치: sudo apt install lz4"
        C=$LAB/data/corpora
        FILES="dickens mozilla mr nci ooffice osdb reymont samba sao webster x-ray xml"
        if [ ! -s "$C/silesia/xml" ]; then
            echo "Silesia 를 내려받습니다 (zlib-ng/corpora, 약 200 MB)..."
            rm -rf "$C"
            git clone --depth 1 --filter=blob:none --sparse https://github.com/zlib-ng/corpora.git "$C" > "$LAB/logs/silesia-clone.log" 2>&1 &&
                git -C "$C" sparse-checkout set silesia >> "$LAB/logs/silesia-clone.log" 2>&1 ||
                die "Silesia 내려받기 실패 ($LAB/logs/silesia-clone.log)"
        fi
        D=$LAB/data/silesia
        rm -rf "$D"; mkdir -p "$D"
        for f in $FILES; do
            [ -s "$C/silesia/$f" ] || die "Silesia 파일 $f 이 없습니다"
            cp "$C/silesia/$f" "$D/"
        done
        {
            echo "source=https://github.com/zlib-ng/corpora silesia/ commit $(git -C "$C" rev-parse HEAD 2>/dev/null || echo unknown)"
            data_manifest "$D"
            (cd "$D" && for f in $FILES; do echo "file $f $(stat -c %s "$f") $(sha256sum "$f" | cut -d' ' -f1)"; done)
        } > "$D.manifest"
        cat "$D.manifest"
        build_xtar
        rm -f "$LAB/data/silesia.tar.lz4"*; make_archive "$D" "$LAB/data/silesia.tar.lz4"
        S=$LAB/data/B-small
        rm -rf "$S"; mkdir -p "$S"; cp "$D/xml" "$D/ooffice" "$S/"
        rm -f "$LAB/data/B-small.tar.lz4"*; make_archive "$S" "$LAB/data/B-small.tar.lz4"
        build_ir B-full B "$D" "$LAB/data/silesia.tar.lz4" tar pigz lz4 taskset
        build_ir B-small B "$S" "$LAB/data/B-small.tar.lz4" tar pigz lz4 taskset ;;
    C2)
        prog minimap2 > /dev/null && prog samtools > /dev/null || die "minimap2 또는 samtools 가 없습니다. 설치: sudo apt install minimap2 samtools"
        D=$LAB/data/c2; mkdir -p "$D"
        PAIRS=${LPA_PAIRS:-250000}
        if [ ! -s "$D/ref.fa" ]; then
            echo "reference(WBcel235)를 내려받습니다 (약 30 MB)..."
            curl -fL --retry 3 -o "$D/ref.fa.gz" https://ftp.ncbi.nlm.nih.gov/genomes/all/GCF/000/002/985/GCF_000002985.6_WBcel235/GCF_000002985.6_WBcel235_genomic.fna.gz ||
                die "reference 내려받기 실패"
            gzip -dc "$D/ref.fa.gz" > "$D/ref.fa" || die "reference 압축 해제 실패"
        fi
        if [ ! -s "$D/reads_2.fq" ] || [ "$(cat "$D/pairs" 2>/dev/null)" != "$PAIRS" ]; then
            echo "SRR065390 의 앞 $PAIRS pair 를 내려받습니다 (필요한 만큼만 받고 끊습니다)..."
            # 파일 앞부분만 범위 요청(Range)으로 받아 디스크에 쌓는다. 연결이 끊기면 받은 곳부터 이어 받는다.
            # gzip 앞부분만 풀어도 앞쪽 레코드는 온전하므로, 필요한 줄 수가 나올 때까지 받는 양을 늘린다.
            ENA=${LPA_ENA_URL:-https://ftp.sra.ebi.ac.uk/vol1/fastq/SRR065/SRR065390}
            for mate in 1 2; do
                part=$D/SRR065390_${mate}.part.gz
                lg=$LAB/logs/ena-$mate.log
                want=$((4 * PAIRS)); target=${LPA_FQ_BYTES:-$((PAIRS * 160))}
                echo "start $(date '+%H:%M:%S') target $target bytes" >> "$lg"
                for round in 1 2 3 4; do
                    fails=0
                    while :; do
                        have=$(stat -c %s "$part" 2>/dev/null || echo 0)
                        [ "$have" -ge "$target" ] && break
                        if curl -fsSL --connect-timeout 30 --max-time 600 -r "$have-$((target - 1))" \
                                "$ENA/SRR065390_${mate}.fastq.gz" >> "$part" 2>> "$lg"; then
                            # 받은 것이 없으면 파일 끝이다
                            [ "$(stat -c %s "$part" 2>/dev/null || echo 0)" -gt "$have" ] || break
                        else
                            fails=$((fails + 1))
                            echo "  FASTQ $mate: 연결 실패 $fails 번 (받은 양 $(stat -c %s "$part" 2>/dev/null || echo 0) / $target 바이트), 10초 뒤 이어 받습니다"
                            [ "$fails" -ge 12 ] && die "FASTQ $mate 내려받기 실패 ($lg)"
                            sleep 10
                        fi
                    done
                    gzip -dc "$part" 2>/dev/null | head -n "$want" > "$D/reads_${mate}.fq"
                    [ "$(wc -l < "$D/reads_${mate}.fq")" -eq "$want" ] && break
                    target=$((target * 2))
                    echo "  FASTQ $mate: 줄이 모자라 $target 바이트까지 더 받습니다"
                done
                [ "$(wc -l < "$D/reads_${mate}.fq")" -eq "$want" ] || die "FASTQ $mate 의 줄 수가 모자랍니다 ($lg)"
                echo "  FASTQ $mate: $(stat -c %s "$part") 바이트 받음, $PAIRS 레코드"
                echo "done $(date '+%H:%M:%S') $(stat -c %s "$part") bytes" >> "$lg"
            done
            echo "$PAIRS" > "$D/pairs"
            rm -f "$D/sam.sha256"
        fi
        diff <(awk 'NR%4==1 {sub(/\/[12]$/, "", $1); print $1}' "$D/reads_1.fq") \
             <(awk 'NR%4==1 {sub(/\/[12]$/, "", $1); print $1}' "$D/reads_2.fq") > /dev/null || die "두 FASTQ 의 read 이름이 짝이 맞지 않습니다"
        awk 'NR%4==1 && substr($0,1,1)!="@" {b=1} NR%4==3 && substr($0,1,1)!="+" {b=1} NR%4==2 {l=length($0)} NR%4==0 && length($0)!=l {b=1} END {exit b}' "$D/reads_1.fq" "$D/reads_2.fq" ||
            die "FASTQ 레코드 형식이 맞지 않습니다"
        if [ ! -s "$D/ref.mmi" ]; then
            echo "minimap2 인덱스를 만듭니다..."
            "$(prog minimap2)" -x sr -d "$D/ref.mmi" "$D/ref.fa" 2> "$LAB/logs/mmi.log" || die "인덱스 생성 실패 ($LAB/logs/mmi.log)"
        fi
        # 기준 해시: 게스트와 같은 경로(minimap2 -> samtools sort -> BAM -> samtools view)로 한 번 만든다.
        # minimap2 의 SAM 을 바로 쓰면 float 태그(de:f:0.0200)가 BAM 을 거친 값(de:f:0.02)과 글자가 달라진다.
        c2_ref_hash() {    # $1 = 폴더
            local tmp
            tmp=$(mktemp -d "$LAB/c2ref.XXXXXX")
            "$(prog minimap2)" -t 2 -ax sr "$1/ref.mmi" "$1/reads_1.fq" "$1/reads_2.fq" 2> "$LAB/logs/c2-ref.log" |
                "$(prog samtools)" sort -@ 1 -m 256M -O BAM -T "$tmp/sorttmp" -o "$tmp/ref.bam" - 2>> "$LAB/logs/c2-ref.log" ||
                { rm -rf "$tmp"; die "기준 실행 실패 ($LAB/logs/c2-ref.log)"; }
            "$(prog samtools)" view "$tmp/ref.bam" | LC_ALL=C sort | sha256sum | cut -d' ' -f1 > "$1/sam.sha256"
            echo "records=$("$(prog samtools)" view -c "$tmp/ref.bam")" > "$1/sam.records"
            rm -rf "$tmp"
        }
        if [ ! -s "$D/sam.sha256" ] || [ ! -s "$D/sam.records" ]; then
            echo "기준 정렬 결과의 해시를 계산합니다 (호스트에서 한 번 실행)..."
            c2_ref_hash "$D"
        fi
        {
            echo "reference=NCBI GCF_000002985.6 WBcel235, reads=ENA SRR065390 first $PAIRS pairs (원본 묶음의 MD5 는 확인하지 않음: 앞부분만 받음)"
            (cd "$D" && sha256sum ref.fa.gz ref.mmi reads_1.fq reads_2.fq 2>/dev/null)
            echo "sam_multiset_sha256=$(cat "$D/sam.sha256") $(cat "$D/sam.records") (minimap2 | samtools sort -> samtools view, LC_ALL=C sort)"
        } > "$D.manifest"
        cat "$D.manifest"
        # 작은 입력: 앞 1만 pair
        S=$LAB/data/c2-small; mkdir -p "$S"
        head -n 40000 "$D/reads_1.fq" > "$S/reads_1.fq"; head -n 40000 "$D/reads_2.fq" > "$S/reads_2.fq"
        ln -f "$D/ref.mmi" "$S/ref.mmi" 2>/dev/null || cp "$D/ref.mmi" "$S/ref.mmi"
        c2_ref_hash "$S"
        build_ir C2-full C2 "$D" - minimap2 samtools taskset
        build_ir C2-small C2 "$S" - minimap2 samtools taskset ;;
    C1)
        pg_paths
        echo "PostgreSQL $PGM: $("$PG_BIN/postgres" --version)"
        build_c1_kernels
        D=$LAB/data/c1-full; S=$LAB/data/c1-small; mkdir -p "$D" "$S"
        echo "${LPA_PG_SCALE:-10}" > "$D/scale"; echo 1 > "$S/scale"
        build_ir C1-full C1 "$D" - pigz taskset
        build_ir C1-small C1 "$S" - pigz taskset
        {
            echo "c1 kernels (CONFIG_NET=y, CONFIG_UNIX=y added to the measurement configs):"
            sed 's/^/  /' "$LAB/kernels/SHA256-c1"
            echo "  diff orig-vs-ours: $(tr '\n' ';' < "$LAB/kernels/diffconfig-c1-orig-vs-ours.txt")"
        } >> "$V/C1-full.manifest" ;;
    esac
    cat "$V/$G-full.manifest" > "$LAB/manifest-$G.txt"
    {
        echo "kernels:"; sed 's/^/  /' "$OLD/real/kernels/SHA256"
        echo "main_sha=$(cat "$OLD/main-sha" 2>/dev/null) ours_kernel_code=$OK orig=$VK"
        echo "analyze.py $(sha256sum "$BENCH/analyze.py" | cut -d' ' -f1)"
    } >> "$LAB/manifest-$G.txt"
    cmdlog "lpa-v2 prep $G: initramfs $(sha256sum "$V/$G-full.cpio.gz" | cut -c1-16)"
    echo "준비 끝 ($LAB/manifest-$G.txt). 다음: bash $0 check $G"
    exit 0
fi

# ---- 한 번 부팅하고 CSV 로 꺼낸다 ---------------------------------------------
# $1 = orig|ours, $2 = 이미지 이름, $3 = 결과 폴더, $4 = tag, $5 = reps, $6 = prep, $7 = 설정 목록, $8 = 셀 목록, $9 = seed
boot() {
    local kind=$1 ir=$2 outdir=$3 tag=$4 reps=$5 prep=$6 cfgs=$7 cells=$8 seed=$9
    local k kimg ac st stamp log out rows ncfg ncell group
    local -a qemu meta
    group=${ir%%-*}
    if [ "$kind" = ours ]; then k=$OK; else k=$VK; fi
    ncfg=$(echo "$cfgs" | wc -w); ncell=$(echo "$cells" | wc -w)
    kimg=$OLD/real/kernels/bzImage-$kind-$k
    [ "$group" = C1 ] && kimg=$LAB/kernels/bzImage-c1-$kind-$k
    [ -s "$kimg" ] || { echo "REAL_RESULT: FAIL (커널 이미지 없음: $kimg)"; return 1; }
    rows=$(( ncell * ncfg * reps ))
    ac=$(accel)
    qemu=(qemu-system-x86_64)
    if [ "$ac" = kvm ]; then qemu+=(-enable-kvm -cpu host)
    elif [ "$TCG" != 1 ]; then echo "REAL_RESULT: FAIL (/dev/kvm 을 쓸 수 없음)"; return 1
    else qemu+=(-cpu max); fi
    [ "$TCG" = 1 ] || qemu=(taskset -c "$HC" "${qemu[@]}")
    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    mkdir -p "$outdir"
    log=$LAB/logs/v2-$group-$kind-$k-$tag-$stamp.log
    out=$outdir/v2-$group-$kind-$k-$tag
    [ "$ac" = kvm ] || out=$out-tcg
    out=$out.csv
    echo "REAL: $group $kind kernel $k, $ac, $ir, cfgs [$cfgs], cells [$cells], $rows rows expected"
    cmdlog "v2 $group $kind: qemu -kernel $kimg -initrd $V/$ir.cpio.gz lpa.reps=$reps lpa.prep=$prep lpa.seed=$seed lpa.cfgs=$cfgs lpa.cells=$cells (taskset $HC, $ac) -> $out"
    timeout "${BENCH_TIMEOUT:-28800}" "${qemu[@]}" \
        -kernel "$kimg" -initrd "$V/$ir.cpio.gz" \
        -append "console=ttyS0 panic=-1 oops=panic lpa.reps=$reps lpa.prep=$prep lpa.seed=$seed lpa.cfgs=$(echo "$cfgs" | tr ' ' ',') lpa.cells=$(echo "$cells" | tr ' ' ',')" \
        -m "${BENCH_MEM:-4G}" -smp 4,sockets=4,cores=1,threads=1 -no-reboot \
        -display none -monitor none -serial stdio < /dev/null > "$log" 2>&1
    st=$?
    [ "$st" = 0 ] || { echo "REAL_RESULT: FAIL (QEMU exit $st; $log)"; return 1; }
    grep -a '^REAL_VERIFY\|^REAL_ORDER' "$log" > "${out%.csv}.verify.txt"
    cp "$log" "${out%.csv}.console.log"
    meta=(--meta "kernel_commit=$k" --meta "kernel_source_commit=$k" --meta "kernel_kind=$kind"
          --meta "kernel_sha256=$(sha256sum "$kimg" | cut -d' ' -f1)"
          --meta "accel=$ac" --meta "date_utc=$stamp" --meta "workloads=v2-$group"
          --meta "initramfs=$ir $(sha256sum "$V/$ir.cpio.gz" | cut -d' ' -f1)"
          --meta "tools_commit=$(git -C "$OLD/src" rev-parse --short=9 HEAD 2>/dev/null || echo unknown)"
          --meta "host_cpu=$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo | head -n 1)"
          --meta "host_governor=$(governor)" --meta "host_turbo=$(turbo)" --meta "host_cpus=$HC"
          --meta "vcpu_pinning=qemu process taskset only, no 1:1 vcpu pinning"
          --meta "qemu=$(qemu-system-x86_64 --version | head -n 1)"
          --meta "guest=${BENCH_MEM:-4G} smp 4,sockets=4,cores=1,threads=1"
          --meta "guest_cpu_use=producer 0 (C2: 0-1), consumer 1 (L1P2: 1-2, C2: 2), pipebench 3, C1 postgres server 2"
          --meta "tag=$tag")
    [ "$ac" = kvm ] || meta+=(--meta "WARNING=tcg run, not a measurement")
    if python3 "$BENCH/analyze.py" extract "$log" --out "$out" --rows "$rows" "${meta[@]}"; then
        echo "REAL_RESULT: OK ($rows rows, 무결성 $(grep -c 'status=ok' "${out%.csv}.verify.txt")/$(grep -c '^REAL_VERIFY' "${out%.csv}.verify.txt") -> $out)"
    else
        echo "REAL_RESULT: FAIL ($log)"
        grep -a 'BENCH_ERR\|BENCH_DONE\|FAIL\|Out of memory\|Kernel panic' "$log" | tail -n 8
        return 1
    fi
}

# 두 커널의 CSV 를 한 표로. 요약 CSV 와 실행별 폴더도 쓴다.
table() {    # $1 = 결과 폴더, $2 = 그룹, $3 = tag
    python3 - "$1" "$2" "$3" <<'PY'
import csv, glob, os, re, statistics, sys
d, group, tag = sys.argv[1:4]
rows, boots = [], {}
for path in sorted(glob.glob(f'{d}/v2-{group}-*-{tag}*.csv')):
    text = open(path, newline='').read().splitlines()
    meta = dict(l[2:].split('=', 1) for l in text if l.startswith('# ') and '=' in l)
    body = [l for l in text if not l.startswith('#')]
    ver = {}
    vp = path[:-4] + '.verify.txt'
    if os.path.exists(vp):
        for l in open(vp):
            if l.startswith('REAL_VERIFY'):
                kv = dict(x.split('=', 1) for x in l.split()[1:] if '=' in x)
                ver[(kv['phase'], kv['cell'], kv['config'], kv['rep'])] = kv
    seen = {}
    for r in csv.DictReader(body):
        k = (r['variant'], r['config'])
        seen[k] = seen.get(k, 0) + 1
        r['_rep'] = seen[k]
        r['_boot'] = meta.get('boot_id', '?')
        r['_kind'] = meta.get('kernel_kind', '?')
        r['_ver'] = ver.get(('M', r['variant'], r['config'], str(seen[k])), {})
        rows.append(r)
    boots[meta.get('kernel_kind', '?')] = (meta.get('boot_id', '?'), meta.get('accel', '?'), os.path.basename(path))
if not rows:
    sys.exit(f'결과 CSV 가 없습니다: {d}/v2-{group}-*-{tag}*.csv')
order = ['U64', 'U1M', 'A64', 'A1M', 'G3-S1', 'G4-S1', 'G3-S1-m2', 'G4-S1-m2']
cells = []
for r in rows:
    if r['variant'] not in cells:
        cells.append(r['variant'])
cells.sort()
out = []
P = out.append
P(f'# {group} {tag}')
for kind, (b, ac, name) in sorted(boots.items()):
    P(f'- {kind}: boot_id {b}, {ac}, {name}')
P('- 예약 slot: 원본은 대상 pipe 의 F_GETPIPE_SZ(getpipe_sz), 수정 커널은 시스템 전체 total_slots 의 증가분(약 10 ms 표본). 두 범위는 서로 비교하지 않는다.')
P('- 대기(ns): 수정 커널의 debugfs signal 전역 값의 실행 전후 차이. 원본과 수집이 꺼진 설정은 NA 또는 0.')
summ = [['group', 'tag', 'cell', 'config', 'kernel_kind', 'boot_id', 'n', 'elapsed_ms_median', 'elapsed_ms_iqr',
         'elapsed_ms_min', 'elapsed_ms_max', 'throughput_MBps_median', 'time_vs_U64_pct', 'throughput_gain_vs_U64_pct',
         'reserved_avg_slots', 'reserved_peak_slots', 'reserved_src', 'grow', 'shrink', 'denied', 'decide',
         'full_wait_ms', 'empty_wait_ms', 'verify_ok', 'out_bytes']]
def iqr(v):
    if len(v) < 2:
        return 0.0
    q = statistics.quantiles(v, n=4, method='inclusive')
    return q[2] - q[0]
for cell in cells:
    P(f'\n## {cell}')
    P('| 설정 | n | 시간 ms 중앙값 (최소-최대) | IQR | MiB/s | U64 대비 시간 | U64 대비 처리량 | 예약 평균 slot | 최대 | grow | shrink | decide | writer 대기 ms | 무결성 | 예약 출처 |')
    P('|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|')
    med, thr = {}, {}
    for c in order:
        g = [r for r in rows if r['variant'] == cell and r['config'] == c]
        if not g:
            continue
        el = [float(r['elapsed_ms']) for r in g]
        f = lambda k: statistics.median(float(r[k]) for r in g)
        med[c] = statistics.median(el); thr[c] = f('throughput_MBps')
        tb = f"{100 * med[c] / med['U64']:.1f}%" if 'U64' in med else '-'
        qb = f"{100 * (thr[c] / thr['U64'] - 1):+.1f}%" if 'U64' in thr and thr['U64'] else '-'
        def w(key):
            v = [r['_ver'].get(key, 'NA') for r in g]
            v = [float(x) / 1e6 for x in v if x not in ('NA', '')]
            return statistics.median(v) if v else None
        fw, ew = w('full_wait_ns'), w('empty_wait_ns')
        ok = sum(1 for r in g if r['_ver'].get('status') == 'ok')
        ob = [int(r['_ver'].get('out_bytes', 0) or 0) for r in g]
        P(f"| {c} | {len(g)} | {med[c]:.0f} ({min(el):.0f}-{max(el):.0f}) | {iqr(el):.0f} | {thr[c]:.1f} | {tb} | {qb}"
          f" | {f('reserved_avg_slots'):.1f} | {f('reserved_peak_slots'):.0f} | {f('grow'):.0f} | {f('shrink'):.0f} | {f('decide'):.0f}"
          f" | {'NA' if fw is None else f'{fw:.0f}'} | {ok}/{len(g)} | {g[0]['reserved_src']} |")
        summ.append([group, tag, cell, c, g[0]['_kind'], g[0]['_boot'], len(g), f'{med[c]:.1f}', f'{iqr(el):.1f}',
                     f'{min(el):.1f}', f'{max(el):.1f}', f'{thr[c]:.2f}',
                     f"{100 * med[c] / med['U64']:.2f}" if 'U64' in med else '',
                     f"{100 * (thr[c] / thr['U64'] - 1):.2f}" if 'U64' in thr and thr['U64'] else '',
                     f"{f('reserved_avg_slots'):.1f}", f"{f('reserved_peak_slots'):.0f}", g[0]['reserved_src'],
                     f"{f('grow'):.0f}", f"{f('shrink'):.0f}", f"{f('denied'):.0f}", f"{f('decide'):.0f}",
                     '' if fw is None else f'{fw:.1f}', '' if ew is None else f'{ew:.1f}', f'{ok}/{len(g)}',
                     int(statistics.median(ob)) if ob else ''])
    if 'U64' in thr and 'U1M' in thr and thr['U64']:
        gain = 100 * (thr['U1M'] / thr['U64'] - 1)
        band = '<5' if gain < 5 else '5-<15' if gain < 15 else '15-<30' if gain < 30 else '>=30'
        P(f"큰 pipe 의 이득: 100 x (Q_U1M / Q_U64 - 1) = {gain:+.1f}%  (구간 {band}%)")
    if 'A1M' in thr:
        for c in ('G3-S1', 'G4-S1', 'G3-S1-m2', 'G4-S1-m2'):
            if c in thr and thr['A1M']:
                P(f"{c}: 고정 1 MiB(A1M) 대비 성능 유지율 {100 * thr[c] / thr['A1M']:.1f}%"
                  + (f", A64 대비 처리량 {100 * (thr[c] / thr['A64'] - 1):+.1f}%" if thr.get('A64') else ''))
text = '\n'.join(out) + '\n'
base = f'{d}/{group}-{tag}'
open(base + '-summary.md', 'w').write(text)
with open(base + '-summary.csv', 'w', newline='') as fcsv:
    csv.writer(fcsv).writerows(summ)
# 실행별 폴더: <results>/<group>-<tag>/<workload>/<boot-id>/<config>/<run-id>/
fields = [k for k in rows[0] if not k.startswith('_')]
for r in rows:
    p = f"{d}/{group}-{tag}-runs/{r['workload']}/{r['_boot']}/{r['config']}/{r['variant']}-rep{r['_rep']:02d}"
    os.makedirs(p, exist_ok=True)
    with open(p + '/bench.csv', 'w', newline='') as fo:
        wr = csv.DictWriter(fo, fieldnames=fields); wr.writeheader(); wr.writerow({k: r[k] for k in fields})
    with open(p + '/verify.txt', 'w') as fo:
        fo.write(' '.join(f'{k}={v}' for k, v in r['_ver'].items()) + '\n')
print(text)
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

# ---- status / table ----------------------------------------------------------
if [ "$MODE" = status ]; then
    date '+지금 %m/%d %H:%M'
    if pgrep qemu-system > /dev/null; then echo "QEMU 실행 중"; else echo "QEMU 없음"; fi
    [ -s "$LAB/logs/queue.log" ] && { echo "--- queue"; tail -n 12 "$LAB/logs/queue.log"; }
    for f in "$LAB"/logs/run-*.log; do
        [ -e "$f" ] || continue
        echo "--- $(basename "$f")"; grep -E '^(START|REAL|ALL DONE|큰 pipe|G[34]-S1:|\||## |# )' "$f" | tail -n "${LPA_TAIL:-60}"
    done
    L=$(ls -t "$LAB"/logs/v2-*.log 2>/dev/null | head -n 1)
    [ -n "$L" ] && echo "지금(또는 마지막) 부팅: $(basename "$L"), 끝난 실행 $(grep -ac '^REAL_VERIFY' "$L")개 / 예정 $(grep -a 'schedule_lines' "$L" | cut -d= -f2), 실패 $(grep -ac '^BENCH_ERR' "$L")개"
    exit 0
fi
if [ "$MODE" = table ]; then
    group_ok "${2:-}"; table "$LAB/results" "$2" "${3:-p2}"; exit 0
fi

# 여기부터는 준비된 이미지가 필요하다
if [ "$MODE" = check ] || [ "$MODE" = run ] || [ "$MODE" = run-bg ]; then
    G=${2:-}; group_ok "$G"
    [ -s "$V/$G-full.cpio.gz" ] || die "먼저 bash $0 prep $G 를 실행하세요"
    need_old
    CELLS=$(cells_for "$G")
fi

# ---- check: 작은 입력, 화면에 바로 ---------------------------------------------
if [ "$MODE" = check ]; then
    FORCE=1 host_ready
    say "작은 입력으로 두 커널에서 실행과 무결성 확인 ($G)"
    rm -f "$LAB"/results/check/v2-"$G"-*
    boot orig "$G-small" "$LAB/results/check" check 1 1 "U64 U1M" "$CELLS" 7 &&
        boot ours "$G-small" "$LAB/results/check" check 1 1 "A64 A1M G3-S1 G4-S1" "$CELLS" 7 ||
        die "동작 확인 실패. 위 출력을 붙여 주세요."
    table "$LAB/results/check" "$G" check
    echo "동작 확인 통과 (성능 값은 작은 입력이라 참고용). 다음: bash $0 run $G p1"
    exit 0
fi

# 한 단계 실행: $1 = 그룹, $2 = 단계 이름
phase_run() {
    local G=$1 PH=$2 reps prep order seed cells rlog kind cfgs
    cells=$(cells_for "$G")
    # A1 의 Phase 1 은 PR #32 의 예비 결과(같은 커널·입력·옵션·CPU 배치)를 재사용한다
    case "$G:$PH:${LPA_CELLS:-}" in A:p1*:) cells="A2 A3 A4" ;; esac
    case "$PH" in
        p1*) reps=3; prep=1; order="orig"; seed=101 ;;
        p4*) reps=10; prep=2; order="ours orig"; seed=404 ;;
        m2*) reps=10; prep=2; order="ours"; seed=505 ;;
        *)   reps=10; prep=2; order="orig ours"; seed=202 ;;
    esac
    reps=${LPA_REPS:-$reps}; prep=${LPA_PREP:-$prep}; order=${LPA_ORDER:-$order}
    rlog=$LAB/logs/run-$G-$PH.log
    {
        echo "START $(date '+%m/%d %H:%M') $G $PH ours $OK orig $VK reps $reps prep $prep order [$order] cells [$cells] host-cpus $HC governor $(governor) turbo $(turbo)"
        for kind in $order; do
            cfgs="U64 U1M"; [ "$kind" = ours ] && cfgs="A64 A1M G3-S1 G4-S1"
            case "$PH:$kind" in m2*:ours) cfgs="A64 A1M G3-S1-m2 G4-S1-m2" ;; esac
            cfgs=${LPA_CFGS:-$cfgs}
            boot "$kind" "$G-full" "$LAB/results" "$PH" "$reps" "$prep" "$cfgs" "$cells" "$seed"
        done
        table "$LAB/results" "$G" "$PH"
        echo "ALL DONE $(date '+%m/%d %H:%M')"
    } >> "$rlog" 2>&1
}

INHIBIT=()
systemd-inhibit --what=sleep:idle true > /dev/null 2>&1 && INHIBIT=(systemd-inhibit --what=sleep:idle --why="lpa v2")

if [ "$MODE" = run ]; then
    PH=${3:-}; case "$PH" in [a-z0-9]*) ;; *) die "단계 이름을 주세요: bash $0 run $G p1" ;; esac
    host_ready
    [ -e "$LAB/logs/run-$G-$PH.log" ] && grep -q '^ALL DONE' "$LAB/logs/run-$G-$PH.log" &&
        die "$G $PH 는 이미 끝났습니다. 다른 이름을 쓰세요 (예: p2b, p4b)"
    nohup "${INHIBIT[@]}" bash "$SELF" run-bg "$G" "$PH" > /dev/null 2>&1 &
    echo "$G $PH 를 백그라운드로 시작했습니다. 확인: bash $0 status"
    exit 0
fi
if [ "$MODE" = run-bg ]; then
    phase_run "$G" "${3:-p2}"
    exit 0
fi

# ---- queue: 여러 단계를 차례로 ---------------------------------------------------
if [ "$MODE" = queue ]; then
    shift
    [ $# -ge 1 ] || die "예: bash $0 queue A:p1 B:p1 A:p2 B:p2"
    host_ready
    need_old
    for item in "$@"; do
        g=${item%%:*}; group_ok "$g"
        [ "$g" != C1 ] || [ -s "$V/C1-full.cpio.gz" ] || die "먼저 bash $0 prep C1 을 실행하세요"
        [ -s "$V/$g-full.cpio.gz" ] || die "먼저 bash $0 prep $g 를 실행하세요"
    done
    nohup "${INHIBIT[@]}" bash "$SELF" queue-bg "$@" > /dev/null 2>&1 &
    echo "차례로 시작했습니다: $*   확인: bash $0 status"
    exit 0
fi
if [ "$MODE" = queue-bg ]; then
    shift
    need_old
    for item in "$@"; do
        echo "$(date '+%m/%d %H:%M') 시작 $item" >> "$LAB/logs/queue.log"
        phase_run "${item%%:*}" "${item##*:}"
        echo "$(date '+%m/%d %H:%M') 끝 $item" >> "$LAB/logs/queue.log"
    done
    echo "$(date '+%m/%d %H:%M') QUEUE DONE" >> "$LAB/logs/queue.log"
    exit 0
fi
