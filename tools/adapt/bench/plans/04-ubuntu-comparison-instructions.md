# Ubuntu 노트북에서 원본 커널과 우리 구현 비교 실행 지시서

작성일: 2026-12-07. 아래 내용을 Claude Code에 전달해 실행한다. 이 문서는 실행 지시서이며 새 실행 코드나 측정 결과가 아니다.

## Claude Code에 전달할 작업

친구의 Ubuntu 노트북에서 아래 실험을 환경 준비부터 실행·검증·결과 정리까지 수행해라. 계획 설명만 하고 끝내지 말고 기존 프로그램과 명령을 실제로 실행해라.

- 저장소: https://github.com/DBSRYDL/linux-pipe-adaptive
- 구현과 도구: 실행 시작 시 `origin/main`을 확인하고 정확한 SHA를 고정한다.
- 참고 계획: `docs/real-workload-plans`의 `tools/adapt/bench/plans/`.
- **원본 기준선은 친구 노트북에서 처음 확인한 현재 실행 중인 Ubuntu 커널이다.** `uname -r`로 버전을 기록하고 그 커널의 `/boot/vmlinuz-<버전>`을 그대로 사용한다. 원본을 `6a0d8f94f`나 다른 버전으로 대체하거나 새로 빌드하지 않는다.
- 추가 커널 기능·새 실행기·새 debugfs 관측 기능을 구현하지 않는다. 기존 소스는 보존한다. 패키지 설치, 기존 코드 컴파일, VM 설정·이미지 준비, 데이터 적재, 명령 조합·반복·통계 계산은 허용되는 실행 준비다.
- 실험은 KVM VM 안에서 수행하고 호스트 Ubuntu는 유지한다. 호스트의 GRUB·기본 부팅 커널·Secure Boot 설정을 변경하는 방식은 이번 지시 범위에 넣지 않는다.
- 기존 W1–W6와 W3-E, 실제 워크로드 **tar/pigz, minimap2/samtools, pg_dump/pigz 세 종류를 모두 실행 대상으로 포함한다.** 이전 계획의 pg_dump 보류는 이번 지시에서 해제한다.
- 작업 진행은 한국어로 보고하고 실행 명령·원본 로그·CSV·환경·검증 결과를 보관한다. GitHub 게시나 팀원 메시지 전송은 별도 요청 전까지 하지 않는다.

## 1. 비교가 의미하는 범위

현재 Ubuntu 커널과 우리 구현의 Linux 5.4.214 계열은 버전·빌드 설정이 다를 수 있다. 요청한 원본 기준선은 유지하되 결과를 **현재 Ubuntu 커널과 우리 커널 구성의 비교**로 설명한다. 차이를 adaptive 알고리즘의 효과만으로 귀속하지 않는다.

정책 효과를 보기 위해 우리 커널의 adaptive off 기준선도 함께 측정한다. 호스트 원본과 우리 VM을 직접 비교하면 가상화 효과가 섞이므로, 원본 커널도 같은 QEMU/KVM 조건과 같은 사용자 공간에서 부팅한다.

| 설정 ID | 부팅할 커널 | pipe 설정 | 비교 목적 |
|---|---|---|---|
| U64 | 처음 확인한 Ubuntu 원본 바이너리 | 기본 64 KiB 확인 | 친구 환경의 원본 기준선 |
| U1M | 위와 동일 | 대상 pipe에만 수동 1 MiB | 원본의 큰 버퍼 기준선 |
| A64 | 우리 커널 | adaptive off, 기본 64 KiB 확인 | 우리 커널의 고정 기준선 |
| A1M | 위와 동일 | adaptive off, 대상 pipe 수동 1 MiB | 정책 성능 기준선 |
| G3S1 | 위와 동일 | on, G3-S1, 16–256 slot | 유력 정책 |
| G4S1 | 위와 동일 | on, G4-S1, 16–256 slot | 비교 정책 |

주 결과는 G3S1/U64, G4S1/U64다. 원인 해석을 위해 A64/U64, A1M/U1M 및 각 정책/A1M도 함께 보고한다. 사용자 공간·도구·입력·CPU·QEMU·RAM·가상 디스크·cache 조건은 비교 내에서 고정한다.

## 2. 호스트 조사와 준비

기존 작업 파일을 확인하고 덮어쓰지 않는다. 저장소 밖의 전용 실험 디렉터리를 정해 `LAB` 변수로 사용한다. HOME 같은 시스템 변수를 재정의하지 않는다. sudo가 필요하지만 사용할 수 없으면 비밀번호를 수집하지 말고 필요한 관리자 명령과 중단 위치를 보고한다.

