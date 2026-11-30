# [2] 결정 정책: 후보, 파라미터, 도구

정책 판단 코드는 `include/linux/pipe_adapt_policy.h` 하나에 있다. 커널(`fs/pipe_adapt.c`)과 이 폴더의 단위 테스트·시뮬레이터가 같은 코드를 컴파일한다.

```sh
make -C tools/adapt/policy test          # 단위 테스트
make -C tools/adapt/policy pipesim
tools/adapt/policy/pipesim               # workload A~E, 15쌍 표
tools/adapt/policy/pipesim --validate    # 고정 크기 모델 vs pipebench 측정값
tools/adapt/policy/pipesim --kernel-signals   # 지금 커널처럼 시간 신호 = 0
tools/adapt/policy/pipesim -w D --trace 2 3   # G2 x S3, resize마다 stderr
tools/adapt/policy/pipesim --csv > policy-sim.csv
```

## 후보와 파라미터

`fs.pipe-adaptive-grow`, `fs.pipe-adaptive-shrink`로 고르고, `fs.pipe-adaptive-params`(정수 4개)로 기본값을 바꾼다. `0`은 기본값이다. 번호는 handoff 2 §1-3의 대응(G5 = 시뮬레이션 G6+V, S3 = S6)을 따른다.

| 인덱스 | 조건 | params | 기본값 |
|---|---|---|---|
| grow 1 = G1 | window 안 full 대기 ≥ N | `[0]` N | 2 |
| grow 2 = G2 | full이 있었고 reader 대기 횟수 > full 횟수 | 없음 | |
| grow 3 = G3 | writer 대기 시간 ≥ θ **그리고** pipe가 비어 있던 시간 ≥ θr | `[0]` θ ‰, `[1]` θr ‰ | 20 (2%), 50 (5%) |
| grow 4 = G4 | full이 있었고 점유 < cap/2였던 시간 ≥ X | `[0]` X ‰ | 100 (10%) |
| grow 5 = G5 | full이면 grow → 다음 window 건너뜀 → 그다음 2 window의 읽기 처리량이 grow 전보다 +gain 미만이면 되돌림, cooldown은 실패마다 2배. 되돌리기가 보류되면 아래 규칙을 따른다 | `[0]` gain ‰, `[1]` 첫 cooldown ms | 30 (3%), 1000 |
| shrink 1 = S1 | K window 연속 최대 점유 < cap/D이면 절반 | `[2]` K, `[3]` D | 10, 4 |
| shrink 2 = S2 | 마지막 full 이후 T가 지나면 절반, S2로 줄인 뒤 다시 커지면 T 2배 | `[2]` T ms | 1000 |
| shrink 3 = S3 | 최근 H 동안 최대 점유 × headroom을 2의 거듭제곱으로 올린 크기로 이동(H만큼 기록이 쌓인 뒤) | `[2]` H ms, `[3]` headroom ‰ | 5000, 1250 |

공통 규칙 (handoff 2 §1-4, §4)

