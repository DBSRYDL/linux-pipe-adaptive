# Handoff 2 — 결정 정책

> **C안 통합 변경 (현재 브랜치)**: `pipe_adapt_allowed(p, original_target)`는 clamp 후의 목표로 사전 판단한다. `pipe_adapt_resize_locked(p, original_target)`가 범위 재계산 및 원자적 예산 최종 검사를 수행한다. [4]는 pipe/UID 계정을 바꾸지 않으며 [3]만 예약·복구·축소 성공 후 차감한다. 부분 shrink는 1차에 포함한다. 아래 예전의 race 허용/EBUSY-only 설명은 이 계약으로 대체한다. 상세: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

| 항목 | 내용 |
|---|---|
| 담당 | 최성욱 |
| 브랜치 | `feat/policy` |
| 시작 조건 | PR #7(stub과 C안 제약 포함) merge 완료 (11/24). 구현은 PR #12 |
| 앞 단계 | [1] 신호 수집 (손의권) |
| 뒤 단계 | [4] 제약 처리 (김대준) → [3] resize (이윤교) |

```
[1 신호] ──stats──▶ [2 정책] ──target slots──▶ [4 제약] ─▶ [3 resize]
                      ▲ 여기
```

> **11/25 갱신**: #3, #4, #8, #9와 PR #7·#12 리뷰에서 합의한 내용을 반영했다. §1의 1–6, 8, 9는 PR #12에 구현되어 리뷰 중이다. 후보별 정의·기본값·`params` 칸은 `tools/adapt/policy/README.md`가 기준이다.

---

## 1. 해야 할 일