```bash
uname -a
cat /etc/os-release
lscpu -e=CPU,CORE,SOCKET,NODE,ONLINE,MAXMHZ
free -h
df -h .
test -r /dev/kvm && test -w /dev/kvm
qemu-system-x86_64 --version
```

패키지는 설치 상태를 먼저 확인하고 필요한 항목만 설치한다. 기본 후보는 build-essential, flex, bison, bc, libelf-dev, libssl-dev, cpio, gzip, python3, git, qemu-system-x86, qemu-utils, busybox-static, cloud-image-utils, openssh-client, curl, xz-utils다. VM 사용자 공간에는 GNU tar, pigz, minimap2, samtools, PostgreSQL server/client, util-linux, time과 데이터 준비 도구를 설치한다. 실제 패키지 제공 여부·버전은 Ubuntu release에 맞춰 확인한다.

- 전원 연결, suspend 방지, CPU governor·turbo·온도·동시 부하를 기록한다. 빌드·다운로드와 성능 측정을 동시에 돌리지 않는다.
- 기본 VM은 4 vCPU·4 GiB다. 실제 가용 RAM과 디스크에 맞춰 정하고 모든 설정에 동일 적용한다. 기존 synthetic runner는 4 vCPU가 고정이다. 물리 코어가 부족하면 oversubscription을 명시한다.
- 서로 다른 물리 코어의 호스트 CPU 목록을 골라 `HOST_CPUS`에 기록한다. 다른 장비의 `0,2,4,6`을 복사하지 않는다.
- KVM을 실제 부팅으로 확인한다. TCG로 대체한 성능 결과는 만들지 않는다. 노트북 아키텍처가 x86_64가 아니거나 KVM이 불가능하면 해당 이유를 보고한다.

원본은 작업 시작 때 한 번 고정한다. 도중 패키지 갱신으로 새 커널이 생겨도 원본을 바꾸지 않는다.

```bash
ORIGINAL_RELEASE=$(uname -r)
printf '%s\n' "$ORIGINAL_RELEASE"
ls -l "/boot/vmlinuz-$ORIGINAL_RELEASE"
# 필요 시 sudo로 전용 LAB 안에 읽기용 복사본을 만든다.
# vmlinuz, 해당 config, initrd(있으면), 모듈 경로와 SHA256을 기록한다.
```

`/boot`에 정확한 바이너리가 없으면 설치된 동일 버전 패키지에서 확보할 방법을 확인한다. 다른 버전으로 조용히 바꾸지 않는다. 이 경우에도 가능한 환경 준비와 다른 검증은 계속하고 원본 확보 문제를 분리해 보고한다.

## 3. 우리 커널과 기존 도구 준비

Linux 파일시스템의 완전한 소스 체크아웃을 사용한다. main을 fetch한 뒤 실험 SHA를 고정한 전용 checkout/worktree에서 빌드한다. 문서 브랜치의 오래된 커널을 실수로 측정하지 않는다.

먼저 `tools/adapt/README.md`, `bench/README.md`, `run_bench.sh`, `plan.py`, `pipebench.c`, `analyze.py`를 읽고 실제 지원 옵션을 확인한다. 기존 검사와 우리 커널 smoke를 수행한다.

```bash
python3 -m unittest discover -s tools/adapt/tests -p 'test_*.py'
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest
bash tools/adapt/bench/run_bench.sh smoke --host-cpus "$HOST_CPUS"
```

smoke의 축소 데이터 결과는 기능 확인용으로 분리한다. 원본에는 adaptive sysctl이 없으므로 우리 제약 selftest를 그대로 실행하지 않는다. 오래된 커널이 호스트 최신 compiler에서 빌드되지 않으면 먼저 호환되는 toolchain이나 빌드용 환경을 사용한다. 소스를 임의 패치해 새 구현을 만들지 말고 compiler·빌드 로그·실제 실패 원인을 남긴다.

**기존 `run_bench.sh --src`는 소스 트리 경로다. Ubuntu vmlinuz 파일을 넘기는 옵션이 아니다.** 원본 바이너리 부팅은 다음 단계처럼 기존 plan·initramfs와 QEMU 명령을 재사용한다. 존재하지 않는 `--kernel` 같은 옵션을 만들어 설명하지 않는다.

## 4. 기존 W1–W6와 W3-E 전체 비교

