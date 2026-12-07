# 최종 실제 워크로드 비교 실험 지시서 V2

2026-12-07. 이 문서의 비교 기준은 **원본 Linux 5.4.214와 프로젝트의 5.4.214 수정 커널을 같은 QEMU/KVM 환경에서 실행**하는 것이다. 실험 담당자는 아래 순서에 따라 환경과 데이터를 준비하고, 아홉 워크로드의 비교 결과와 검증 기록을 남긴다. 기존 노트북 직접 부팅 지시서는 별도 실험에 해당한다. [기존 계획서](README.md) · [직접 부팅 지시서](04-ubuntu-comparison-instructions.md)

## 1. 확인한 구현과 측정 결과

- 원본은 `6a0d8f94f`, 수정 빌드 기준은 `ff40c98bd00cf14b3622340873f9ded538c0d25b`다. 후자의 커널 코드 SHA는 `2bdbf48ff`다. 결과 브랜치 `d90837d8ae23`의 `lpa-real.sh`와 CSV는 실험 도구·근거로 사용한다. [2차 결과 PR](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/29) · [재측정 및 예비실험 PR](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/32)
- 합성 워크로드에서 G3-S1과 G4-S1은 모두 재측정에서도 #22 기준을 통과했다. W1 긴 전송의 다른 코어 처리량은 두 조합 모두 고정 1 MiB의 약 95%였고, 평균 예약은 G3 약 58 slot과 G4 약 218 slot이었다. W1의 원본 대비 수정 OFF 차이도 재측정에서 약 7% 남았다. 원인은 미확인이다. [결과와 재현성 검증](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/30#issuecomment-7468826016) · [정책 선정 논의](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/33)
- A1에 해당하는 예비실험은 Linux 소스 전체 65,708개 파일과 940,820,480바이트의 tar 스트림을 사용했다. `-1 -p 2`, `-6 -p 1` 각각 2개 부팅 라운드, 설정당 준비 1회와 측정 3회를 수행했다. G3/G4의 시간 단축은 U64 대비 약 2%였고, 64 KiB와 1 MiB의 처리량 비는 약 1.025–1.029였다. 무결성은 96/96 통과했다. 압축 연산 병목은 이 작은 차이에 대한 가설이며 CPU·대기 진단으로 확인한다. C1/C2 결과는 해당 PR에 없다. [예비실험 표와 조건](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/30#issuecomment-7468826016)

이번에는 U64 대비 실제 애플리케이션 성능, A1M 대비 성능 유지와 예약 용량, 압축·저장·계산 비용과 pipe 대기 및 문맥 전환의 관계를 확인한다. 개선, 차이 없음, 악화, 미실행을 모두 기록한다.

## 2. 비교 설정과 CPU 배치

| ID | 커널 | 대상 pipe | 목적 |
|---|---|---|---|
| U64 | 원본 | 64 KiB 기본값 확인 | 주 기준선 |
| U1M | 원본 | `--size 1m` | 큰 pipe의 이득 확인 |
| A64 | 수정 | adaptive off, 기본 64 KiB 확인 | 원본 대비 수정 OFF 차이 |
| A1M | 수정 | adaptive off, `--size 1m` | 동일 커널 내 고정 대조 |
| G3-S1 | 수정 | on, grow 3, shrink 1 | 처리량·예약량 비교 |
| G4-S1 | 수정 | on, grow 4, shrink 1 | 정책 간 비교 |

주 결과는 G3-S1/U64이며 G4-S1/U64도 함께 표시한다. A64/U64는 수정 OFF 차이, G3-S1/A64는 적응 기능을 켠 순효과(수집·판단·resize 비용 포함), G3-S1/A1M은 성능과 예약량의 교환 관계, G3-S1/G4-S1은 정책 차이다. G4에도 같은 대조를 적용한다. 필요한 워크로드는 원본 또는 수정 OFF에서 `--size 128k`, `256k`, `512k`를 추가한다.

현재 기본 파라미터에서 G3는 writer 대기 2% 이상과 pipe가 비어 있었던 시간 5% 이상을 함께 보고, G4는 가득 찬 적이 있는 창에서 절반 미만 점유 시간 10% 이상을 본다. S1은 최대 점유가 용량의 1/4 미만인 창 10개가 이어지면 반으로 줄이도록 요청한다. 확대·축소 후 실제 크기는 범위·UID 예산·점유 상태에도 좌우된다. [정책 구현과 기본값](../../policy/README.md)

같은 노트북, KVM, 게스트 4 GiB와 4 vCPU를 사용한다. 기존 i5-1240P에서는 `0,2,4,6`이 물리 P코어 한 개당 스레드 하나였다. `lscpu -e=CPU,CORE,SOCKET,MAXMHZ,ONLINE`으로 실제 장비를 확인한 뒤 재사용한다. 같은 CPU 유형, governor `performance`, turbo off, 전원 연결, 온도·부하 조건을 두 커널에서 유지하고 기록한다. `taskset`의 호스트 CPU 집합 제한과 QEMU 개별 vCPU의 1:1 고정 여부는 별개로 기록한다.

주 실험은 생산자 게스트 CPU 0, 소비자 1, sampler 3이다. A1의 기존 L1-P2를 재현할 때는 소비자 `1,2`, L6-P1은 `1`이다. 동일 코어 민감도 분석에서는 두 단계의 허용 CPU를 같은 물리 코어에 해당하는 게스트 CPU 0으로 통일하고 sampler는 3에 둔다. 소비자 스레드 수를 유지하며 CPU 집합만 바꾸고, 같은 코어의 결과는 별도 표에 둔다. C1 서버는 CPU 2에 고정한다. 필요시 미고정 조건을 별도 추가한다.

## 3. 호스트·커널 준비와 A1 재사용

호스트 Ubuntu에서 실제 설치 버전과 빈 공간을 확인한다. 아래 설치 명령은 패키지가 없는 경우에 사용한다. C1/C2 패키지는 해당 단계에서 설치하고 두 커널에 같은 ELF 바이너리와 라이브러리를 공급한다. `apt-cache policy`와 실행 파일의 `--version`, `sha256sum`, `ldd`를 기록한다. 오래된 커널과의 glibc 호환 여부는 두 게스트의 smoke에서 확인한다. [Ubuntu 패키지 목록](https://packages.ubuntu.com/) · [기존 KVM 빌드 의존성](../../README.md)

```bash
sudo apt-get update
sudo apt-get install build-essential flex bison bc libelf-dev libssl-dev \
  cpio gzip python3 qemu-system-x86 busybox-static git curl xz-utils \
  tar pigz lz4 coreutils util-linux ripgrep
```

아래는 새 작업의 경로 예시다. 기존 checkout과 빌드가 있으면 `REPO`, `OURS`, `VAN`, `LPA_BUILD_OURS`, `LPA_BUILD_VAN`을 검증된 경로로 설정한다. `LAB`은 새 전용 디렉터리로 잡는다. 중복 전체 clone이나 새 배포판 디스크 이미지는 필요 없다.

```bash
set -euo pipefail
REPO=$(git rev-parse --show-toplevel)
LAB="$HOME/lpa-final-v2"
OURS="$LAB/src"
VAN="$LAB/vanilla"
MAIN=ff40c98bd00cf14b3622340873f9ded538c0d25b
mkdir -p "$LAB" "$LAB/results"
git -C "$REPO" fetch origin main results/2026-12-07
git -C "$REPO" worktree add --detach "$OURS" "$MAIN"
git -C "$REPO" worktree add --detach "$VAN" 6a0d8f94f
git -C "$REPO" show d90837d8ae23:tools/adapt/bench/results/real/lpa-real.sh > "$LAB/lpa-real.sh"
```

빌드 산출물이 없으면 기존 `run_bench.sh smoke --only W6`를 `OURS`에서 실행해 작성한다. 원본은 같은 실행기에 `--src "$VAN"`을 지정한다. `ADAPT_BUILD`를 다르게 부여한다. 기존 빌드 재사용 시 `bench-commit`, `.config`, `bzImage` 해시를 먼저 검사한다. `HOST_CPUS`는 2절에서 결정한 호스트 CPU 목록이다. smoke는 기능 검사로 분류한다. KVM을 쓸 수 없다면 `--allow-tcg` smoke로 준비만 확인하고 성능은 `not_run`으로 기록한다.

```bash
cd "$OURS"
LPA_BUILD_OURS="$LAB/build-ours"
LPA_BUILD_VAN="$LAB/build-vanilla"
ADAPT_BUILD="$LPA_BUILD_OURS" bash tools/adapt/bench/run_bench.sh smoke --only W6 --host-cpus "$HOST_CPUS"
ADAPT_BUILD="$LPA_BUILD_VAN" bash tools/adapt/bench/run_bench.sh smoke --only W6 --host-cpus "$HOST_CPUS" --src "$VAN"
export LAB LPA_BUILD_OURS LPA_BUILD_VAN
export LPA_REPO="$REPO" LPA_VANILLA="$VAN" LPA_HOST_CPUS="$HOST_CPUS" LPA_SHA="$MAIN"
bash "$LAB/lpa-real.sh" prep
bash "$LAB/lpa-real.sh" check
```

`prep`는 기존 빌드에서 커널을 복사하고, 원본 소스를 `git archive`로 풀고, tar·pigz·taskset ELF와 `ldd`가 찾은 라이브러리를 initramfs에 넣는다. `LAB` 내부의 준비 경로를 재생성하므로 실험 전용 디렉터리에서 실행한다. 예비 A1을 다시 잴 필요가 있으면 고유 라운드 이름으로 `LPA_REPS=3 LPA_PREP=1 bash "$LAB/lpa-real.sh" run A`와 `run B`를 순서대로 실행한다. `status`, `REAL_RESULT`, 각 라운드의 CSV 행 수와 `verify.txt`를 함께 확인한다. `run`은 백그라운드 시작이고 `ALL DONE` 한 줄만으로는 두 부팅의 성공을 보장할 수 없다. [실제 스크립트와 결과](https://github.com/DBSRYDL/linux-pipe-adaptive/tree/d90837d8ae23/tools/adapt/bench/results/real)

기존 A1은 Phase 1 입력으로 재사용할 수 있다. 커널 SHA·환경·tar 스트림 해시·두 압축 프로필·CPU 배치가 일치하는지 확인한다. 기존 3회×2부팅은 Phase 2의 조건당 10회와 구분한다. 정식 A1을 수행한다면 별도 이름으로 `LPA_REPS=10 LPA_PREP=2`를 적용한다. `run B`만 부팅 순서가 반대로 하드코딩되어 있으므로 두 번째 순서를 반대로 하려면 이전 파일이 없는 새 실험 디렉터리에서 A/B를 쓴다.

## 4. A2–C2에서 재사용할 실행 경로

`lpa-real.sh`는 A1 전용이다. 다른 프로그램은 같은 `pipebench exec` 바이너리와 같은 두 `bzImage`를 쓴다. 아래 initramfs 준비·콘솔 명령은 기존 도구를 조합하는 방법이다. 반복과 수집을 완전 자동화하려면 PR #32의 `write_guest_files`·`boot`를 참고한 별도 래퍼 작업이 필요하다.

**호스트에서 준비.** `LAB/real/initramfs-full.cpio.gz`를 그룹별로 새 staging 디렉터리에 풀고, 필요한 프로그램·라이브러리·데이터만 추가한다. A는 기존 `/data/src`를 사용한다. B/C 이미지는 Linux 소스 트리를 빼고 해당 그룹 자료만 넣어 메모리를 절약한다. trusted ELF의 `ldd`를 확인하고 라이브러리와 실제 ELF interpreter를 각 절대 경로에 배치한다. `not found`가 있으면 이미지를 만들기 전에 해결한다. 대형 lib 경로를 통째로 복사하는 대신 구체적인 의존 파일을 기록한다. `tar`, `pigz`, `lz4`, `split`, `taskset`은 예시에서 각각 `/usr/bin/` 경로를 쓴다. C1/C2 추가 경로는 각 절을 따른다.

```bash
IR=$(mktemp -d "$LAB/initramfs-v2.XXXXXX")
gzip -dc "$LAB/real/initramfs-full.cpio.gz" | (cd "$IR" && cpio -idmu --quiet)
ln -s busybox "$IR/bin/sh"
```

예를 들어 A2–A4에 필요한 파일은 다음처럼 추가한다. 바이너리가 심볼릭 링크라면 `-L`로 실제 내용을 복사한다. 동일 방법으로 B와 C에 필요한 ELF를 추가한다. 실행 파일 외의 별도 데이터와 라이브러리가 필요한 프로그램은 각 절을 확인한다.

```bash
for exe in /usr/bin/lz4 /usr/bin/split; do
  ldd "$exe" > "$LAB/$(basename "$exe").ldd"
  if rg 'not found' "$LAB/$(basename "$exe").ldd"; then exit 1; fi
  cp -L --parents "$exe" "$IR"
  while IFS= read -r lib; do
    cp -L --parents "$lib" "$IR"
  done < <(ldd "$exe" | awk '$3 ~ /^\// {print $3} $1 ~ /^\// {print $1}')
done
```

격리된 staging에서 기존 A1 전용 `/init`을 아래 콘솔 진입용 init으로 교체한다. `DATA_TAG`는 그룹과 데이터 버전을 나타낸다. initramfs는 그룹당 한 번 만들고 두 커널에서 같은 hash를 사용한다. QEMU 명령은 호스트의 상호작용 가능한 터미널에서 직접 실행하고 콘솔을 별도 기록한다. vCPU의 1:1 매핑이 필요하면 측정 시작 전에 호스트의 `ps -T -p "$QEMU_PID" -o tid,comm`에서 `CPU n/KVM` 스레드를 식별하고 `taskset -pc <물리 코어의 호스트 CPU 번호> <해당 TID>`로 각각 고정한 뒤 readback을 저장한다. 스레드 이름으로 식별되지 않으면 QMP `query-cpus-fast`의 `cpu-index`와 `thread-id`를 사용한다.

```bash
cat > "$IR/init" <<'INIT'
#!/bin/busybox sh
BB=/bin/busybox
$BB mount -t devtmpfs devtmpfs /dev || exit 1
exec </dev/console >/dev/console 2>&1
$BB mount -t proc proc /proc || exit 1
$BB mount -t sysfs sysfs /sys || exit 1
$BB mount -t debugfs debugfs /sys/kernel/debug || exit 1
$BB mount -t tmpfs -o size=50% tmpfs /tmp || exit 1
export PATH=/usr/bin:/bin LC_ALL=C
exec /bin/sh
INIT
chmod +x "$IR/init"
(cd "$IR" && find . | cpio -o -H newc -R 0:0 --quiet | gzip -1 > "$LAB/$DATA_TAG.cpio.gz")
sha256sum "$LAB/$DATA_TAG.cpio.gz"
taskset -c "$HOST_CPUS" qemu-system-x86_64 -enable-kvm -cpu host \
  -kernel "$KERNEL_IMAGE" -initrd "$LAB/$DATA_TAG.cpio.gz" \
  -append 'console=ttyS0 panic=-1 oops=panic' -m 4G \
  -smp 4,sockets=4,cores=1,threads=1 -no-reboot \
  -display none -monitor none -serial stdio
```

`KERNEL_IMAGE`는 `$LAB/real/kernels/`에 있는 원본 또는 수정 `bzImage-*`로 지정한다. 호스트에서 콘솔 캡처가 필요하면 `script --flush`로 셸 세션을 녹화하고 그 터미널 안에서 QEMU를 띄운다. 사전 확인은 `uname -a`, `/proc/sys/kernel/random/boot_id`, `kvm-clock`, 실제 CPU 4개, `/proc/sys/fs/pipe-adaptive`의 유무, `df -h /tmp`, `/proc/meminfo`다. 기존 runner가 하는 것처럼 로그와 예상 행 수를 검증한다. 수동 콘솔 행을 모을 때는 CSV 헤더를 하나만 둔다. 파일이 필요한 워크로드는 게스트를 끄기 전에 해시와 검증 결과를 콘솔에 기록한다. 출력물 전체 보관이 필요하면 두 커널에서 동일한 별도 출력 디스크·마운트 조건을 구성한다.

**게스트에서 설정과 측정.** 각 실행의 `CFG`는 2절 ID, `WORKLOAD`는 A1–C2, `VARIANT`는 데이터·옵션·배치가 드러나는 이름, `INPUT_BYTES`는 표준 작업량이다. `RUN_ID`는 부팅 내에서 고유하게 정한다. `WR_CPUS`, `RD_CPUS`는 2절의 게스트 CPU 집합이다. 아래 함수는 기존 `pipebench`를 한 번 호출하는 콘솔 명령이며 저장소에 새 실행기를 추가할 필요가 없다.

```sh
set -o pipefail
unset GZIP PIGZ
RUN_OUT="/tmp/lpa/$RUN_ID"
/bin/busybox mkdir -p "$RUN_OUT"
set_cfg() {
    FIXED=
    case "$CFG" in
        U64|U1M) test ! -e /proc/sys/fs/pipe-adaptive || return 1 ;;
        A64|A1M|G3-S1|G4-S1) printf '0\n' > /proc/sys/fs/pipe-adaptive || return 1 ;;
        *) return 1 ;;
    esac
    case "$CFG" in U1M|A1M) FIXED=1m ;; esac
    case "$CFG" in
        G3-S1|G4-S1)
            GROW=3
            test "$CFG" != G4-S1 || GROW=4
            printf '256\n' > /proc/sys/fs/pipe-adaptive-max-slots &&
            printf '16\n' > /proc/sys/fs/pipe-adaptive-min-slots &&
            printf '100\n' > /proc/sys/fs/pipe-adaptive-window-ms &&
            printf '0 0 0 0\n' > /proc/sys/fs/pipe-adaptive-params &&
            printf '%s\n' "$GROW" > /proc/sys/fs/pipe-adaptive-grow &&
            printf '1\n' > /proc/sys/fs/pipe-adaptive-shrink &&
            printf '0\n' > /proc/sys/fs/pipe-adaptive-debug &&
            printf '1\n' > /proc/sys/fs/pipe-adaptive ;;
    esac
}
run_pair() {
    set_cfg || return 1
    test -z "$FIXED" || set -- --size "$FIXED" "$@"
    /usr/bin/taskset -c 3 /bin/pipebench exec --header --pin none \
      --config "$CFG" --label "$WORKLOAD" --variant "$VARIANT" \
      --bytes "$INPUT_BYTES" --warmup 0 --reps 1 "$@" \
      > "$RUN_OUT/bench.csv" 2> "$RUN_OUT/program.stderr"
}
```

`F_SETPIPE_SZ` 성공 경로는 `user_set`을 세우므로 adaptive에는 `--size`를 생략한다. 첫 smoke에서 `--size 1m` 성공과 실제 256 slot, 기본 16 slot, 4 KiB 페이지, adaptive 설정 readback을 확인한다. 권한 또는 예산 때문에 1 MiB가 실패하면 `pipe-max-size`, UID, soft/hard 한도와 stderr를 남긴다. 적응형 `decide > 0`은 정책이 실행됐음을 보여 주고, grow=0도 유효한 결과다. 고정 16/256 slot 및 `decide`를 확인할 때는 다른 pipe 활동을 줄인 상태에서 **측정 모드와 같은 계정**을 쓴다. [크기 지정 구현](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/ff40c98bd/fs/pipe.c) · [정책 정의](../../policy/README.md) · [기존 exec와 분석 도구](../README.md)

## 5. 그룹 A와 B의 입력 및 명령

| ID | 작업과 사용 사례 | 입력과 산출물 |
|---|---|---|
| A1 | `tar | pigz` 병렬 gzip 백업, 계산량이 큰 대조 | Linux 소스 → `.tar.gz` |
| A2 | `tar | lz4` 빠른 디렉터리 백업 | Linux 소스 → `.tar.lz4` |
| A3 | `lz4 -dc | tar -xf` 아카이브 복원 | 동일한 Linux `.tar.lz4` → 파일 트리 |
| A4 | `tar | split` 대용량 전송 단위 분할 | Linux 소스 → 128 MiB 조각 |
| B1 | `tar | pigz` 여러 종류의 파일 압축 백업 | Silesia → `.tar.gz` |
| B2 | `tar | lz4` 여러 종류의 파일 빠른 압축 | Silesia → `.tar.lz4` |
| B3 | `lz4 -dc | tar -xf` 여러 종류의 파일 복원 | 동일한 Silesia `.tar.lz4` → 파일 트리 |

Linux 입력은 `lpa-real.sh prep`의 `git archive` 결과를 우선 사용한다. 그것이 없을 경우 공식 배포 파일을 받을 수 있다. 파일 개수·내용 hash·tar 스트림 hash가 예비실험과 다르면 새 데이터 변형으로 분류한다. 다운로드와 준비 시간은 측정에서 제외한다. [Linux 공식 아카이브 목록](https://cdn.kernel.org/pub/linux/kernel/v5.x/)

```bash
mkdir -p "$LAB/data/linux"
curl -fL -o "$LAB/data/linux-5.4.214.tar.xz" \
  https://www.kernel.org/pub/linux/kernel/v5.x/linux-5.4.214.tar.xz
sha256sum "$LAB/data/linux-5.4.214.tar.xz"
tar -xJf "$LAB/data/linux-5.4.214.tar.xz" -C "$LAB/data/linux"
```

Silesia는 zlib-ng가 배포하는 `silesia/`의 `dickens mozilla mr nci ooffice osdb reymont samba sao webster x-ray xml` 12개 원본 파일로 고정한다. 내려받은 커밋, 파일별 크기와 SHA256을 보관한다. `--sparse`와 partial clone으로 다른 corpus를 받는 비용을 줄인다. 전체 폴더와 별도로 확장 데이터가 필요하면 반복 실행을 먼저 한 뒤, 한 번의 pipe 수명 안에서 판단 횟수를 늘려야 하는 분석에만 복제본을 사용한다. 복제 횟수·순서·압축률 변화와 별도 데이터 ID를 기록한다. [Silesia 배포 및 구성](https://github.com/zlib-ng/corpora/tree/master/silesia)

```bash
git clone --depth 1 --filter=blob:none --sparse https://github.com/zlib-ng/corpora.git "$LAB/data/corpora"
git -C "$LAB/data/corpora" sparse-checkout set silesia
git -C "$LAB/data/corpora" rev-parse HEAD
(cd "$LAB/data/corpora/silesia" && sha256sum dickens mozilla mr nci ooffice osdb reymont samba sao webster x-ray xml)
```

아래는 4절 함수로 호출하는 게스트 명령이다. `INPUT`은 `/data/src` 또는 `/data/silesia`, `INPUT_BYTES`는 해당 tar 스트림의 비압축 길이다. `tar --show-defaults`를 저장하고 기본 blocking factor가 20인지 확인한다. 기본값을 항상 측정한다. GNU tar의 factor 단위는 512바이트이므로 64/256/1024 KiB 민감도는 각각 128/512/2048이다. 해당 변형만 `--blocking-factor="$FACTOR"`를 tar 생성·검증 스트림에 함께 적용한다. A3/B3에서는 tar 입력 레코드 변경과 tar 아카이브 생성 레코드 변경을 구분한다. [GNU tar 매뉴얼](https://www.gnu.org/software/tar/manual/tar.html) · [pigz 옵션](https://www.zlib.net/pigz/pigz.pdf) · [LZ4 옵션](https://github.com/lz4/lz4/blob/dev/programs/lz4.1.md) · [GNU split 옵션](https://www.gnu.org/software/coreutils/manual/html_node/split-invocation.html)

```sh
INPUT_BYTES=$(/usr/bin/tar --sort=name -cf - -C "$INPUT" . | /bin/busybox wc -c)
# A1 또는 B1. -1/p2와 -6/p1을 각각 프로필로 고정한다.
run_pair -- /usr/bin/taskset -c "$WR_CPUS" /usr/bin/tar --sort=name -cf - -C "$INPUT" . \
  -- /usr/bin/taskset -c "$RD_CPUS" /bin/sh -c \
  'out=$1; shift; exec /usr/bin/pigz "$@" > "$out"' lpa "$RUN_OUT/archive.tar.gz" -1 -b 128 -n -p 2

# A2 또는 B2
run_pair -- /usr/bin/taskset -c "$WR_CPUS" /usr/bin/tar --sort=name -cf - -C "$INPUT" . \
  -- /usr/bin/taskset -c "$RD_CPUS" /bin/sh -c \
  'exec /usr/bin/lz4 -1 -q -zc - > "$1"' lpa "$RUN_OUT/archive.tar.lz4"

# A3 또는 B3. ARCHIVE는 측정 전에 만든 고정 아카이브의 게스트 경로다.
/bin/busybox mkdir -p "$RUN_OUT/tree"
run_pair -- /usr/bin/taskset -c "$WR_CPUS" /usr/bin/lz4 -dc "$ARCHIVE" \
  -- /usr/bin/taskset -c "$RD_CPUS" /usr/bin/tar -xf - -C "$RUN_OUT/tree"

# A4
run_pair -- /usr/bin/taskset -c "$WR_CPUS" /usr/bin/tar --sort=name -cf - -C "$INPUT" . \
  -- /usr/bin/taskset -c "$RD_CPUS" /usr/bin/split -b 128M -d -a 5 - "$RUN_OUT/part-"
```

A3/B3의 준비 파일은 호스트에서 `tar --sort=name -cf - -C "$INPUT_HOST" . | lz4 -1 -q -zc - > "$ARCHIVE_HOST"`로 한 번 만든다. `lz4 -t`와 해시를 확인해 패키징한 뒤 두 커널에서 같은 파일을 사용한다. 함수 호출마다 새 `RUN_ID`와 그에 맞는 `RUN_OUT`을 생성한다. `exec`로 압축 결과를 파일에 저장하는 redirection이 데이터 경로에 pipe를 더 만들지 않는다. `--bytes`는 bench가 받은 인자다. 전송량을 직접 센 값으로 표기하지 않는다.

| 작업 | 성공 판정과 복구 | 공간 산정 시작점 |
|---|---|---|
| A1/B1 | `pigz -t`와 `pigz -dc`의 SHA256을 기준 tar 스트림과 비교한다. 다르면 tar 옵션, 입력 메타데이터, 조기 종료를 확인한다. | 원본과 압축 결과 한 개. 압축률 미확인 시 비압축 크기만큼 출력 예산을 잡는다. |
| A2/B2 | `lz4 -t`와 `lz4 -dc`의 SHA256을 같은 기준으로 비교한다. lz4 버전과 stdout 옵션을 확인한다. | 원본과 압축 결과 한 개. 프레임 오버헤드를 위한 여유도 둔다. |
| A3/B3 | `lz4 -dc "$ARCHIVE" \| tar -df - -C "$RUN_OUT/tree"`와 파일 목록·개수 검증을 수행한다. 기존 파일이 없는 새 경로를 쓴다. | 압축 입력과 약 0.9 GiB(A) 또는 0.2 GiB(B)의 추출본. 작은 파일의 블록·inode도 확인한다. |
| A4 | `LC_ALL=C`에서 `cat "$RUN_OUT"/part-* \| sha256sum`을 기준과 비교한다. 접두사와 숫자 순서를 확인한다. | 분할 결과 합은 tar 스트림과 같으므로 약 0.9 GiB. |

입력 원본과 출력은 가능하면 RAM 기반으로 유지한다. 출력 생성에 걸리는 시간까지 측정하되, 무결성 검사와 정리는 시간 밖에서 한다. 게스트에서 `df -h /tmp`, `df -i /tmp`, `/proc/meminfo`와 출력 크기를 확인한다. 파일을 검증한 뒤 해당 실행의 출력만 정리한다. 4 GiB에서 공간이 부족하면 동일한 저장장치 변형을 두 커널에 적용하거나 실행 불가 원인을 기록한다. A 소스는 파일 시스템 기준 약 1 GiB 안팎, B 원본은 약 0.2 GiB다. 호스트에는 커널 빌드와 별도로 A/B staging 및 임시 압축 파일용 여유 약 2–4 GiB를 먼저 확보하고 `du` 실측으로 조정한다.

## 6. C1 PostgreSQL 논리 백업

`pg_dump | pigz`는 PostgreSQL 논리 SQL 백업 및 복원 흐름이다. 이 실험에서 DB 데이터는 PostgreSQL 공식 `pgbench -i`가 만든 표준 입력이다. 외부 데이터 다운로드는 필요 없고 서버·클라이언트 패키지는 Ubuntu 저장소에서 받는다. 같은 major와 바이너리·라이브러리를 두 게스트에 배치한다. [pgbench](https://www.postgresql.org/docs/current/pgbench.html) · [SQL dump와 복원](https://www.postgresql.org/docs/current/backup-dump.html) · [pg_ctl](https://www.postgresql.org/docs/current/app-pg-ctl.html)

```bash
sudo apt-get install postgresql postgresql-client postgresql-contrib util-linux
ls /usr/lib/postgresql
```

**추가 환경이 필요하다.** 기존 `config-perf`는 `CONFIG_NET`이 꺼져 있다. 로컬 Unix socket을 사용하는 C1에서는 `CONFIG_NET=y`, `CONFIG_UNIX=y`를 두 커널의 별도 빌드 설정에 적용하고 나머지 차이와 해시를 기록한다. 기존 `run_bench.sh`는 설정을 덮어쓰므로 이 경우에는 별도 `O=` 디렉터리에서 `make olddefconfig`와 `make bzImage`를 사용한다. `O=` 디렉터리의 `.config`를 준비한 뒤 `scripts/config --file "$BUILD/.config" -e NET -e UNIX`를 실행한다. 두 빌드의 동일한 조건과 Unix socket smoke를 확인한 뒤 C1끼리만 비교한다.

게스트에 같은 major의 `/usr/lib/postgresql/<major>/bin`, `/usr/share/postgresql/<major>`, `/usr/lib/postgresql/<major>/lib`, `ldd` 의존성, `setpriv`를 패키징한다. shared files의 `postgres.bki`·`pg_hba.conf.sample`·`postgresql.conf.sample`을 확인한다. 아래에서 `PG_BIN`, `PG_SHARE`는 해당 경로다. 실험 게스트의 `/etc/passwd`·`/etc/group`에 전용 일반 계정 `lpapg`(예시 UID/GID 1000)를 준비한다. 기존 UID와 중복되지 않게 하고, 서버는 그 계정으로 실행한다. 연결은 폐쇄된 실험 게스트의 로컬 socket만 사용한다.

```sh
PGDATA=/tmp/lpa-pgdata
PGHOST=/tmp/lpa-pgsock
PGUSER=lpapg
PGPORT=55432
export PGHOST PGUSER PGPORT
SCALE=10
/bin/busybox mkdir -p "$PGDATA" "$PGHOST"
/bin/busybox chown 1000:1000 "$PGDATA" "$PGHOST"
pg_owner() { /usr/bin/setpriv --reuid=1000 --regid=1000 --clear-groups "$@"; }
pg_owner "$PG_BIN/initdb" -D "$PGDATA" -L "$PG_SHARE" -U "$PGUSER" --locale=C --encoding=UTF8 -A trust
pg_owner /usr/bin/taskset -c 2 "$PG_BIN/pg_ctl" -D "$PGDATA" -l "$PGDATA/server.log" \
  -o "-k $PGHOST -p $PGPORT -c listen_addresses='' -c shared_buffers=128MB -c autovacuum=off" -w start
"$PG_BIN/createdb" lpa_bench
"$PG_BIN/pgbench" -i -s "$SCALE" lpa_bench
"$PG_BIN/psql" -X -At -d lpa_bench -c 'SELECT pg_database_size(current_database())'
INPUT_BYTES=$("$PG_BIN/pg_dump" -Fp -Z 0 --no-owner --no-privileges lpa_bench | /bin/busybox wc -c)
run_pair -- /usr/bin/taskset -c "$WR_CPUS" "$PG_BIN/pg_dump" -Fp -Z 0 --no-owner --no-privileges lpa_bench \
  -- /usr/bin/taskset -c "$RD_CPUS" /bin/sh -c \
  'exec /usr/bin/pigz -1 -b 128 -n -p 1 > "$1"' lpa "$RUN_OUT/backup.sql.gz"
```

scale 1에서 기능 확인 후 기본값 10을 사용한다. DB와 복원본·WAL·압축 출력까지 보유할 수 있으면 25 또는 더 큰 scale을 예비에서 선정한다. `pg_database_size`, 실제 `du -sh`(DB·WAL·검증본), SQL 스트림 바이트, gzip 크기, 서버 RSS와 CPU 시간을 기록한다. 계획상 scale 10은 DB 및 검증·WAL 합 약 0.5–1 GiB에 `shared_buffers=128MB`와 백엔드 메모리를 더해 시작하는 조건이다. 실제 PostgreSQL 버전·빌드에 따라 달라진다. 측정 중 DB 쓰기·pgbench 거래 실행을 배제하고 서버 코어·shared buffers·시작/캐시 준비를 고정한다. 부팅마다 pgbench 초기화 뒤 테이블 크기와 주요 카운트를 확인한다.

검증에서는 `pigz -t` 후 새 검증 DB에 `pigz -dc "$RUN_OUT/backup.sql.gz" | "$PG_BIN/psql" -X -v ON_ERROR_STOP=1 -d "$VERIFY_DB"`로 복원한다. 복원 전 빈 DB는 `createdb "$VERIFY_DB"`로 만든다. 원본·복원 DB의 스키마, 네 pgbench 테이블의 행 수 및 내용을 비교한다. `pgbench_accounts`·`pgbench_tellers`·`pgbench_branches`는 각각 `aid`·`tid`·`bid` 순서의 `COPY (SELECT * FROM ... ORDER BY ...) TO STDOUT` SHA256을 비교하고 history가 비어 있는지 확인한다. 각 결과의 압축 검사를 하고 각 설정·부팅에서 최소 하나는 실제 복원한다. 복원 검사는 측정 블록 밖에서 수행한다. `initdb`가 실패하면 로그의 UID·locale·sharedir를, 서버가 실패하면 socket 커널 설정과 `server.log`를 확인한다. 복원 공간이 부족하면 scale을 두 커널에서 함께 줄인다. 지원 도구와 공간을 확보할 수 없으면 C1을 보류한다. 기존 운영 DB는 실험 입력에서 제외한다.

## 7. C2 유전체 정렬과 BAM 생성

`minimap2 | samtools sort`는 공개 시퀀싱 읽기를 reference에 매핑하고 좌표순 BAM으로 저장하는 분석 단계다. Cookbook의 paired short-read 예시는 Mason으로 만든 모의 데이터이므로 smoke로만 쓴다. 본실험은 HTSlib 예시의 **C. elegans SRR065390** paired FASTQ와 [NCBI WBcel235 GCF_000002985.6](https://ftp.ncbi.nlm.nih.gov/genomes/all/GCF/000/002/985/GCF_000002985.6_WBcel235/) reference를 사용한다. [공식 Cookbook](https://github.com/lh3/minimap2/blob/master/cookbook.md) · [HTSlib FASTQ 처리 예시](https://www.htslib.org/workflow/fastq.html) · [ENA 파일 경로 규칙](https://ena-docs.readthedocs.io/en/latest/retrieval/file-download/sra-ftp-structure.html)

```bash
sudo apt-get install minimap2 samtools
mkdir -p "$LAB/data/c2"
cd "$LAB/data/c2"
curl -fL -o cookbook-data.tgz https://github.com/lh3/minimap2/releases/download/v2.10/cookbook-data.tgz
curl -fL -o ref.fa.gz https://ftp.ncbi.nlm.nih.gov/genomes/all/GCF/000/002/985/GCF_000002985.6_WBcel235/GCF_000002985.6_WBcel235_genomic.fna.gz
curl -fLG -o ena.tsv https://www.ebi.ac.uk/ena/portal/api/filereport \
  --data-urlencode accession=SRR065390 --data-urlencode result=read_run \
  --data-urlencode fields=run_accession,scientific_name,library_layout,fastq_ftp,fastq_bytes,fastq_md5
gzip -dc ref.fa.gz > ref.fa
minimap2 -x sr -d ref.mmi ref.fa
```

Cookbook는 여유 공간이 있을 때만 통째로 받는다. 작은 실행에는 최종 FASTQ의 앞 1만 pair로도 smoke할 수 있다. ENA `ena.tsv`의 `fastq_ftp` 두 항목을 확인하고 아래 URL과 대조한다. 두 FASTQ 주소는 배포 경로 규칙과 공개 목록으로 확인했으며, 문서 작성 환경의 HTTPS 직접 요청은 시간 초과였다. 실제 실험망에서 다시 확인한다. `fastq_bytes`를 합산한 여유 공간이 있으면 파일을 저장해 `fastq_md5`를 검사한 뒤 부분집합을 만든다. 공간이 부족하면 아래 스트리밍 방식을 사용한다. 이 방식은 디스크 사용을 줄이지만 두 파일 전체를 네트워크로 전송한다. `gzip` 종료 코드와 준비된 파일의 hash를 기록하고 원본 묶음의 MD5를 직접 확인하지 못한 경우 manifest에 표기한다.

```bash
set -o pipefail
PAIRS=250000
for mate in 1 2; do
  curl -fL "https://ftp.sra.ebi.ac.uk/vol1/fastq/SRR065/SRR065390/SRR065390_${mate}.fastq.gz" \
    | gzip -dc | awk -v n="$PAIRS" 'NR <= 4*n' > "reads_${mate}.fq"
done
test "$(wc -l < reads_1.fq)" -eq "$((4 * PAIRS))"
test "$(wc -l < reads_2.fq)" -eq "$((4 * PAIRS))"
diff <(awk 'NR%4==1 {sub(/\/[12]$/, "", $1); print $1}' reads_1.fq) \
     <(awk 'NR%4==1 {sub(/\/[12]$/, "", $1); print $1}' reads_2.fq)
sha256sum ref.fa.gz ref.mmi reads_1.fq reads_2.fq
```

ENA 접근에 실패하고 별도 디스크 공간을 확보할 수 있다면 동일 accession을 NCBI SRA Toolkit의 `prefetch SRR065390`과 `fasterq-dump SRR065390 --split-files -O "$LAB/data/c2/sra-fastq" -t "$LAB/data/c2/sra-tmp"`로 받는다. 임시 디스크 사용과 풀린 FASTQ 두 파일의 크기를 먼저 확인한다. 같은 앞부분 선택·pair 검증을 적용하고 공급 경로 및 결과 hash를 남긴다. 공간과 접근 모두 부족하면 C2를 미실행으로 기록한다. [NCBI SRA Toolkit 변환 안내](https://github.com/ncbi/sra-tools/wiki/HowTo:-fasterq-dump)

레코드의 `@`·`+` 위치와 염기·품질 길이도 확인한다. 25만 pair를 첫 예비 입력으로 사용하고 정책 판단 몇 회로 끝난다면 100만 pair로 올린다. full 데이터의 저장·메모리 비용은 ENA와 예비실행으로 먼저 확인한다. 시작 추정은 reference 압축 약 30 MiB, 25만 pair FASTQ 약 0.1–0.2 GiB, 게스트에서는 BAM·sort 임시 파일·인덱스와 프로세스를 포함해 추가 약 1–2 GiB다. `sort -m 256M`은 스레드당 설정이며 프로세스 전체 RSS 상한이 아니다. 4 GiB에서 tmpfs와 RSS를 합산해 확인한다. [samtools sort 옵션](https://www.htslib.org/doc/samtools-sort.html)

게스트에 minimap2·samtools와 라이브러리, `ref.mmi`와 두 FASTQ를 넣는다. `REF_MMI`, `READ1`, `READ2`를 해당 게스트 경로로 지정한다. 최초 다른 코어 조건의 minimap2 t2가 CPU 0에 묶이면 두 스레드가 한 코어를 공유하므로, 병렬 처리 프로필에서는 writer `0,1`과 reader `2`를 사용하고 sampler는 `3`으로 유지한다. 모든 설정에서 같은 배치를 쓴다.

```sh
INPUT_BYTES=$(/bin/busybox wc -c < "$READ1")
INPUT_BYTES=$(( INPUT_BYTES + $(/bin/busybox wc -c < "$READ2") ))
run_pair -- /usr/bin/taskset -c "$WR_CPUS" /usr/bin/minimap2 -t 2 -ax sr "$REF_MMI" "$READ1" "$READ2" \
  -- /usr/bin/taskset -c "$RD_CPUS" /usr/bin/samtools sort -@ 1 -m 256M -O BAM \
  -T "$RUN_OUT/sorttmp" -o "$RUN_OUT/aligned.bam" -
/usr/bin/samtools quickcheck -v "$RUN_OUT/aligned.bam"
/usr/bin/samtools view -c "$RUN_OUT/aligned.bam"
/usr/bin/samtools flagstat "$RUN_OUT/aligned.bam"
/usr/bin/samtools index "$RUN_OUT/aligned.bam"
```

`quickcheck`는 헤더와 EOF의 빠른 검사다. 각 설정·부팅 대표 BAM은 `samtools view`로 전부 읽고 정렬 레코드의 정규화된 멀티셋을 대조한다. 예를 들어 헤더를 제외한 SAM 레코드를 `LC_ALL=C`로 정렬한 뒤 hash를 비교하고, 값이 다르면 헤더/동점 순서 차이인지 alignment·태그·flags 차이인지 조사한다. `sort` 검증의 임시 공간이 모자라면 work 용량을 줄이거나 저장 경로를 별도로 확보한다. 압축 byte hash만으로 의미상 차이를 판단하지 않는다. 주 지표는 전체 시간과 reads/s 및 입력 FASTQ MiB/s이며, `--bytes`로 넣은 FASTQ 크기는 SAM pipe 전송량과 다르다. [samtools quickcheck의 검사 범위](https://www.htslib.org/doc/samtools-quickcheck.html)

## 8. 측정 순서와 완료 확인

| 단계 | 수행 | 다음 단계 확인 |
|---|---|---|
| 0 환경 검사 | 두 부팅과 바이너리·데이터 hash, 실제 용량·CPU 배치·KVM, 작은 입력과 무결성, RAM·디스크 확인 | 동일 비교 조건과 valid row를 얻는다. C1/C2 실패는 독립적으로 기록한다. |
| 1 기준선 | 아홉 워크로드 모두 U64/U1M. 조건당 준비 ≥1 + 측정 3회 | `100 × (median(Q_U1M)/median(Q_U64)-1)`을 계산한다. `<5`, `5–<15`, `15–<30`, `≥30%`로 우선순위를 분류한다. 음수도 그대로 기록한다. |
| 2 여섯 설정 비교 | 가능한 모든 워크로드에 설정당 준비 2 + 측정 10회. A→B→C 순으로 우선 처리 | 무결성·종료 코드·행 수를 확인한다. 워크로드와 설정의 반복 순서를 seed 고정으로 교차 배치하고 실제 순서를 남긴다. |
| 3 상세 분석 | 민감 사례와 대조 사례에 tar factor, 코어 배치, 중간 고정 크기, 대기·문맥 전환을 추가 | 기본 명령과 옵션 변경 실험을 구분한다. 매 실행의 `decide`를 확인하고 짧아서 반응할 시간이 적은 조건도 보고한다. |
| 4 독립 부팅 | 대표 개선 사례와 주요 대조에서 새 boot ID로 양 커널을 다시 비교한다 | 부팅별 중앙값과 분산이 얼마나 달라졌는지 보고한다. 가능하면 부팅 순서를 반대로 하고, 원본 대 수정 OFF 차이가 남는지 확인한다. |

Phase 1 구간 분류는 우선순위 기준이다. 성능이 낮은 사례도 Phase 2의 실행 가능 범위에 넣고, 시간·환경 때문에 빠지면 사유와 예비 결과를 남긴다. 큰 버퍼가 빠르다는 이유만으로 adaptive가 빠르다고 예단하지 않는다. 100 ms 정책 창 대비 실행 시간과 판단 횟수를 함께 제시한다. 검증 실패·OOM·커널 오류·미완료를 결과에서 식별 가능하게 남기고, 동일 비교의 나머지를 계속한다.

시간은 `총 준비·측정 횟수 × 예비 실행의 설정별 중앙값`을 합산하고 부팅·검증·데이터·빌드를 더한다. 워크로드별로 아래의 첫 시간 예산을 쓰고 실제 Phase 1 값으로 갱신한다. A1 외에는 실행 전 일정 계산을 위한 가정이다.

| 워크로드 | 1회 예산 | Phase 2, 프로필 1개 × 72회 | 산정 근거 |
|---|---:|---:|---|
| A1 | 7–40초 | 8–48분 | 기존 L1-P2와 L6-P1의 중앙값 |
| A2 | 3–15초 | 4–18분 | 약 0.9 GiB의 tar 생성과 고속 압축 |
| A3 | 3–20초 | 4–24분 | 약 6.6만 파일 생성과 압축 해제 |
| A4 | 3–15초 | 4–18분 | 약 0.9 GiB의 tar 생성·분할 쓰기 |
| B1 | 2–15초 | 2–18분 | 약 0.2 GiB의 gzip 계열 압축 |
| B2 | 1–8초 | 1–10분 | 약 0.2 GiB의 고속 압축 |
| B3 | 1–8초 | 1–10분 | 12개 파일 해제·쓰기 |
| C1 | 3–30초 | 4–36분 | scale 10 예산. 실측 SQL 크기·CPU로 보정 |
| C2 | 10–90초 | 12–108분 | 25만 pair의 매핑·정렬 예산. read 수와 spill에 따라 보정 |

프로필을 워크로드당 1개로 세면 Phase 1 `9×2×4=72회`, Phase 2 `9×6×12=648회`, 대표 사례 2개 재현 `2×6×12=144회`다. 총 864회를 전체 평균 10–40초로 보는 별도의 일정 시나리오에서는 **실행만 약 2.4–9.6시간**이다. 준비·부팅·검증에 약 1–3시간을 잡으면 **약 3.5–13시간**이다. 신규 커널 빌드, ENA 다운로드, C1 패키징, 상세 관측과 추가 프로필은 별도다. 기존 A1 재사용만큼 시간을 줄일 수 있고, 예비 완료 후 측정 시간으로 다시 추정한다.

## 9. 관측과 결과 저장

| 항목 | 기존 구현으로 가능한 범위 |
|---|---|
| 전체 시간·처리량 | `pipebench exec`의 `elapsed_ms`, `throughput_MBps`, 입력 바이트 출처. 생성·추출·압축 작업의 입력/출력 바이트를 따로 적는다. |
| 평균·피크 예약 | 수정 커널의 `reserved_src=total_slots`는 약 10 ms 표본의 **시스템 전체 증가분**이다. 원본의 `getpipe_sz`는 고정 대상 pipe다. 각 범위와 샘플 간격을 병기한다. |
| grow·shrink·resize·denial | debugfs의 실행 전후 차이. 원본 또는 읽기 실패 시 N/A. 수정 커널의 값도 관측 범위는 전역이다. |
| 대기 | 수정 커널에서 수집이 활성화되면 `/sys/kernel/debug/pipe_adapt/signal/full_wait_ns`와 `empty_wait_ns`를 대조한다. 전역 신호이며 수집 OFF/원본에 동일 계측이 없다. |
| 문맥 전환과 CPU | 상세 실행에서 GNU `/usr/bin/time -v`의 voluntary/involuntary, user/sys/RSS를 동일 범위로 수집한다. 가능하면 `perf stat -e task-clock,context-switches`도 사용한다. C1 DB 서버는 외부 프로세스여서 별도 관측한다. |
| 대상 용량·점유 타임라인 | W3-E의 용량 타임라인은 `flow` 전용이다. 현재 `exec`는 대상 용량·점유를 연속 기록하지 않는다. 필요한 경우 별도 계측 구현·검증 후 상세 실행을 수행하고 그 전에는 해당 그림을 N/A로 표시한다. |

`exec`의 `F_GETPIPE_SZ` 경로는 `total_slots`를 읽지 못하면 **첫 표본과 종료 값만** 얻는다. 고정 pipe에는 쓸 수 있지만 숨겨진 debugfs를 이용해 adaptive 평균을 구할 수는 없다. 내부 pipe가 섞이면 수정 커널의 A1M과 adaptive는 같은 전역 관측으로 비교하고, 대상 pipe 평균이라고 단정하지 않는다. PR #32에서 A1/A64의 관측값이 16이었다는 이유만으로 다른 프로그램에도 동일 배경값을 가정하지 않는다. 별도 계측의 설계는 `exec`의 기존 read fd에 대해 설정과 관계없이 10 ms마다 `F_GETPIPE_SZ`를 샘플하도록 하는 사용자 공간 옵션과, 점유·정확한 resize 사건 기록을 위한 추가 관측으로 나눈다. 앞의 방법은 대상 예약 용량을 관측하되 부모 read fd의 수명 영향이 남는다. 이후 기능 검증에서 16/256 slot, 여러 번의 grow/shrink, 샘플링 오버헤드와 배경 pipe 분리를 확인한다. [기존 측정 구현](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/ff40c98bd/tools/adapt/bench/pipebench.c) · [기존 신호 구현](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/ff40c98bd/fs/pipe_adapt.c)

대기 및 문맥 전환 진단은 `debug=0`인 기본 성능 측정과 분리한다. 원본에서 syscall 관측을 추가한다면 `strace -ff -yy -T -e trace=read,write,readv,writev,fcntl,pipe,pipe2`로 대상 pipe FD를 식별한다. syscall 체류 시간에는 복사·스케줄링도 포함되므로 커널의 pipe 전용 wait 카운터와 같은 값으로 해석하지 않는다. 두 커널에 같은 관측 도구·옵션을 적용하고 계측군의 실행 시간은 정식 표와 분리한다. [커널 워크로드 추적 안내](https://docs.kernel.org/admin-guide/workload-tracing.html)

`$LAB/results/<experiment-id>/<workload>/<boot-id>/<config>/<run-id>/` 아래에 원본 `bench.csv`, stderr, 검증 결과를 둔다. initramfs에서는 콘솔로 CSV·해시·검증 결과를 호스트 로그에 내보내 동일 경로에 정리한다. CSV/JSON에는 experiment·workload·dataset ID 및 hash, kernel/build config/tool hash와 버전, pipe 설정, 입력/출력 바이트, I/O factor, CPU 배치, boot/run/seed, 준비·측정 구분, elapsed, throughput, 평균·피크·측정 범위, grow·shrink, 무결성과 실패 사유를 기록한다. 원본 산출물과 최종 집계는 별도 파일로 보관한다.

실행 전과 후에 커널 로그와 종료 코드를 검사한다. 기존 `analyze.py extract`는 한 `BENCH_ROW` 헤더, 계획된 행 수와 단일 `BENCH_DONE`을 요구한다. PR #32 자동 실행은 해당 형식을 사용한다. 수동 실행은 각 CSV를 직접 검증하고 메타데이터와 병합한다. `analyze.py summary`는 커널·tag·워크로드 버전이 다른 셀을 자동으로 같은 기준선과 비교하지 않으므로 U64 대비 표는 커널 간 일치하는 셀의 중앙값으로 계산한다.

| 지표 | 계산 |
|---|---|
| 실행 시간 단축률 | `100 × (T_U64 − T_비교) / T_U64` |
| 처리량 향상률 | `100 × (Q_비교 / Q_U64 − 1)` |
| 고정 1 MiB 대비 성능 유지율 | `100 × Q_adaptive / Q_A1M` |
| 예약 용량 절감률 | `100 × (R_A1M − R_adaptive) / R_A1M` (관측 범위가 같은 경우) |

같은 부팅 라운드·데이터·옵션·CPU 배치 안에서 중앙값, IQR, 최소·최대를 비교한다. 부팅 A/B는 독립 그룹으로 남긴다. slot×4 KiB는 **예약 용량**이며 상주 메모리 절감량은 아니다. 예약·처리량 차이를 CPU·대기 진단과 함께 설명하고, 수치가 겹치는 셀은 그 변동을 함께 보고한다.

발표용 그래프는 위 집계 CSV를 Python/Matplotlib 또는 팀에서 사용하는 표 도구로 그린다. 각 그림에 대상·부팅·관측 범위와 반복 횟수를 표시한다.

1. 워크로드별 U64=100 처리량과 중앙값/IQR 막대.
2. 워크로드별 U64 대비 시간 단축률. 0 기준선과 음수 표시.
3. 설정별 평균 예약 slot 막대. `total_slots`와 `getpipe_sz` 패널 분리.
4. x축 평균 예약 slot, y축 U64 대비 처리량의 산점도. 같은 용량 관측 범위에서만 표시.
5. 시간–대상 용량 및 점유 그래프. 추가 계측 데이터가 있을 때만 두 신호를 그린다.
6. 대기 시간과 voluntary/involuntary 문맥 전환의 설정별 비교. 단위와 범위 분리.
7. 독립 부팅 A/B의 중앙값 점과 IQR. 같은 부팅 내 기준선으로 정규화.