1. [ ] **window 판단과 snapshot 관리**
   - window 확인은 tick이 한다 (PR #7의 fast path). decide는 window가 지났을 때만 불린다.
   - decide가 delta(`st - snap`)를 계산하고 `snap = st`, `t_last_decide = jiffies`로 갱신한다. `occ_max`를 현재 `nrbufs`로 되돌리는 것과 `decide_count` 증가는 tick이 한다.
   - `t_last_decide == 0`은 **첫 window 표시**다. 새 pipe와, adaptive를 off → on 한 뒤 tick이 0으로 되돌린 pipe(#9, PR #13)가 해당한다. 이 window는 측정 시작으로만 쓰고(크기 유지) `snap`을 새로 잡으며 정책 상태를 0으로 만든다.
   - 그래서 `t_last_decide`와 `last_active`를 `pipe_adapt_init()`에서 `jiffies`로 초기화하지 않는다 (PR #12, [1]·[4] 동의. PR #7 리뷰 1번 제안을 대체).
   - idle은 `last_active`가 아니라 **지난 window 수**로 판단한다: `idle_windows = elapsed / window - 1` (2 window 이상 지났을 때). tick은 모든 read/write에서 돌므로 그 사이에는 I/O가 없었다. tick이 돌 때는 [1]이 이번 I/O로 `last_active`를 이미 갱신한 뒤라 쓸 수 없다.
   - 판단 시점에 가득 찬 pipe에서 막혀 있는 writer가 있으면(`p->waiting_writers > 0`) 그 구간은 idle window로 세지 않고 긴 활성 window 하나로 본다. 대기 횟수는 대기가 끝날 때 기록되므로 S2는 이 window를 full로 센다 (PR #12).
2. [ ] **delta helper** — 조건 함수들이 공통으로 쓸 구간 값 구조체 (§3)
3. [ ] **조건 후보 포팅** — 시뮬레이션의 grow 후보 G1–G5, shrink 후보 S1–S3를 `include/linux/pipe_adapt_policy.h`에 구현한다 (§3).
   - 인덱스 0 = "항상 false" (비활성)
   - `fs.pipe-adaptive-grow`, `fs.pipe-adaptive-shrink`로 고른다 → 15쌍을 재빌드 없이 비교
   - 번호는 이전 시뮬레이션 후보와 아래처럼 대응한다 (#3).

     | 번호 | 조건 |
     |---|---|
     | G1–G4 | 시뮬레이션의 G1–G4 |
     | G5 | G6+V: grow 후 처리량 검증, 실패 시 되돌림. 되돌리기는 부분 shrink나 보류가 될 수 있다. 보류되면 적용될 때까지 매 window 다시 요청하고 그동안 새로 grow하지 않는다 (`tools/adapt/policy/README.md`) |
     | S1, S2 | 시뮬레이션의 S1, S2 |
     | S3 | S6: 최근 5초 최대 점유 × 1.25. window별 `occ_max`를 [2]가 자기 상태에 1초 단위 5칸으로 모은다 |

   - G3·G4는 시간 신호가 필요하다. 정의는 #3에서 합의했다: `empty_ns`(`nrbufs == 0`이던 시간), `below_half_ns`(`nrbufs * 2 < buffers`이던 시간). [1]이 `ktime_get_ns()`를 상태가 바뀔 때만 읽어 누적하고 `pipe_adapt_time_signals()`로 열린 구간까지 더한 값과 공백 중 상태(이전 tick이 끝난 시점의 상태)를 준다.
   - idle 보정: 공백 중 상태(`empty_gap` / `below_half_gap`)가 참이면 [2]가 그 delta에서 `idle_windows * window_ms`만큼 뺀다 (0 아래로는 내리지 않음). 판단 시점의 상태는 쓰지 않는다. 판단은 공백을 끝낸 I/O를 기록한 뒤에 돌아서, 그 I/O가 상태를 닫았으면 보정이 빠지고 열었으면 공백과 무관한 값에서 빼게 된다 (PR #27 리뷰). 비율의 분모가 idle window를 뺀 활성 구간이기 때문이다.
   - [1]의 helper가 들어오기 전에는 두 값이 0이라 커널에서 G3·G4는 grow하지 않는다.
4. [ ] **크기 결정 규칙**
   - grow가 참이면 `cur * 2`, shrink가 참이면 `cur / 2`, 둘 다 참이면 **grow 우선**
   - idle catch-up (lazy shrink): I/O 없이 지나간 window(`idle_windows`)를 **선택한 shrink 조건이** 한 번에 반영한다 (S1·S2는 주기가 찬 횟수 `k`만큼 `cur >> k`, S3는 기록에 0을 채움). shrink 인덱스가 0이면 idle 뒤에도 줄이지 않는다 (#8). 계산은 idle 길이와 무관하게 상수 시간이어야 한다 (`pipe->mutex` 안).
   - 크기가 바뀐 다음 window는 판단하지 않는다 (최소 1 window 유지).
   - 결과는 **항상 2의 거듭제곱**이어야 한다 (5.4 ring이 `& (buffers-1)`로 인덱싱하기 때문)
   - min/max 범위 clamp는 하지 않는다. [4]가 `[min, max]`와 현재 점유로 clamp한 실효 크기로 판단하고, 요청 방향을 뒤집지 않는다 (PR #7). 예: 현재 2 slot, `min-slots = 16`이면 shrink 요청은 유지로 처리되고(거절 카운터 없음) grow 요청은 16으로 커진다.
5. [ ] **임계값 sysctl** — 조건마다 임계값을 sysctl로 따로 만들지 말고, 정수 배열 `fs.pipe-adaptive-params`(예: 4칸, `proc_dointvec`) 하나로 둔다. 조건 함수가 `params[i]`를 읽는다
   - `[0]`, `[1]`은 grow, `[2]`, `[3]`은 shrink 조건이 쓴다. `0`은 기본값이고 음수는 거부한다.
   - 허용되는 모든 `params`·window 조합이 문서대로 동작해야 한다. window 수를 세는 정책 카운터는 u32다 (PR #12 리뷰).
6. [ ] **테스트용 정책** — 인덱스 99 = 오실레이터
   - PR #7에 selftest 빌드 전용으로 들어 있다. grow와 shrink를 둘 다 99로 설정하면 window마다 min과 max 사이를 오간다 (`bash tools/adapt/run_qemu_test.sh --selftest`).
   - resize 비용 측정용 빌드는 `--perf --selftest`로 만든다 (#8). production 빌드에는 99를 노출하지 않으므로 [2]가 따로 납품할 것은 없다.
7. [ ] 커널 실험 (§5) 후 상위 조건쌍 2–3개를 선정하고 결과를 보고
8. [ ] **window 판단 trace (`debug=2`)** — `fs.pipe-adaptive-debug=2`이면 tick이 window를 판단할 때마다 `trace_printk()`로 1줄을 출력한다 (#4).
   - 접두어 `pipe_adapt_win:`, 컬럼 `v, pipe_id, t_ms, elapsed_ms, cur_slots, nrbufs, target, new_slots, result` + `struct pa_delta` 필드 순서. 마지막 컬럼은 `writers_waiting`이다.
   - `t_ms`는 `ktime_get_ns()`(CLOCK_MONOTONIC) 기준
   - `result`는 반환값이 아니라 allowed 결과와 `cur_slots`·`new_slots`·`target` 비교로 정한다: `keep` / `denied` / `deferred` / `grow` / `partial` / `shrink`
   - sysctl(0/1/2)은 PR #12가 공용 테이블에 등록한다. [1]은 `debug == 1`일 때 해제 시점 dump만 한다 ([1]·[4] 동의).
   - `trace_printk()`는 debug 값과 무관하게 부팅 배너와 sched probe 비용이 생긴다. [5]가 baseline(#14)에서 차이를 재고, 보이면 `TRACE_EVENT`로 바꾼다 (컬럼은 유지).
9. [ ] **`snap` 분리** — `snap`을 누적 핵심 필드 7개(`bytes_in`, `bytes_out`, `full_wait_ns`, `empty_wait_ns`, `full_waits`, `empty_waits`, `eagain`)만 담는 `struct pipe_adapt_snap`(48 B)으로 바꾼다 (#3, [1] 동의). 시간 신호가 들어오면 `empty_ns`, `below_half_ns` 2개를 추가한다.

---

## 2. 수정할 파일

| 파일 | 내용 |
|---|---|
| `include/linux/pipe_adapt_policy.h` (신규) | 정책 판단 함수, `struct pa_delta`, `struct pa_policy_state`. 커널과 사용자 공간이 같은 코드를 컴파일한다 |
| `fs/pipe_adapt.c` | `pipe_adapt_decide()`, delta 계산, 정책 sysctl(`params`, `debug`) 등록, tick 안의 `debug=2` 출력 |
| `include/linux/pipe_adapt.h` | `struct pipe_adapt_snap`, `pipe_adapt_state`의 `pol`, config의 `params`·`debug` |
| `tools/adapt/policy/` (신규) | 단위 테스트 `test_policy.c`, 시뮬레이터 `pipesim.c`, 후보·`params` 표 |
| `tools/adapt/tests/pipe_policy_smoke.c` (신규) | QEMU guest 테스트 (`POLICY_TEST` 접두어) |
| `README.md` | §4의 `snap`·`pol`, §6 새 헤더, §7 새 sysctl |

`fs/pipe.c`는 고치지 않는다.

---

## 3. 이전 단계에서 받는 정보 (입력)

```c
unsigned int pipe_adapt_decide(struct pipe_inode_info *p, struct pipe_adapt_state *s);
```

| 출처 | 값 | 비고 |
|---|---|---|
| [1] `s->st` | 누적 stats (bytes, full/empty 대기 횟수·ns, eagain, last_full, last_active) | 읽기 전용 |
| [1] `s->st.occ_max` | 이번 window 최대 점유 (write 끝마다 갱신되므로 full이 아닐 때의 최대도 잡힘) | decide 후 tick이 0이 아니라 현재 `nrbufs`로 리셋. window 시작 점유가 들어가므로 read만 있던 window에서도 남은 점유가 잡힌다 |
| 본인 소유 `s->snap`, `s->t_last_decide`, `s->pol` | 직전 window 시점과 정책 상태. `t_last_decide == 0`은 첫 window 표시이고, off → on 뒤에는 tick이 0으로 되돌린다 (PR #13) | 본인이 갱신 |
| `p->buffers` | 현재 슬롯 수 | 읽기 전용 |
| `p->nrbufs` | 현재 점유 슬롯 수 | 읽기 전용 |
| sysctl | grow/shrink 인덱스, window-ms, params[] | |

**추상화: 정책은 아래 두 구조체만 본다.** pipe 내부를 직접 만지지 않으므로 같은 코드를 사용자 공간 단위 테스트와 시뮬레이터가 그대로 컴파일한다.

```c
struct pa_delta {                 /* 이번 window 값 (st - snap) */
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u64 empty_ns, below_half_ns;  /* 시간 신호, [1]이 주기 전에는 0 (#3) */
	u32 full_waits, empty_waits, eagain;
	u32 occ_max;
	u32 elapsed_ms;               /* 활성 window 길이 (idle window 제외) */
	u32 idle_windows;             /* 그 앞에 I/O 없이 지나간 window 수 */
	u32 window_ms;
	u32 cur_slots, occ_now;
	u32 writers_waiting;          /* 판단 시점에 막혀 있는 writer 수 */
};

/* 한 window의 판단. 반환값은 원하는 크기(slot). */
u32 pa_policy_decide(struct pa_policy_state *ps, const struct pa_delta *d,
		     u32 grow, u32 shrink, const struct pa_params *pp);
```

- `struct pa_policy_state`(72 B)는 pipe별 정책 상태다: S1 연속 횟수, S2 경과와 주기, S3 기록 5칸, G5 검증·cooldown.
- 후보 대부분이 이전 window의 상태를 봐야 해서, 후보마다 `pa_cond_fn` 하나를 두는 대신 인덱스로 분기하는 함수 하나로 구현했다. README §4의 `pa_cond_fn` 타입은 쓰지 않지만 팀 결정 전이라 그대로 두었다 (§8).

---

## 4. 다음 단계로 넘기는 정보 (출력)

| 반환값 | 의미 |
|---|---|
| `== p->buffers` | 변경 없음 (tick이 여기서 멈춤) |
| `> p->buffers` | grow 요청 |
| `< p->buffers` | shrink 요청 |

**계약**
- 반환값은 2의 거듭제곱, 1 이상.
- 허용 여부(min/max, per-UID budget, `user_set`)는 [4]가 판단한다. 정책은 "원하는 크기"만 낸다.
- shrink 요청은 현재 점유 때문에 요청보다 덜 줄어들 수 있다 (부분 shrink, PR #7). [2]는 요청 전 크기와 실제 `p->buffers`를 비교해 결과를 판단하고, 부분 shrink도 **shrink 성공**으로 보고 S1의 연속 window 카운터 등 정책 상태를 리셋한다 (#8).
- `pipe_adapt_resize_locked()`의 반환값 0은 "성공 또는 보류"라서 결과 판단에 쓰지 않는다.
- debugfs `decide_count`는 window가 지나 실제로 판단한 경우에만 증가한다 (tick이 센다).
- 전역 `grow_count`/`shrink_count`는 자동 resize 성공만 센다. 점유로 막힌 shrink는 `ebusy_count`, 이미 도달한 방향 경계는 유지로 처리되어 거절 카운터가 없다 (PR #7).

---

## 5. 실험

### 5-1. 시뮬레이션 → 커널 이식 확인
- 15쌍을 모두 포팅했다. `tools/adapt/policy/pipesim`이 커널과 같은 정책 코드로 돌고, 고정 크기 모델은 pipebench 측정값과 ±3% 안에서 맞는다. 커널 5.4 측정과의 비교는 [1] 신호 수집(PR #13)이 들어온 뒤에 한다.
- 판단 순서 비교는 `debug=2` 출력(§1-8)과 시뮬레이터의 window별 판단을 맞대어 본다. pipe 수명 합계(`debug=1`)로는 순서를 비교할 수 없다 (#4).
- 시뮬레이터 입력(workload 재현)은 [5]가 bpftrace로 기록한 호출 단위 trace를 받는다 (#4).
- 정책 시뮬레이터는 부분 shrink와 `[16, 256]` clamp를 흉내 낸다 (#8).

### 5-2. 조건쌍 선별 (KVM, `config-perf`, [5]의 벤치 하네스 사용)

| 변수 | 수준 |
|---|---|
| 조건쌍 | grow 5 × shrink 3 = 15 (번호는 §1-3) (+ 고정 64 KiB, 고정 1 MiB 기준선) |
| 범위 | `min-slots = 16`, `max-slots = 256`으로 고정. 기본값은 baseline 후 결정 (#8) |
| 워크로드 | [5]의 W1–W6. pipesim의 A·D는 W3-A, W3-D로 유지 (#14) |
| 반복 | 쌍 × 워크로드마다 10회, 중앙값 |

**지표** (README §0과 동일)
1. 1 MiB 대비 처리량 비율 (주 지표의 조건: X% 이상)
2. 시간 평균 예약 슬롯 수, 최대 예약 슬롯 수
3. resize 횟수 (진동 여부, `grow_count`·`shrink_count`), 점유 때문에 막힌 shrink 횟수 (`ebusy_count`)

**선별 규칙**: 1번에서 X%를 만족하는 쌍 중 2번이 가장 작은 쌍. X를 정하기 전이라면 1번과 2번의 Pareto front를 보고한다.

### 5-3. 민감도
상위 2–3쌍에 대해 window 50/100/200 ms, params ±50%를 바꿔 보고, 결과가 안정적인지 확인한다.

### 결과물
`tools/adapt/bench/results/policy-*.csv`와 요약 표 (쌍별 처리량 비율 / 평균 예약 / resize 횟수).

---

## 6. 완료 기준

- [x] 오실레이터를 [3]·[4]가 selftest 빌드로 테스트에 쓰고 있음 (PR #7)
- [ ] 15쌍 전부 sysctl로 선택 가능, `run_qemu_test.sh` 통과 (PR #12에서 확인, merge 대기)
- [ ] off → on 뒤 첫 판단이 `keep`인지 guest 테스트로 확인 (#12·#13 merge 후, #9)
- [ ] 5-2 결과표와 선정한 쌍, 그 근거를 보고

---

## 7. 주의 사항

- 커널에는 **부동소수점이 없다**. 비율은 정수로 계산한다 (예: `full_wait_ns * 100 / (elapsed_ms * 1000000)` → 퍼센트).
- 비율 비교는 나눗셈 대신 곱셈으로 한다 (`ns >= permille * elapsed_ms * 1000`). 64비트 나눗셈이 꼭 필요하면 `div64_u64()`를 쓰고, window가 지났을 때만 수행한다 (hot path 아님).
- jiffies를 비교할 때는 `time_after()`를 쓴다 (wrap 대비).
- decide 안에서 `p->bufs`를 만지거나, sleep하거나, 락을 잡지 않는다.
- grow와 shrink가 window마다 번갈아 나오는 진동이 보이면, 1차 대응은 "grow 후 N window 동안 shrink 금지"(cooldown, params 한 칸)로 한다.

## 8. 다른 담당과 합의할 것

| 상대 | 내용 | 상태 |
|---|---|---|
| [1] | G3·G4 시간 신호 | 정의 합의 (#3). [1] helper가 들어오면 [2]가 연결 |
| [1] | `snap` 분리, `debug` sysctl 등록 위치 | 합의, PR #12 (#3) |
| [1] | off → on 뒤 기준 시각 초기화 | 합의: tick이 `t_last_decide`를 0으로, [2]가 정책 상태 초기화 (#9, PR #13) |
| [1]·[5] | `debug=2` 출력 형식 | 합의 (#4). `trace_printk()` 비용은 [5]가 측정 중 |
| [3] | `resize_ns_total` 범위 | 합의: 자동, 실제 변경만 (#15) |
| [3]·[4] | 부분 shrink 처리, idle catch-up | 합의 (#8) |
| [4] | grow가 budget 때문에 불허되면 정책 상태(cooldown 등)를 어떻게 할지 | 미정. 지금은 G5만 요청이 반영되지 않으면 검증을 취소한다 |
| [4]·[5] | `min-slots` 기본값 | 실험은 16/256 고정, 기본값은 baseline 후 (#8) |
| [5] | 워크로드 목록과 결과 CSV 형식 | #14에서 진행 중. W3-A·W3-D 유지에 동의 |
| 팀 | README §4의 `pa_cond_fn` 타입을 지울지 | 미정 (§3) |

## 9. 2차 실험 — 전체 측정 전에 남은 일 (12/01)

계획 전체는 [`PLAN.md`](../PLAN.md) 단계 1·2.

| 할 일 | 끝난 기준 | 링크 |
|---|---|---|
| [1] 시간 신호 PR 안의 연결 커밋 리뷰 (`pa_decide()`·`pa_snap_take()`) | #3에서 정한 다섯 가지(첫 window에서도 snap, ns 단위 64비트 보정, 활성 구간 상한, `writers_waiting > 0`이면 보정 없음, pipesim)를 확인하고 approve | [#3](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/3) |
| G5 되돌리기 수정 | PR #25 merge. 단계 2 (d): W6 tar\|gzip에서 되돌림이 일어나거나, 일어나지 않는 이유를 설명 | [PR #25](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/25), [#14](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/14) |
| pipesim README의 "커널에서는 0" 문장 | 시간 신호 PR이 merge된 뒤 고침 | [#3](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/3) |

미룸: G5 gain 10‰(+1%) 변형은 본측정(기본값 +3%)으로 조건쌍을 좁힌 뒤에 잰다 (PLAN.md §3, [#23](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/23)).
