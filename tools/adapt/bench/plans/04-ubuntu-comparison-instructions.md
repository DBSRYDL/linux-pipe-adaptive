# Ubuntu 노트북에서 원본 커널과 우리 커널 직접 비교하기

작성일 2026-12-07. 이 지시서를 Claude Code에 전달한다. 친구 노트북에 설치된 Ubuntu에서 원본 커널과 우리 커널을 번갈아 부팅해 벤치마크한다. Ubuntu·프로그램·데이터·디스크는 그대로 사용하므로 VM 디스크 이미지와 KVM은 필요 없다.

## Claude Code에 전달할 작업

저장소는 [DBSRYDL/linux-pipe-adaptive](https://github.com/DBSRYDL/linux-pipe-adaptive)다. 먼저 현재 Ubuntu 커널에서 측정 환경을 준비하고 원본 결과를 저장해라. 우리 커널은 `origin/main`의 커밋 하나로 빌드하고, 노트북 주인이 부팅 메뉴에서 그 커널을 선택하면 같은 측정을 이어가라.

- 원본은 시작 시 `uname -r`로 확인한 현재 Ubuntu 커널이다. 해당 버전의 기존 바이너리를 사용한다.
- 기존 W1–W6와 W3-E, 실제 워크로드 `tar | pigz`, `minimap2 | samtools sort`, `pg_dump | pigz`를 모두 범위에 넣는다. 세 실제 워크로드의 예비실험을 각각 수행하고, 예비 결과로 정식 반복 조건을 정한다.
- 기존 `pipebench`, 계획 생성기와 분석 도구를 사용한다. 수정 범위는 빌드 설정과 실험 준비·명령 실행이다. 커널 로직, 실행기, 관측 기능의 추가 구현은 이번 실험 범위 밖이다.
- 설치할 커널과 부팅 절차를 노트북 주인에게 보여 준 뒤 설치·부팅을 진행한다. 기존 Ubuntu 커널과 복귀 경로를 보존한다. 자동 재부팅은 하지 않는다.
- 결과와 재개 기록은 로컬에 저장한다.

## 1. 비교 설정

| 설정 ID | 직접 부팅할 커널 | pipe 설정 |
|---|---|---|
| U64 | 처음 확인한 Ubuntu 원본 | 기본 용량과 페이지 크기를 확인. 64 KiB일 때 U64 표기 |
| U1M | 같은 Ubuntu 원본 | 대상 pipe에만 수동 1 MiB |
| A64 | 우리 커널 | adaptive off, 기본 64 KiB 확인 |
| A1M | 우리 커널 | adaptive off, 대상 pipe에만 수동 1 MiB |
| G3S1 | 우리 커널 | adaptive on, G3-S1, 16–256 slot |
| G4S1 | 우리 커널 | adaptive on, G4-S1, 16–256 slot |

G3S1/U64와 G4S1/U64는 두 커널 구성 전체의 비교다. 커널 버전과 빌드 설정의 차이도 포함하므로 adaptive 자체의 효과는 같은 우리 커널에서 off와 on을 비교해 설명한다. G3S1/A64, G4S1/A64, 각 정책/A1M도 보고한다. 일반적인 4 KiB 페이지가 아니거나 기본 pipe가 64 KiB가 아니면 실제 용량을 기록하고 같은 용량이라고 가정하지 않는다.

## 2. 원본 부팅에서 환경 준비와 측정

전용 로컬 디렉터리를 `LAB`으로 정한다. 저장소의 Linux 전체 체크아웃에서 구현·도구 SHA를 고정한다. 아래 기록은 재부팅 후에도 접근할 수 있는 디스크에 저장한다.

```bash
uname -a
cat /etc/os-release
cat /proc/sys/kernel/random/boot_id
getconf PAGESIZE
lscpu -e=CPU,CORE,SOCKET,NODE,ONLINE,MAXMHZ
findmnt -n -o SOURCE,FSTYPE /
findmnt -n -o TARGET,SOURCE,FSTYPE -T /boot
lsblk -f
free -h
df -h . /boot
```

`uname -r`, `/boot/vmlinuz-<release>`와 `/boot/config-<release>`의 hash, 부팅 모드, 현재 Secure Boot 상태, 저장장치와 루트 파일시스템을 확인한다. 권한이 필요한 파일의 hash는 승인된 읽기 권한으로 구한다. 시작한 원본 release와 커널 패키지를 manifest에 고정한다.

필요한 빌드 도구와 GNU tar, pigz, minimap2, samtools, PostgreSQL, util-linux, BusyBox 등을 설치 가능한 버전으로 준비한다. 설치·다운로드·빌드·데이터 적재는 성능 측정과 분리한다. 자동 패키지 갱신으로 부팅 커널이나 도구가 달라졌는지 각 세션에서 확인한다. 전원 연결, CPU governor, 터보, 온도, CPU 배치와 실행 계정을 기록한다. 같은 작업량·cache 준비·CPU 배치에서 순차 측정한다.

기존 테스트와 벤치 바이너리는 아래처럼 준비한다. 프로그램은 같은 바이너리와 파일시스템에서 실행한다.

```bash
python3 -m unittest discover -s tools/adapt/tests -p 'test_*.py'
gcc -O2 -Wall -Wextra -Werror -o "$LAB/pipebench" tools/adapt/bench/pipebench.c
```

이 부팅에서 먼저 4–7절의 U64·U1M 예비 비교를 수행한다. 새 커널 부팅 전에 명령·결과·실패 항목과 다음 실행 지점을 `resume.md`에 기록한다. 준비 1회와 측정 3회를 기본 예비 반복으로 삼는다. 기존 W1–W6도 정식 진입 전에는 아래 계획의 반복 옵션을 예비 횟수로 바꾼다.

## 3. 우리 커널 빌드와 직접 부팅

Ubuntu의 기존 `/boot/config-<원본 release>`를 별도 빌드 디렉터리의 시작점으로 사용하고 대상 소스 버전에 맞추어 `olddefconfig`를 적용한다. 최종 설정에서 루트 디스크, 파일시스템, 부팅·initramfs, 실제 사용 중인 암호화/LVM, 네트워크와 입력 장치의 호환성을 확인한다. 정책 카운터가 필요하면 `CONFIG_DEBUG_FS`도 확인한다. `tools/adapt/config-perf`는 ATA와 ext4가 꺼져 있는 QEMU 게스트용 설정이다. 노트북 부팅에는 장비에 맞춘 설정을 쓴다.

커널에 `-lpa-bench-<짧은 SHA>`처럼 고유 release 접미사를 지정하고 build SHA·최종 `.config`·toolchain을 기록한다. 디스크 공간과 필요한 장치의 Linux 5.4 드라이버 지원을 확인한다. 컴파일에 실패하면 호환 toolchain과 빌드 설정을 확인하고, 장치 지원이나 사용자 공간 호환성이 부족하면 해당 이유를 `resume.md`에 남긴다.

빌드가 끝나면 설치 전에 새 release, 모듈 디렉터리, 기존 원본 부팅 항목, `/boot` 여유, 새 initramfs에 필요한 드라이버를 확인한다. 노트북 주인의 승인 후 Ubuntu의 설치 절차로 별도 커널과 그 버전의 모듈·부팅용 initramfs를 설치한다. 모듈이 필요한 빌드는 모듈을 먼저 설치한다. 이 initramfs는 Ubuntu를 부팅할 때 쓰는 파일이다. [Linux 커널 설치 안내](https://docs.kernel.org/admin-guide/verify-bugs-and-bisect-regressions.html)

Secure Boot가 활성화돼 있다면 신뢰된 서명·모듈 로딩 절차를 장비 주인과 확인한다. 현재 보안 설정에서 시험 커널을 부팅할 수 없으면 원본 측정 결과를 보관하고 막힌 이유를 기록한다. [Ubuntu Secure Boot 안내](https://documentation.ubuntu.com/security/security-features/platform-protections/secure-boot/)

노트북 주인이 부팅 메뉴에서 우리 커널을 선택해 일회성으로 부팅한다. 부팅 실패 시 원래 Ubuntu 항목을 선택해 복귀한다. 부팅 직후 `uname -r`, boot ID, `/proc/cmdline`, `/proc/sys/fs/pipe-adaptive` 존재 여부를 확인하고 예상한 release와 다르면 측정 전에 해결한다. 우리 커널이 맞으면 4–7절의 A64·A1M·G3S1·G4S1을 실행한다.

## 4. 기존 W1–W6와 W3-E를 Ubuntu에서 직접 실행

`run_bench.sh`와 `bench/init`은 QEMU 게스트를 전제로 한다. 특히 `bench/init`은 마지막에 강제 재부팅하므로 Ubuntu에서 호출하지 않는다. `plan.py`가 만든 명령 목록과 이미 빌드한 `pipebench`를 사용한다.

```bash
python3 tools/adapt/bench/plan.py baseline --no-adaptive \
  --reps 5 --warmup 2 --pins same,diff > "$LAB/plan-ubuntu"
python3 tools/adapt/bench/plan.py baseline \
  --reps 5 --warmup 2 --pins same,diff > "$LAB/plan-adaptive-off"
python3 tools/adapt/bench/plan.py pair --grow 3 --shrink 1 \
  --reps 5 --warmup 2 --pins same,diff > "$LAB/plan-g3s1"
python3 tools/adapt/bench/plan.py pair --grow 4 --shrink 1 \
  --reps 5 --warmup 2 --pins same,diff > "$LAB/plan-g4s1"
```

원본 부팅에서는 `plan-ubuntu`만, 우리 부팅에서는 나머지 세 계획을 실행한다. 기능 확인용 목록에는 작은 `--scale`과 1회 반복을 적용한다. 예비 비교에서는 원래 데이터 크기를 사용한다. 정식 W3-E의 반복은 `plan.py`의 준비 0회·측정 최대 3회 규칙을 따른다.

- `gen`·`run` 줄은 앞의 동사와 인자를 구분해 기존 `"$LAB/pipebench"`로 실행한다. `gen`의 `/tmp/tree`·`/tmp/big.txt` 및 W6 명령의 해당 경로는 실험 디렉터리로 치환한다. 실제 BusyBox 절대 경로를 사용한다. plan의 공백 구분 형식에 맞게 실험 경로는 공백 없는 경로로 잡고, 목록을 셸 `eval`로 실행하지 않는다.
- `sysctl` 줄은 Linux의 `fs.<이름>` 설정에 적용한다. **호스트 전체에 적용되는 변경이다.** 변경 전 값과 소유자 동의를 기록하고, 성공·실패·중단 시 처음 값으로 복구한다. 특히 W5의 soft limit은 plan 끝의 상수 대신 원래 호스트 값으로 복구한다. 1 MiB 설정이 권한이나 UID 한도로 실패하면 실제 오류를 남긴다. 일부 설정만 root로 실행하지 않는다.
- 기존 `same/diff`는 CPU 0·1 및 시스템의 마지막 CPU를 선택한다. 선택된 CPU가 온라인이고 허용 집합에 있는지, 서로 다른 코어 조건이 실제 물리 코어를 쓰는지 기록한다. 장비에서 지원되지 않는 배치는 미실행 사유를 남기거나 양쪽에 동일한 대체 배치를 먼저 정한다.
- `BENCH_ROW`와 자식 종료 코드를 보관하고 `plan.py --rows`와 대조한다. 모든 명령이 성공하고 행 수가 맞을 때만 `BENCH_DONE runs=<실행한 run 수> failed=0`을 붙여 `analyze.py extract`로 확인할 수 있다. 커널 경고는 각 실행의 커널 로그에서 별도로 점검한다. 메타데이터에 `execution_mode=native`, 실제 kernel release·hash, boot ID, workload version을 남긴다. 분석기의 가속기 분류는 기존 QEMU 결과용이므로 네이티브 결과는 부팅별 원시 CSV에서 직접 집계한다.

우리 커널의 수집·판단 비용도 비교하려면 `pair --grow 3 --shrink 1 --min-slots 16 --max-slots 16`으로 기존 계획을 추가 생성한다. `decide > 0`, `grow=shrink=0`인지 확인한다. 기존 15개 정책 전체 재탐색은 G3-S1/G4-S1 비교와 별도 범위로 유지한다.

## 5. 실제 데이터와 프로그램 준비

세 종류를 모두 최소 한 셀 이상 실행한다. 노트북 자원에 맞는 실제 데이터 부분집합을 정식 전에 고정하고, 원본·우리 양쪽에 같은 파일을 사용한다.

| 워크로드 | 실제 입력 | 최소 후보 |
|---|---|---|
| tar / pigz | Linux 5.4.214 소스 전체 또는 고정한 실제 소스 부분집합 | 압축 -6/p1와 -1/p2 |
| minimap2 / samtools | SRR065390의 올바른 paired FASTQ 부분집합, C. elegans WBcel235 reference | minimap2 t2, sort thread 1 |
| pg_dump / pigz | IMDb title.basics 공개 데이터를 적재한 전용 DB | plain dump, pigz -6/p1와 -1/p2 |

상세 출처·검증은 [1순위](01-tar-pigz.md), [2순위](02-minimap2-samtools.md), [3순위](03-pgdump-pigz.md)를 따른다. 기본 첫 입력은 FASTQ 100,000 pair, IMDb 100,000행 같은 작은 실제 부분집합으로 기능을 확인하고, 실행 시간이 충분하면 1,000,000 이상으로 늘려 예비 크기를 확정한다. 표본 추출 규칙·행/read 수·hash를 보존한다. 반복 복제나 sleep으로 부하를 꾸미지 않는다.

DB는 기존 서비스와 분리한 전용 로컬 인스턴스를 사용한다. 서버·pg_dump·psql major를 맞추고 배포판 패키지를 우선 사용한다. 적재 및 내용 검증을 측정 전에 끝내고 실험 동안 같은 데이터를 유지한다. 로컬 접속 인증을 준비하고 비밀번호는 로그에서 제외한다. 두 커널에서 PostgreSQL 시작과 캐시 준비를 동일하게 수행한다.

## 6. 기존 pipebench exec로 세 종류 실행

2절에서 빌드한 동일한 pipebench로 실행한다. CPU 배치와 파일 출력에는 기존 `--pin none`, `taskset`, `sh -c`를 사용한다. 아래 CPU 번호는 예시다. 온라인 CPU와 물리 코어 구조를 확인해 두 부팅에 같은 배치를 사용한다.

출력을 저장하는 셸은 단순 redirection 후 exec하며 추가 pipe를 만들지 않는다. 각 반복은 `--warmup 0 --reps 1`로 실행하고 바깥 반복 명령에서 고유 RUN_OUT을 만든다. 이를 통해 준비·측정 실행의 결과 파일이 서로 덮어써지지 않게 한다. stderr와 원본 CSV도 일반 파일로 저장한다.

### 비교 설정

- U64/A64: `--size` 생략, 새 pipe 기본 크기 확인. 우리 커널은 adaptive=0.
- U1M/A1M: `--size 1m`, 우리 커널은 adaptive=0.
- G3S1/G4S1: `--size` 생략. 우리 커널의 min=16/max=256, window=100 ms, params 기본, debug=0, grow=3 또는 4, shrink=1, adaptive=1.
- 부팅된 커널과 비교 ID를 확인하고 그 설정에 해당하는 sysctl만 적용한다. 원본 비교에서는 adaptive sysctl을 사용하지 않는다.
- 예제의 `SIZE_ARGS`는 Bash 배열이며 fixed1m에서 `( --size 1m )`, 나머지에서 `()`로 설정한다. CFG는 설정 ID다. 변수·경로는 실행 전에 실제 값으로 정한다.

### tar와 pigz

```bash
taskset -c 3 "$LAB/pipebench" exec --header --pin none \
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
taskset -c 3 "$LAB/pipebench" exec --header --pin none \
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
taskset -c 3 "$LAB/pipebench" exec --header --pin none \
  --config "$CFG" --label REAL --variant pgdump-pigz-L1-P2 \
  --bytes "$SQL_BYTES" --warmup 0 --reps 1 "${SIZE_ARGS[@]}" \
  -- /usr/bin/taskset -c 0 /usr/bin/pg_dump -d "$BENCH_DB" \
  --format=plain --compress=0 --no-owner --no-privileges \
  -- /usr/bin/taskset -c 1,2 /bin/sh -c \
  'exec /usr/bin/pigz -1 -b 128 -n -p 2 > "$1"' lpa-output \
  "$RUN_OUT/backup.sql.gz" \
  >"$RUN_OUT/bench.csv" 2>"$RUN_OUT/program.stderr"
```

전용 DB의 로컬 접속 인증을 먼저 검증한다. 접속 사용자·socket·port는 환경변수 등으로 고정하고 필요하면 실제 설치된 같은 major의 pg_dump 절대 경로를 사용한다.

SQL_BYTES는 준비 실행에서 구하고 전체 시간도 함께 보고한다. 압축 검사 후 별도의 빈 검증 DB에 `pigz -dc | psql -X -v ON_ERROR_STOP=1`로 복원하고 schema·행 수·NULL 수·내용 digest를 비교한다. 복원은 측정 밖에서 수행한다.

## 7. 관측 범위와 결과 해석

실행 시간, 작업량, 출력 무결성을 공통 지표로 삼는다. 우리 커널에서 읽을 수 있는 `total_slots`는 내부 pipe를 포함한 시스템 증분이다. 원본 `F_GETPIPE_SZ`는 대상 pipe의 용량을 반환한다. `reserved_src`가 다른 값은 표에서 따로 표시하고 그 사이의 절감률은 계산하지 않는다. 호스트의 debugfs는 실험 목적으로 해제할 필요가 없다.

동일 실행 계정에서 양쪽 모두 `reserved_src=getpipe_sz`인 경우에는 대상 pipe의 용량을 보조 지표로 비교할 수 있다. 부모가 read fd를 보유하는 기존 exec의 수명 한계도 함께 기록한다. 읽을 수 없는 카운터는 N/A로 표시한다. adaptive 설정에서 실험 대상 pipe를 `F_SETPIPE_SZ`로 설정하지 않는다. 필요한 경우 별도 진단 실행으로 실제 호출 여부를 확인한다.

## 8. 예비실험부터 보고까지

1. 원본에서 세 실제 워크로드의 예비실험을 하고 출력 무결성을 확인한다. 재부팅 뒤 같은 데이터·명령·CPU 배치로 우리 커널의 예비실험을 수행한다. 두 커널의 결과를 확인할 때까지 한쪽의 측정만으로 최종 결론을 내리지 않는다.
2. 큰 pipe의 이득과 불필요한 확장 여부를 보고 정식 셀을 확정한다. 여섯 설정의 예비 기록은 모두 보관한다. 셀이 확정되기 전에 수집한 결과를 정식 반복에 섞지 않는다.
3. 정식 실제 워크로드는 선정 셀·설정·부팅마다 준비 2회+측정 5회다. 독립 부팅 2개를 확보하면 셀당 여섯 설정 × 2부팅 × 7회로 84회다. 부팅 전환 횟수가 제한되면 해당 횟수를 기록하고 한 부팅의 반복으로 재현성을 주장하지 않는다.
4. 정식 재부팅도 노트북 주인이 직접 진행한다. 각 부팅 뒤 release와 boot ID를 확인하고 `resume.md`를 읽어 이어서 실행한다. 끝나면 처음 Ubuntu 커널로 복귀할 수 있게 안내한다.
5. 결과 폴더에는 환경·커널·도구·데이터·실행 설정 manifest, 명령 목록, 원본 로그·CSV와 검증 결과를 둔다. 부팅별 중앙값, IQR, 최솟값·최댓값, 처리량·완료 시간 비율과 실패 원인을 보고한다.

최종 보고에는 W1–W6·W3-E와 실제 세 종류의 각 실행 상태, 정확한 원본/우리 release, 비교한 설정과 반복 수, 압축·BAM·SQL 복원 검증, 관측 범위, 미완료 명령과 재개 방법을 포함한다. 커널 설치나 부팅에서 막히면 이미 측정한 원본 결과와 가능한 준비를 보존하고, 우리 커널 결과를 미측정으로 기록한다.