기존 실행기의 plan 생성·static pipebench·BusyBox initramfs·로그 추출을 재사용한다. 커널을 바꿔 부팅하는 데 필요한 명령 조합만 수행한다.

1. `run_bench.sh`가 생성한 perf 빌드와 initramfs를 찾고 경로를 기록한다. 재포장할 때 전용 디렉터리에서 `/plan`만 교체하고 기존 init와 바이너리를 유지한다.
2. 원본 plan은 아래 명령으로 생성한다. 원본 커널에 adaptive sysctl을 쓰지 않는다.

```bash
python3 tools/adapt/bench/plan.py baseline --no-adaptive \
  --reps 5 --warmup 2 --pins same,diff > "$LAB/plan-ubuntu"
```

3. 원본 vmlinuz와 준비한 benchmark initramfs를 QEMU/KVM에서 직접 부팅한다. QEMU 인자는 기존 runner의 console, panic, stdin `/dev/null`, timeout, CPU topology와 동일하게 한다. `-kernel`만 원본 복사본으로 지정한다. host kernel용 initrd 대신 benchmark initramfs를 사용한다.
4. 우리 baseline, G3-S1, G4-S1은 기존 runner로 수행한다.

```bash
bash tools/adapt/bench/run_bench.sh baseline \
  --host-cpus "$HOST_CPUS" --tag roundA --reps 5 --warmup 2
bash tools/adapt/bench/run_bench.sh pair --grow 3 --shrink 1 \
  --host-cpus "$HOST_CPUS" --tag roundA --reps 5 --warmup 2
bash tools/adapt/bench/run_bench.sh pair --grow 4 --shrink 1 \
  --host-cpus "$HOST_CPUS" --tag roundA --reps 5 --warmup 2
```

5. `roundB`로 별도 부팅에서 반복한다. 원본도 같은 round의 별도 부팅으로 반복한다. W3-E는 plan.py의 예외인 준비 0회·측정 3회를 유지하고 manifest에 기록한다.
6. 원본 로그도 `analyze.py extract`로 검증한다. `--rows`는 해당 plan 명령의 `--rows` 값으로 정한다. 메타데이터에 실제 Ubuntu release·바이너리 hash·profile·round·KVM을 기록하고 `kernel_source_commit`에 우리 SHA를 넣지 않는다.
7. `analyze.py summary`는 서로 다른 커널의 비율을 자동 비교하지 않는다. 동일 커널 비교를 유지하고, 커널 간 비교표는 원시 중앙값을 읽어 별도로 계산한다.

우리 커널에는 기본 정책 비교 외에 아래 수집·판단 비용 조건도 수행한다. G3가 켜졌지만 크기 변화가 없는지 `decide > 0`, grow=shrink=0을 확인한다.

```bash
bash tools/adapt/bench/run_bench.sh pair --grow 3 --shrink 1 \
  --min-slots 16 --max-slots 16 --host-cpus "$HOST_CPUS" \
  --tag roundA --reps 5 --warmup 2
```

이 조건도 roundB에서 반복한다. 15개 정책 전체 재탐색은 필수 비교와 구분한다. 필요하면 기존 `run_bench.sh policy`를 그대로 사용할 수 있으며 추가 소스 구현은 필요 없다.

## 5. 실제 프로그램용 VM 준비