- grow는 ×2, 절반 shrink는 ÷2. grow와 shrink가 동시에 참이면 grow.
- 크기가 바뀐 다음 window는 판단하지 않는다(최소 1 window 유지). 부분 shrink도 크기 변화로 보고 S1·S2 카운터를 리셋한다(#8).
- I/O 없이 지나간 window(`idle_windows`)는 선택한 shrink 조건이 한 번에 반영한다. shrink 인덱스 0이면 줄이지 않는다(#8).
- 판단 시점에 가득 찬 pipe에서 막혀 있는 writer가 있으면(`writers_waiting`) 그 구간은 idle이 아니다. 긴 활성 window 하나로 보고, S2는 full로 센다.
- `occ_max`는 window 시작 점유와 write 끝 표본의 최댓값이다. tick이 판단 뒤 0이 아니라 현재 `nrbufs`로 리셋하므로, read만 있던 window에서도 남은 점유가 잡힌다.
- min/max clamp는 [4]가 한다. 정책은 원하는 크기(2의 거듭제곱, 1 이상)만 낸다.

**G5 되돌리기 보류**: [4]는 점유가 목표 크기보다 크면 shrink를 보류한다. 계속 가득 차 있는 pipe(W6 tar | gzip)에서는 되돌리기 요청 한 번이 거의 항상 보류되므로, G5는 되돌리기가 적용될 때까지 다음처럼 동작한다.

- 매 window 같은 크기로 shrink를 다시 요청한다. 그동안 `ebusy_count`가 window마다 1씩 늘 수 있다.
- 되돌리기가 남아 있는 동안에는 새로 grow하지 않는다. 검증에 실패한 크기에서 다시 2배로 키우지 않기 위해서다.
- cooldown이 끝났는데도 그대로면 지금 크기를 처음 기준(grow 전 처리량)으로 다시 2 window 검증한다. 통과하면 그 크기를 받아들이고, 실패하면 cooldown을 2배로 늘리고 계속 요청한다.
- 선택한 shrink 조건이 더 작은 크기를 원하면 그쪽을 따른다. 크기가 되돌릴 크기 이하가 되면 보류가 끝난다.

**G3·G4 주의**: "비어 있던 시간"(`empty_ns`)과 "cap/2 미만 시간"(`below_half_ns`)은 아직 [1]이 수집하지 않아 커널에서는 0이다. 그래서 지금 커널에서 G3·G4는 grow하지 않는다(#3에서 요청 예정). 시뮬레이터는 두 값을 계산하며, `--kernel-signals`로 지금 커널과 같은 조건을 볼 수 있다.

## window trace (`fs.pipe-adaptive-debug=2`, #4)

tick이 window를 판단할 때마다 `trace_printk()`로 1줄을 쓴다. `/sys/kernel/debug/tracing/trace`에서 읽는다.

```
pipe_adapt_win: v,pipe_id,t_ms,elapsed_ms,cur_slots,nrbufs,target,new_slots,result,
  bytes_in,bytes_out,full_wait_ns,empty_wait_ns,empty_ns,below_half_ns,
  full_waits,empty_waits,eagain,occ_max,idle_windows,writers_waiting
```

| 컬럼 | 의미 |
|---|---|
| `v` | 형식 버전 (지금 1) |
| `pipe_id` | `%p` 해시. `pipe_adapt_dump:`(debug=1)과 같은 값 |
| `t_ms` | `ktime_get_ns()` 기준(CLOCK_MONOTONIC) ms |
| `elapsed_ms` | 판단한 window의 길이 (idle window 제외) |
| `cur_slots`, `nrbufs` | 판단 시점 크기와 점유 |
| `target` | 정책이 원한 크기 |
| `new_slots` | resize 후 실제 크기 |
| `result` | `keep` / `denied` / `deferred` / `grow` / `shrink` / `partial` |
| 나머지 | `struct pa_delta` 필드 (window delta) |

## 시뮬레이터 모델

producer → pipe → consumer를 이벤트 단위로 계산한다. 구조는 pipebench와 같다.

- producer: 4 KiB마다 작업 시간을 쓰고 write. full이면 대기(대기 1번 = full 1회).
- consumer: 정지 일정 → 최대 64 KiB read(비어 있으면 대기) → 처리.
- tick: 커널처럼 read/write 끝에서, window가 지났을 때만 판단한다.
- [4]: `[16, 256]` slot clamp, 점유량 아래로는 줄이지 않음, 요청 방향을 뒤집지 않음(PR #7).

| workload | 내용 | 전송량 |
|---|---|---|
| A | burst: consumer 30 ms 동작 / 15 ms 정지, producer 37 MiB/s | 128 MiB |
| B | 병목: consumer가 계속 19.4 MiB/s | 64 MiB |
| C | 구간 변화: 2 MiB/s(8 MiB) → 37 MiB/s(194 MiB) → 2 MiB/s(8 MiB), consumer 30/15 ms | 210 MiB |
| D | 드문 burst: consumer가 3초에 한 번 15 ms 정지 | 1024 MiB |
| E | 켜짐/꺼짐: A와 같은 바쁜 구간 10초 → 2 MiB/s 한가한 구간 15초, 3번 반복 (#23) | 시간 기준 75초 |

E는 구간이 전송량이 아니라 시간으로 끝난다. 실행 시간이 고정이라 표에는 바쁜 구간 처리량(고정 64K 대비), 한가한 구간의 시간 평균 크기, 한가한 구간이 시작된 뒤 16 slot으로 돌아오기까지 걸린 평균 시간(끝까지 돌아오지 못한 구간 수)을 낸다. `--csv`에는 `busy_mibps,idle_avg_kib,back_ms,back_miss` 컬럼이 붙고 A~D에서는 비어 있다.

C의 구간 길이는 이전 보고서에 없어 새로 정했다. 고정 크기 처리량은 pipebench 측정값(2 vCPU, kernel 6.18)과 ±3% 안에서 맞는다(`--validate`). 이전 Python 시뮬레이터 결과(A·B·D)도 거의 같게 나온다. 커널 5.4의 측정과는 아직 비교하지 않았다.
