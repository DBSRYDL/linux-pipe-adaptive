# [5] 평가 장치

워크로드 W1–W6을 KVM 게스트에서 돌려 결과 CSV를 만드는 도구다. 계획과 합의는 #14, 설계는 `tools/adapt/handoff/5-eval.md`에 있다.

커널 코드는 건드리지 않는다. 제어는 sysctl, 관측은 debugfs만 쓴다.

| 파일 | 역할 |
|---|---|
| `pipebench.c` | 워크로드와 측정. 게스트에서 실행되는 static 바이너리 |
| `plan.py` | 한 번의 부팅에서 실행할 목록(plan)을 만든다 |
| `init` | 게스트 init. plan을 순서대로 실행하고 결과 줄을 콘솔에 출력 |
| `run_bench.sh` | 커널 빌드 → initramfs → QEMU → CSV → 요약 표 |
| `analyze.py` | 게스트 로그 → CSV(`extract`), CSV → 요약 표(`summary`) |
| `results/` | 결과 CSV |

## 실행

리눅스 파일시스템의 전체 소스 체크아웃에서 실행한다. 필요한 패키지는 공용 runner와 같다 (`tools/adapt/README.md`).

```sh
# baseline: 고정 64 KiB와 고정 1 MiB, W1–W6
bash tools/adapt/bench/run_bench.sh baseline

# adaptive 조건쌍 하나 (grow 1–5, shrink 1–3)
bash tools/adapt/bench/run_bench.sh pair --grow 2 --shrink 1

# 15쌍 전부. 쌍마다 게스트를 새로 부팅한다
bash tools/adapt/bench/run_bench.sh policy

# vanilla 커널 baseline: 소스만 다른 worktree를 쓰고 도구는 이 트리 것을 쓴다
git worktree add ../lpa-vanilla 6a0d8f9
bash tools/adapt/bench/run_bench.sh baseline --src ../lpa-vanilla

# 도구가 도는지만 확인 (KVM 없이도 됨, 결과로 쓰지 않는다)
bash tools/adapt/bench/run_bench.sh smoke --allow-tcg
```

자주 쓰는 옵션:

| 옵션 | 의미 |
|---|---|
| `--only W1,W5` 또는 `--only W3-A` | 일부 워크로드만 |
| `--reps N`, `--warmup N` | 반복 횟수 (기본 10, warm-up 2) |
| `--pins diff` | 코어 배치 하나만 (기본 `same,diff`) |
| `--window-ms N`, `--params "a b c d"` | 조건쌍 실행의 정책 설정 |
| `--host-cpus 2-5` | QEMU를 호스트 코어에 고정 (`taskset -c`) |
| `--src DIR` | 빌드할 커널 소스 (기본: 이 트리) |
| `--no-build` | 이미 빌드한 커널 재사용 |

결과는 `results/<이름>-<커널 commit>.csv`에 쓴다. 이름은 `baseline`, `policy-<grow>-<shrink>`다. 게스트 원본 로그는 `tools/adapt/logs/bench-*.log`에 남는다.

전체 baseline은 커널 하나에 45분쯤 걸린다 (W3-D가 절반). 15쌍 전체는 그 여러 배다. `--only`, `--reps`, `--pins`로 줄일 수 있다.

## 측정 환경

| 항목 | 값 |
|---|---|
| 커널 | `tools/adapt/config-perf` |
| VM | `-enable-kvm -cpu host -m 4G -smp 4,sockets=4,cores=1,threads=1` |
| 게스트 코어 | writer는 CPU 0, reader는 CPU 0(`same`) 또는 CPU 1(`diff`), 표본을 뜨는 부모는 CPU 3 |
| 반복 | warm-up 2회 뒤 10회. 요약은 중앙값과 IQR |