세 실제 프로그램에는 일반 Ubuntu 사용자 공간이 필요하다. 호스트 Ubuntu를 재설치하지 말고 **공식 사전 제작 Ubuntu cloud image**를 받아 재사용한다. 초기 후보는 Ubuntu 22.04 amd64이며 실제 이미지 URL·날짜·checksum을 고정한다. 우리 5.4 커널에서 사용자 공간이 부팅되는지 먼저 확인한다. [공식 이미지](https://cloud-images.ubuntu.com/jammy/)

cloud-init 설정과 SSH 키·포트·디스크 크기를 전용 LAB 안에 준비하고 기존 QEMU/cloud-localds 도구로 부팅한다. 패키지와 데이터 설치는 stock 이미지 커널에서 먼저 해도 되지만 **그 부팅은 원본 성능 측정으로 세지 않는다.** 준비 완료 뒤 깨끗하게 종료하고 동일한 준비 이미지에서 각 실험용 overlay를 만든다.

실제 비교에 사용할 커널은 다음 둘이다.

- **원본**: 친구의 `ORIGINAL_RELEASE`와 정확히 같은 vmlinuz·해당 initrd/모듈. host 파일에서 가져오거나 동일 설치 패키지를 사용한다. 다른 버전 cloud image 커널로 대체하지 않는다.
- **우리 구현**: 고정한 main 소스에서 빌드. 일반 디스크 부팅용으로 생성한 `.config`에서 virtio PCI/block, 실제 root filesystem, Unix socket과 필요한 network 장치를 활성화할 수 있다. 필요한 모듈은 해당 이미지에 설치한다. 이는 환경용 config·빌드 산출물이며 커널 로직·추적 파일 수정은 하지 않는다.

원본/우리 양쪽에서 동일한 root filesystem·바이너리·데이터와 동일 QEMU 장치를 사용한다. 원본 config와 우리 config의 차이, synthetic perf profile과 real profile 차이를 별도 보관한다. 존재하지 않는 root partition이나 드라이버 이름을 추측하지 말고 이미지와 실제 부팅을 확인한다.

각 부팅에서 `uname -r`, `/proc/version`, boot_id, vCPU 수, clocksource, sysctl 유무를 확인한다. 원본 부팅에서 release가 처음 고정한 값과 다르거나 우리 부팅에서 adaptive sysctl이 없으면 그 실행을 성능 결과에서 제외하고 부팅 문제를 해결한다. **호스트 Ubuntu에서 프로그램만 실행해서 우리 커널을 시험했다고 쓰지 않는다.**

## 6. 실제 데이터와 프로그램 준비

세 종류를 모두 최소 한 셀 이상 실행한다. 노트북 자원에 맞는 실제 데이터 부분집합을 정식 전에 고정하고, 원본·우리 양쪽에 같은 파일을 사용한다.

| 워크로드 | 실제 입력 | 최소 후보 |
|---|---|---|
| tar / pigz | Linux 5.4.214 소스 전체 또는 고정한 실제 소스 부분집합 | 압축 -6/p1와 -1/p2 |
| minimap2 / samtools | SRR065390의 올바른 paired FASTQ 부분집합, C. elegans WBcel235 reference | minimap2 t2, sort thread 1 |
| pg_dump / pigz | IMDb title.basics 공개 데이터를 적재한 전용 DB | plain dump, pigz -6/p1와 -1/p2 |

상세 출처·검증은 [1순위](01-tar-pigz.md), [2순위](02-minimap2-samtools.md), [3순위](03-pgdump-pigz.md)를 따른다. 기본 첫 입력은 FASTQ 100,000 pair, IMDb 100,000행 같은 작은 실제 부분집합으로 기능을 확인하고, 실행 시간이 충분하면 1,000,000 이상으로 늘려 예비 크기를 확정한다. 표본 추출 규칙·행/read 수·hash를 보존한다. 반복 복제나 sleep으로 부하를 꾸미지 않는다.

DB는 VM 안에만 전용으로 만든다. 서버·pg_dump·psql major를 맞추고 기본 배포판 패키지를 우선 사용한다. DB 생성·적재·내용 검증을 끝내 동일한 준비 이미지에 보관한다. 인증은 반복 실행에 사용자 입력이 필요 없게 게스트 내부에서 구성하고 비밀번호·개인키를 결과에 출력하지 않는다. DB 실험에서만 서버를 켜거나 동일한 유휴 상태를 모든 비교에 유지한다.

## 7. 기존 pipebench exec로 세 종류 실행

기존 pipebench를 한 번 static 빌드해 양쪽 VM에 동일 바이너리로 복사한다. CPU 집합과 파일 출력은 기존 `--pin none`, `taskset`, `sh -c 'exec ... > 파일'`을 조합한다. 아래는 4 vCPU 예시이며 실제 바이너리 절대 경로를 확인한다.

출력을 저장하는 셸은 단순 redirection 후 exec하며 추가 pipe를 만들지 않는다. 각 반복은 `--warmup 0 --reps 1`로 실행하고 바깥 반복 명령에서 고유 RUN_OUT을 만든다. 이를 통해 준비·측정 실행의 결과 파일이 서로 덮어써지지 않게 한다. stderr와 원본 CSV도 일반 파일로 저장한다.

### 비교 설정

- U64/A64: `--size` 생략, 새 pipe 기본 크기 확인. 우리 커널은 adaptive=0.
- U1M/A1M: `--size 1m`, 우리 커널은 adaptive=0.
- G3S1/G4S1: `--size` 생략. 우리 커널의 min=16/max=256, window=100 ms, params 기본, debug=0, grow=3 또는 4, shrink=1, adaptive=1.
- 원본에서 존재하지 않는 adaptive sysctl을 쓰거나 원본이라고 가정해 우리 sysctl을 무조건 off 처리하지 않는다. 부팅 식별 뒤 해당 설정을 적용한다.
- 예제의 `SIZE_ARGS`는 Bash 배열이며 fixed1m에서 `( --size 1m )`, 나머지에서 `()`로 설정한다. CFG는 설정 ID다. 변수·경로는 실행 전에 실제 값으로 정한다.

### tar와 pigz

```bash
taskset -c 3 /opt/lpa/pipebench exec --header --pin none \
  --config "$CFG" --label REAL --variant tar-pigz-L1-P2 \
  --bytes "$TAR_BYTES" --warmup 0 --reps 1 "${SIZE_ARGS[@]}" \
  -- /usr/bin/taskset -c 0 /usr/bin/tar --sort=name -cf - -C "$TAR_ROOT" . \
  -- /usr/bin/taskset -c 1,2 /bin/sh -c \
  'exec /usr/bin/pigz -1 -b 128 -n -p 2 > "$1"' lpa-output \
  "$RUN_OUT/archive.tar.gz" \
  >"$RUN_OUT/bench.csv" 2>"$RUN_OUT/program.stderr"
```

`TAR_BYTES`는 별도 준비 실행에서 구한 동일 tar stream 길이다. -6/p1도 같은 방식으로 실행한다. 측정 뒤 `pigz -t`, 복원 파일 manifest 비교를 수행한다.

### minimap2와 samtools sort

```bash
taskset -c 3 /opt/lpa/pipebench exec --header --pin none \
  --config "$CFG" --label REAL --variant minimap2-sort \
  --bytes "$FASTQ_BYTES" --warmup 0 --reps 1 "${SIZE_ARGS[@]}" \
  -- /usr/bin/taskset -c 0,1 /usr/bin/minimap2 -t 2 -ax sr \
  "$REF_MMI" "$READ1" "$READ2" \
  -- /usr/bin/taskset -c 2 /usr/bin/samtools sort -@ 1 -m 256M \
  -O BAM -T "$RUN_OUT/sorttmp" -o "$RUN_OUT/aligned.bam" - \
  >"$RUN_OUT/bench.csv" 2>"$RUN_OUT/program.stderr"
```

index는 측정 밖에서 short-read preset으로 생성한다. 검증은 quickcheck에 더해 record 수·flagstat·index를 사용한다. 이 exec의 MiB/s 분자는 FASTQ 입력 바이트이며 SAM pipe 전송량이 아니다. 주 지표는 elapsed_ms와 read pairs/s다.

### pg_dump와 pigz

```bash
taskset -c 3 /opt/lpa/pipebench exec --header --pin none \
  --config "$CFG" --label REAL --variant pgdump-pigz-L1-P2 \
  --bytes "$SQL_BYTES" --warmup 0 --reps 1 "${SIZE_ARGS[@]}" \
  -- /usr/bin/taskset -c 0 /usr/bin/pg_dump -d "$BENCH_DB" \
  --format=plain --compress=0 --no-owner --no-privileges \
  -- /usr/bin/taskset -c 1,2 /bin/sh -c \
  'exec /usr/bin/pigz -1 -b 128 -n -p 2 > "$1"' lpa-output \
  "$RUN_OUT/backup.sql.gz" \
  >"$RUN_OUT/bench.csv" 2>"$RUN_OUT/program.stderr"
```

게스트의 접속 인증을 먼저 검증한다. 접속 사용자·socket·port는 환경변수 등으로 고정하고 필요하면 실제 설치된 같은 major의 pg_dump 절대 경로를 사용한다.

SQL_BYTES는 준비 실행에서 구하고 전체 시간도 함께 보고한다. 압축 검사 후 별도의 빈 검증 DB에 `pigz -dc | psql -X -v ON_ERROR_STOP=1`로 복원하고 schema·행 수·NULL 수·내용 digest를 비교한다. 복원은 측정 밖에서 수행한다.

## 8. 관측 범위 맞추기

추가 관측 코드를 만들지 않는다. 기존 main의 `total_slots`는 내부 pipe를 포함하지만 원본의 fallback `F_GETPIPE_SZ`는 대상 pipe만 센다. 이 두 값을 같은 예약량 지표로 직접 비교하면 안 된다.

실제 프로그램의 공통 용량 비교가 필요하면 **일회용 게스트 안에서만** debugfs를 unmount하여 기존 pipebench가 양쪽 모두 `reserved_src=getpipe_sz` fallback을 사용하게 한다. sysctl은 `/proc/sys/fs`에 있어 별도로 유지된다. 기능·정책 진단은 debugfs를 mount한 별도 실행에서 먼저 수행한다. fallback 작동을 CSV에서 확인한다.

debugfs를 숨긴 실행에서는 기존 CSV의 grow/shrink 등 카운터가 0으로 출력될 수 있다. 이것을 실제 이벤트 0으로 해석하지 말고 report의 availability를 N/A로 기록한다. debugfs 재mount나 unmount가 실패하면 원인을 남기고 다른 관측 범위의 값을 섞지 않는다.

기존 exec는 부모가 read fd를 보유한다. 따라서 이 용량은 **하네스가 보유한 대상 pipe의 용량**이며 애플리케이션이 스스로 닫은 뒤의 실제 수명·물리 메모리를 증명하지 못한다. 정식 64 slot 합격 판정이나 실제 RAM 절감 주장에 사용하지 않는다. 현재 범위에서는 실행 시간·작업량·무결성을 주 지표로 하고 용량은 관측 방식과 함께 보조로 보고한다. 원래 W1–W6의 카운터 측정은 기존 방식대로 별도 유지한다.

## 9. 예비부터 최종 보고까지

1. 세 실제 워크로드 모두 작은 데이터로 기능 실행하고 검증한다. 프로그램 누락이면 패키지/데이터 준비로 해결하며 첫 번째 프로그램만 성공하고 종료하지 않는다.
2. 각 확정 후보의 여섯 설정을 준비 1회+측정 3회 예비 실행한다. 데이터·압축 수준·thread·관측 범위는 같은 비교 안에서 고정한다.
3. 큰 버퍼가 이득인 조건과 비민감 대조를 구분한다. 예비만으로 adaptive의 불리한 결과를 제거하지 않는다. 모든 종류의 예비 결과를 남기고, 기존 #31 기준에 따라 정식 셀과 시간 예산을 기록한다.
4. 정식은 선정한 각 실제 워크로드 셀의 여섯 설정, 별도 부팅 2회, 준비 2회+측정 5회다. 1셀당 84회이며 세 종류 각 1셀은 252회다. 전부 비민감하면 세 종류의 예비 결과를 보고하고 정식 반복을 생략할 수 있다. 선정하지 않은 종류의 예비 결과를 누락하지 않는다.
5. 반복은 실제 boot_id로 구분한다. 같은 부팅에서 횟수를 늘린 것을 독립 부팅으로 세지 않는다. 설정 순서를 교대하고 seed·round를 저장한다. 실패·timeout·검증 불일치도 보관한다.
6. 오래 걸리는 실행은 별도 로그와 진행 파일을 남기고 상태를 추적한다. 진행 중 실행이 있으면 완료를 기다리고 결과를 수집한다. KVM 성능 실험을 여러 VM에서 동시에 돌리지 않는다.

최종 결과 폴더에 environment/manifest, 실제 명령 기록, kernel/config/tool/data hash, 원본 로그·CSV, 검증 결과, 부팅별 중앙값·IQR·최솟값·최댓값, 완료 시간·처리량 비교표를 저장한다. 기존 원본 CSV를 덮어쓰지 않는다. 출력 파일 정리는 검증 뒤 전용 LAB 범위에서만 수행한다.

최종 보고는 다음 표를 반드시 포함한다.

| 항목 | 보고 내용 |
|---|---|
| 원본 기준선 | 친구의 실제 Ubuntu release와 kernel binary hash |
| 우리 구현 | main SHA, kernel release, config hash |
| 실행 범위 | W1–W6·W3-E 및 실제 세 종류의 각각 완료/실패/예비 종료 |
| 비교 | U64/U1M/A64/A1M/G3S1/G4S1의 부팅별 값과 비율 |
| 무결성 | 압축 복원·BAM·SQL 복원 검증 결과 |
| 한계 | 커널 버전·config 차이, VM 환경, fd 보유, 용량 관측 범위 |
| 미완료 | 실제 실패 명령·로그·이유·재개 명령 |

지원되지 않는 하드웨어·권한·커널 부팅 문제가 있으면 정확한 원인과 재개에 필요한 명령을 보고한다. 실행하지 않은 항목, TCG 결과, 다른 커널에서 실행한 값을 완료된 성능 측정으로 작성하지 않는다. 이 지시서 자체가 세 워크로드의 실행 완료 증거는 아니다.