- **KVM 없이 잰 숫자는 결과가 아니다.** `/dev/kvm`을 못 쓰면 `run_bench.sh`는 실패한다. `--allow-tcg`로 돌린 CSV는 파일 이름에 `-tcg`가 붙고 첫 줄에 경고가 들어가며, git에 올리지 않는다(`.gitignore`). TCG 게스트는 시계가 1 ms 단위(refined-jiffies)라 시간 값이 무의미하다.
- 호스트의 governor를 `performance`로, turbo를 끄는 것은 실행하는 사람이 한다. 스크립트는 현재 값을 CSV에 기록하고, 다르면 알려 준다.
- 같은 비교 안에서는 같은 호스트, 같은 옵션으로 잰 CSV만 쓴다.
- `pipe-adaptive-debug`가 1 이상인 실행의 성능 숫자는 쓰지 않는다 (#4). 이 도구는 debug를 켜지 않는다.

## 설정 (config 컬럼)

| config | 방법 |
|---|---|
| `fixed64k` | `pipe-adaptive=0`, pipe를 그대로 둔다 |
| `fixed1m` | `pipe-adaptive=0`, 벤치가 pipe마다 `F_SETPIPE_SZ(1 MiB)` |
| `adaptive-G<g>-S<s>` | `pipe-adaptive=1`, grow·shrink 인덱스, `min-slots=16`, `max-slots=256` (11/24 결정), window 100 ms |

W6도 같은 방식이다. `pipebench exec`가 pipe를 직접 만들고 두 프로그램을 fork/exec하므로 LD_PRELOAD shim이나 `init-slots`가 필요 없다 (#14의 `pipewrap`을 `pipebench`에 합쳤다).

## 워크로드

| ID | variant | 내용 | 기본 크기 |
|---|---|---|---|
| W1 | `4k`, `64k`, `1m` | 스트리밍. write 블록 크기만 다르다 | 1 GiB |
| W2 | `r50us` | 느린 reader: 읽은 4 KiB마다 50 µs 계산 (약 80 MiB/s) | 256 MiB |
| W3 | `burst` | writer가 1 MiB를 한꺼번에 쓰고 50 ms 쉬기를 반복, reader는 약 40 MiB/s | 64 MiB |
| W3 | `A` | pipesim A: producer 약 37 MiB/s, consumer가 30 ms 동작 / 15 ms 정지 | 128 MiB |
| W3 | `D` | pipesim D: 같은 producer, consumer가 3초에 한 번 15 ms 정지 | 1 GiB |
| W4 | `1b`, `512b` | pipe 두 개로 ping-pong, 왕복 시간 p50·p99 | 20만 회 |
| W5 | `p1000` | pipe 1000개에 256 KiB burst 한 번씩(250개씩 묶어 돌아가며 64 KiB씩), 그 뒤 4개만 3초 동안 스트리밍 | |
| W5 | `p1000-softdef` | 같은 것을 `pipe-user-pages-soft` 기본값으로 (adaptive만) | |
| W6 | `tar-gzip` | `tar cf - tree \| gzip -c > /dev/null` | 128 MiB |
| W6 | `cat-sort` | `cat big.txt \| sort > /dev/null` | 64 MiB |

- 지연·burst 크기 같은 수치는 `plan.py`의 `workloads()`에 모여 있다.
- reader는 64 KiB씩 읽는다(`--rbuf`). 5.4의 `pipe_read()`는 기다리는 writer가 있으면 읽기를 이어 가므로, 읽기 버퍼가 burst만큼 크면 burst 전체를 read 한 번에 가져가서 pipe 크기 효과가 사라진다. 첫 측정(11/30)은 1 MiB 버퍼였고 W3-burst에서 64 KiB와 1 MiB가 똑같이 나왔다.
- W5의 burst는 pipe 250개를 묶어 한 블록씩 돌아가며 보낸다(`--group`). pipe 하나의 burst가 약 0.3초에 걸쳐 있어 100 ms window가 몇 번 지나간다. 한 pipe씩 차례로 보내면 burst가 1 ms 남짓에 끝나 정책이 판단할 틈이 없다. 스트리밍 구간은 reader가 burst를 다 읽은 뒤에 시작한다.
- W5의 `p1000`은 `pipe-user-pages-soft=0`으로 돌린다. 기본값(16384 page)이면 pipe 1000개 × 16 slot만으로 예산이 차서 자동 grow가 거의 다 거절된다. 그 경우는 `p1000-softdef`로 따로 본다. 실행이 끝나면 기본값으로 되돌린다.
- W5의 처리량은 뒤쪽 스트리밍 구간의 값이다. W5에서 볼 것은 예약 용량이다. `reserved_end_slots`는 실행이 끝났을 때 pipe들이 붙잡고 있는 용량으로, burst 뒤 I/O가 없어서 lazy shrink가 줄이지 못한 양을 보여 준다.
- W6의 입력은 게스트 tmpfs에 고정 seed로 만든다 (`pipebench gen`). 처리량은 입력 크기 / 걸린 시간이다. gzip과 sort는 CPU가 병목이라 pipe 크기 효과가 작게 나올 수 있다.
- W6의 예약 용량에는 벤치가 만든 pipe 말고 16 slot이 더 잡힌다. BusyBox `tar`·`cat`이 `sendfile()`을 쓰고, 커널이 그때 프로세스마다 내부 pipe(`splice_pipe`)를 하나 만들기 때문이다. `total_slots`는 이것도 세고, 기존 per-UID 회계(`pipe_bufs`)도 똑같이 센다. 모든 config에 같은 양이 더해지지만 `getpipe_sz`로 재는 vanilla 값에는 들어가지 않는다.

### 워크로드 정의 버전

워크로드의 정의가 바뀌면 `plan.py`의 `WORKLOADS`를 올린다. 이 값은 CSV의 `# workloads=` 줄에 기록되고, `analyze.py summary`는 버전이 다른 결과를 따로 묶어 서로 비교하지 않는다(커널 열에 `w2`처럼 표시). 줄이 없는 파일은 1로 본다.

| 버전 | 내용 |
|---|---|
| 1 | 첫 측정(2026-11-30). reader 버퍼 1 MiB, W5는 한 pipe씩 차례로 |
| 2 | reader 버퍼 64 KiB(W1–W3, W5), W5는 250개씩 묶어 burst, 스트리밍 구간은 burst를 다 읽은 뒤 시작 |

## CSV

`#`로 시작하는 줄은 실행 정보다 (커널 commit, KVM 여부, plan 인자, 워크로드 정의 버전, 호스트 CPU·governor·turbo, QEMU 버전, 게스트 clocksource, sysctl 기본값).

| 컬럼 | 의미 |
|---|---|
| `config`, `workload`, `variant`, `pin`, `rep` | 무엇을 쟀는지 |
| `throughput_MBps` | MiB/s. W1–W3·W5는 reader가 받은 바이트 / 시간, W6는 입력 크기 / 시간 |
| `rtt_p50_us`, `rtt_p99_us` | W4의 왕복 시간. 다른 워크로드는 0 |
| `reserved_avg_slots` | 벤치의 pipe가 예약한 용량의 시간 평균 (10 ms 표본) |
| `reserved_peak_slots` | 표본 중 최댓값 |
| `grow`, `shrink`, `ebusy`, `denied`, `decide`, `resize_ns` | 실행 전후 debugfs 카운터 차이. `denied`는 `denied_count` |

#14에서 정한 위 16개 뒤에 다섯 개를 덧붙였다: `elapsed_ms`, `bytes`, `reserved_end_slots`, `reserved_src`, `write_ms`(writer가 `write()` 안에서 보낸 시간).

예약 용량은 debugfs `total_slots`에서 벤치가 pipe를 만들기 직전 값을 뺀 것이다 (`reserved_src=total_slots`). `total_slots`가 없는 vanilla 커널은 크기가 고정이므로 pipe들의 `F_GETPIPE_SZ` 합을 쓴다 (`reserved_src=getpipe_sz`). `peak_total_slots`는 부팅 후 최댓값이라 실행별 값으로 쓸 수 없어서 표본의 최댓값을 쓴다. 10 ms보다 짧은 순간 최댓값은 놓칠 수 있다.

## 요약

```sh
python3 tools/adapt/bench/analyze.py summary results/baseline-*.csv results/policy-2-1-*.csv --x 90
```

(kernel, config, workload, variant, pin)마다 처리량 중앙값과 IQR, `fixed1m` 대비 처리량·p99·예약 용량 비율을 표로 낸다. `--x 90`은 `fixed1m` 처리량의 90% 이상인 config에 `ok`, 아니면 `low`를 붙인다 (README §0의 X, handoff 2 §5-2의 선별 규칙).

비교할 `fixed1m` 행은 **같은 커널, 같은 워크로드 정의 버전**으로 잰 같은 워크로드·variant·pin에서만 찾는다. 커널은 CSV의 `kernel_source_commit` 줄로 구분하므로, 위처럼 `baseline-*.csv`에 main과 vanilla가 같이 걸려도 두 baseline이 섞이지 않고 조건쌍 결과는 자기 커널의 baseline과 비교된다. 그 커널의 `fixed1m`이 없으면 비율 칸을 비우고 알려 준다. TCG로 만든 CSV는 커널 이름에 `-tcg`가 붙어 KVM 결과의 기준으로 쓰이지 않는다.

`extract`는 로그가 온전하지 않으면 CSV를 만들지 않는다: `BENCH_DONE`이 없거나, 실패한 실행이 있거나, 필드 수가 다른 줄이 있거나, plan이 약속한 줄 수와 다르거나, 커널 경고가 있을 때.

호스트 쪽 단위 테스트:

```sh
python3 -m unittest discover -s tools/adapt/tests -p "test_*.py"
```
