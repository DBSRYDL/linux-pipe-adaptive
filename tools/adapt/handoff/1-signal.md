# Handoff 1 — 신호 수집 (+ stub)

| 항목 | 내용 |
|---|---|
| 담당 | 손의권 |
| 브랜치 | stub → PR #7(`feat/pipe-constraints`)에 포함되어 `main` 반영 / 구현 `feat/signal-impl` |
| 마감 | stub: 11/18(수) — 완료, 신호 수집 구현: 팀 합의 |
| 앞 단계 | 없음 (커널 이벤트가 입력) |
| 뒤 단계 | [2] 결정 정책 (최성욱) |

```
pipe_write / pipe_read ──▶ [1 신호 수집] ──stats──▶ [2 정책] ─▶ [4 제약] ─▶ [3 resize]
                              ▲ 여기
```

---

## 1. 해야 할 일

### A. stub 커밋

모든 함수가 **아무 일도 하지 않지만 컴파일·부팅되는** 뼈대를 `main`에 올린다.

> **상태 (2026-11-23)**: 아래 전부 완료. stub 커밋(`c50453a`)은 원저자 정보를 유지한 채 PR #7(C안 통합, 김대준)에 포함되어 있어 별도 stub PR은 열지 않는다. 부팅 확인은 PR #7의 공용 runner(`tools/adapt/run_qemu_test.sh`)로 한다. stub 결정 사항은 #5.

- [x] `include/linux/pipe_adapt.h` — README §4 인터페이스 전체 (enum, 구조체, 함수 선언)
- [x] `fs/pipe_adapt.c`
  - `pipe_adapt_init()`: `memset(&p->adapt, 0, ...)`
  - `pipe_adapt_record()`: 빈 함수
  - `pipe_adapt_tick()`: decide → allowed → resize 호출 골격
  - `pipe_adapt_decide()`: `return p->buffers;` (변경 없음)
  - `pipe_adapt_allowed()` / `pipe_adapt_resize_locked()`: stub (PR #7에서 [4] C안 구현으로 대체)
  - sysctl `fs.pipe-adaptive` (기본 0) — `register_sysctl("fs", table)`을 `fs_initcall`에서 (PR #7에서 단일 테이블로 통합)
  - debugfs 디렉터리 `/sys/kernel/debug/pipe_adapt/` 와 카운터 파일 (README §7)
- [x] `include/linux/pipe_fs_i.h` — `struct pipe_inode_info` 끝에 `struct pipe_adapt_state adapt;` (+ `#include <linux/pipe_adapt.h>` 1줄, #5 결정 4)
- [x] `fs/Makefile` — `obj-y += pipe_adapt.o`
- [x] `fs/pipe.c` hook (아래 §2 위치표의 호출만, 내용은 빈 함수)
- [x] 빌드 → QEMU 부팅 → sysctl·debugfs 파일 확인

### B. 신호 수집 구현 (`feat/signal-impl`)

> **상태 (2026-11-23)**: 구현 완료, PR 미개설. PR #7 merge 후 `main` 기준으로 rebase해서 PR을 연다 (`fs/pipe_adapt.c`·`pipe_adapt.h` 충돌 예상).

- [x] `pipe_adapt_record()`에서 이벤트별로 stats 갱신 (§4 표)
- [x] full/empty 대기 시간 측정 — `ktime_get_ns()`는 `pipe_adapt_wait_begin/end()` 안에서만 (`pipe_wait()` 전후)
- [x] `occ_max` — 계획(write 루프에서 매번 갱신)과 달리 **write 끝·full 대기 시작·EAGAIN**에서 갱신. 한 write 호출 안에서 `nrbufs`는 락을 쥔 동안 증가만 하므로 이 지점들의 값이 정확한 최대값이고, 복사 루프(L488)에 hook이 필요 없다
- [x] `last_full`, `last_active` 갱신 (jiffies)
- [x] experimental 필드 12개 (#3), 전역 합계 debugfs `signal/` (per-cpu)
- [x] **off일 때 비용 0 (#1, #9)** — `record`, `wait_begin/end`, `tick` 모두 static key inline wrapper. key는 `pipe_adapt_sysctl()`이 `enabled` 변경 시 전환한다 (§4-1). tick 안의 `READ_ONCE` fast path([4], PR #7)는 그대로 둔다.
- [ ] 검증용 덤프 — `fs.pipe-adaptive-debug`, 컬럼 표, `pipe_adapt_release()`는 구현됨. `free_pipe_info()` hook 연결 완료 (#2). #4 합의에 따라 `user_set` 컬럼 추가(v2). `fs.pipe-adaptive-debug`(0–2)는 PR #12([2])가 공용 테이블에 등록했으므로 [1]은 `config.debug >= 1`일 때 dump만 한다 (§4-2).
- [x] **G3·G4 시간 신호 `empty_ns`, `below_half_ns` (#3 합의)** — `ktime_get_ns()`를 상태 전환 시에만 읽음. 측정 지점은 read/write 끝과 `wait_begin()`(자기 시각을 재사용), resize 시 `note_resize()`에서 새 크기 기준으로 다시 판정. [2]용 helper `pipe_adapt_time_signals()`(열린 구간까지 더한 누적값 + 공백 중 상태, 상태를 바꾸지 않음). 공백 중 상태는 이전 tick이 끝난 시점의 상태(`gap_state`)다. tick의 모든 return 경로에서, resize가 있으면 그 뒤에 저장한다. 판단 시점의 상태를 주지 않는 이유는 공백을 끝낸 read/write가 상태를 닫거나 열 수 있기 때문이다 (PR #27 리뷰). 공백 중 `F_SETPIPE_SZ`·splice가 상태를 바꾸는 경우는 반영하지 않는다. off→on 전에 열린 구간은 버림(`ts_on`, #9와 같은 기준). dump v3, debugfs `signal/empty_ns`·`below_half_ns`
  - [ ] [2]의 연결(`snap` 2개, `pa_decide()`에서 delta, idle 구간 빼기)은 #3에서 [2] 확인 뒤 별도 커밋
  - 후속: W4 ping-pong은 메시지마다 empty↔non-empty가 바뀌어 pipe당 메시지마다 `ktime_get_ns()`를 2번 더 읽는다. `wait_end()` 시각을 같은 락 구간의 read 끝에서 재사용하는 최적화는 2차 KVM hook 비용 결과(#23 B-4)를 본 뒤 검토
- `t_last_decide`·`last_active`는 `pipe_adapt_init()`에서 초기화하지 않는다. PR #12가 `t_last_decide == 0`을 "새 pipe의 첫 window" 표시로 쓴다 (PR #12 리뷰).
- [x] README 수정 ([1] 구현 PR에 포함) — §6 "`pipe_adapt.c` 밖에서 허용되는 수정" 표에 `fs/pipe.c` `free_pipe_info()` 해제 hook 줄 추가 (#2), §2 off 동작 문구 수정 (#1, §4-1)

---

## 2. 수정할 파일과 hook 위치 (5.4.214 기준 줄 번호)

| 파일 | 위치 | 넣을 것 |
|---|---|---|
| `include/linux/pipe_adapt.h` | 신규 | 인터페이스 |
| `include/linux/pipe_fs_i.h` | `struct pipe_inode_info` 끝 | `struct pipe_adapt_state adapt;` |
| `fs/pipe_adapt.c` | 신규 | `record()`, `init()`, sysctl·debugfs 등록, `tick()` 골격 |
| `fs/Makefile` | | `obj-y += pipe_adapt.o` |
| `fs/pipe.c` `pipe_write` | L433–434 merge 경로 (`buf->len += ret` 직전) | `record(PA_EV_MERGE, 0)` — experimental |
| `fs/pipe.c` `pipe_write` | L496–500 `O_NONBLOCK` 분기 안 | `record(ret ? PA_EV_NB_PARTIAL : PA_EV_EAGAIN, 0)` — 압력만, grow 안 함 (#5 결정 3) |
| `fs/pipe.c` `pipe_write` | L511–513 `waiting_writers++` 뒤 `pipe_wait(pipe)` 전후 | `t0 = pipe_adapt_wait_begin(pipe, PA_EV_FULL_WAIT)` / `pipe_adapt_wait_end(pipe, PA_EV_FULL_WAIT, t0)` — `last_full`, `occ_max`, `max_waiting_writers`, 대기 횟수·시간, `full_rewaits` |
| `fs/pipe.c` `pipe_write` | L515 `out:` 뒤, L516 `__pipe_unlock` **직전** | `if (ret > 0) record(PA_EV_WRITE, ret);` → `pipe_adapt_tick(pipe);` (`occ_max`, `occ_sum` 포함) |
| `fs/pipe.c` `pipe_read` | L360–362 `O_NONBLOCK` 분기 안 | `record(PA_EV_EMPTY_EAGAIN, 0)` — experimental |
| `fs/pipe.c` `pipe_read` | L374 `pipe_wait(pipe)` 전후 | `pipe_adapt_wait_begin/end(pipe, PA_EV_EMPTY_WAIT, …)` |
| `fs/pipe.c` `pipe_read` | L376 `__pipe_unlock` **직전** | `if (ret > 0) record(PA_EV_READ, ret);` → `pipe_adapt_tick(pipe);` |
| `fs/pipe.c` `alloc_pipe_info` | L694–700, `pipe->bufs` 할당 성공 후 | `pipe_adapt_init(pipe);` (`t_created` 기록) — **static key 밖, 항상 호출** |
| `fs/pipe.c` `free_pipe_info` | L711, `account_pipe_buffers()` **전** | `pipe_adapt_release(pipe);` — [1]은 debug dump만 (#2). **static key 밖, 항상 호출** |

- `pipe_write`의 `goto out` 경로(-EPIPE 등)도 전부 `out:`을 지나므로 hook 하나로 커버된다.
- L488(`pipe->nrbufs = ++bufs;`)에는 hook을 두지 않는다. `occ_max`는 write 끝과 full 대기 시작에서 정확히 잡힌다 (§1B).
- `fs/pipe.c`가 부르는 `pipe_adapt_record/wait_begin/wait_end/tick`은 static key 하나를 보는 inline wrapper다 (README §4, §4-1).
- `pipe_wait()`는 내부에서 mutex를 풀었다 다시 잡는다. 대기 시간 측정은 이 함수 **바깥**에서.

---

## 3. 이전 단계에서 받는 정보 (입력)

앞 모듈이 없다. 입력은 **커널 이벤트** 하나뿐이고, 형태를 아래로 고정한다.

```c
void pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev, u64 val);
```

| 이벤트 | val | 발생 시점 |
|---|---|---|
| `PA_EV_WRITE` | 쓴 바이트 | write 호출 종료 |
| `PA_EV_READ` | 읽은 바이트 | read 호출 종료 |
| `PA_EV_FULL_WAIT` | 대기 ns | writer가 full로 잠들었다 깸 |
| `PA_EV_EMPTY_WAIT` | 대기 ns | reader가 empty로 잠들었다 깸 |
| `PA_EV_EAGAIN` | 0 | `O_NONBLOCK` writer가 full을 만나 **한 바이트도 못 씀** |
| `PA_EV_NB_PARTIAL` | 0 | `O_NONBLOCK` writer가 일부 쓴 뒤 full을 만남 (#5 결정 3) |
| `PA_EV_EMPTY_EAGAIN` | 0 | `O_NONBLOCK` reader가 empty를 만남 (experimental) |
| `PA_EV_MERGE` | 0 | 작은 write가 마지막 슬롯에 병합됨 (experimental) |

대기 이벤트는 `record()`를 직접 부르지 않고 `pipe_adapt_wait_begin()`/`pipe_adapt_wait_end()`로 감싼다. `wait_end()`가 경과 ns로 `record(PA_EV_*_WAIT, ns)`를 호출한다. **대기 1회 = `pipe_wait()` 호출 1회** (#5 결정 1).

**호출 조건**: read/write 경로 hook(`record`, `wait_begin/end`, `tick`)은 항상 `pipe->mutex` 보유 상태. 그래서 stats 갱신에 atomic이 필요 없다.
단, `pipe_adapt_release()`는 `free_pipe_info()`에서 **mutex 없이** 호출된다. 마지막 참조라 다른 접근이 없으므로 stats를 락 없이 읽는다. `lockdep_assert_held()`를 넣지 않는다 (#2).

---

## 4. 다음 단계로 넘기는 정보 (출력)

`p->adapt.st` (`struct pipe_adapt_stats`). [2]는 이것만 읽는다.

| 필드 | 단위 | 의미 | 누적/구간 |
|---|---|---|---|
| `bytes_in` / `bytes_out` | byte | 총 쓴/읽은 양 | 누적 |
| `full_waits` / `full_wait_ns` | 회 / ns | writer 대기 | 누적 |
| `empty_waits` / `empty_wait_ns` | 회 / ns | reader 대기 | 누적 |
| `eagain` | 회 | nonblock writer 압력 | 누적 |
| `occ_max` | slot | 이번 window 최대 점유 (write 끝·full 대기 시작·EAGAIN 시점의 `nrbufs`) | **구간** (예외: `tick()`이 window를 판단할 때마다 0으로 리셋, resize 시 새 크기로 clamp) |
| experimental 12개 (#3) | | `nb_partial`, `empty_eagain`, `write_calls`, `read_calls`, `full_rewaits`, `occ_sum`, `occ_samples`, `merges`, `max_waiting_writers`, `resizes`, `occ_max_life`, `t_created` | 단위·기록 위치·누적/구간은 `include/linux/pipe_adapt.h` kerneldoc |
| `last_full` | jiffies | 마지막 full 대기 진입 | 시각 |
| `last_active` | jiffies | 마지막 read/write | 시각 |
| `empty_ns` / `below_half_ns` | ns | pipe가 비어 있던 시간 / 점유가 절반 미만(`nrbufs * 2 < buffers`, slot 기준)이던 시간. G3·G4용 (#3). 열린 구간은 `pipe_adapt_time_signals()`로 더해서 읽는다 | 누적 |

**계약**
- 누적 필드는 절대 리셋하지 않는다. 구간 값은 [2]가 `snap`과의 차이로 계산한다.
- `occ_max`만 예외로, 누적 최대값은 판단에 쓸모가 없어서 window마다 리셋한다. window 경과 확인과 리셋은 `tick()`이 한다 (PR #7·#12). window가 안 지났으면 tick은 decide를 부르지 않고 리셋도 하지 않는다.
- `t_last_decide`와 `snap`은 [2] 소유다. [1]은 초기화를 포함해 건드리지 않는다 (`t_last_decide == 0`은 [2]의 "첫 window" 표시).
- 필드를 **추가**하는 건 자유. 의미를 바꾸거나 삭제하려면 [2]와 합의.
- [2]가 기존 신호로 계산할 수 없는 조건을 원하면 → 이벤트 1개 + hook 1줄 추가는 [1]이 한다.
- `snap`은 PR #12에서 `struct pipe_adapt_snap`(delta가 필요한 누적 핵심 필드 7개)으로 분리됐다 (#3). `st`에 필드를 추가해도 delta가 필요한 필드가 아니면 `snap`은 커지지 않는다. G3·G4 시간 신호 2개는 [2]가 `snap`에 추가한다.

### 4-1. `fs.pipe-adaptive=0`일 때 동작 (#1 결정, 구현 #9)

| 대상 | off(`=0`)일 때 | 이유 |
|---|---|---|
| read/write 경로 hook: `record`, `wait_begin/end`, `tick` | **전부 건너뜀** (static key, `ktime_get_ns()` 포함) | 고정 64 KiB baseline을 `=0`으로 재므로, hook 비용이 baseline에 섞이면 안 된다. vanilla vs stub 차이 ≈ 0이 목표 |
| `pipe_adapt_init()` | 항상 호출 | `t_created` 등 초기값. off에서 만든 pipe도 나중에 on에서 쓰일 수 있다 |
| `pipe_adapt_release()` | 항상 호출 (dump는 `debug=1`일 때만) | 해제 시점 처리를 on/off와 무관하게 대칭으로 |
| `total_slots` / `peak_total_slots` | **항상 갱신** ([3] 소유, [3] 코드) | 예약 용량 baseline을 off에서 재야 하고, init/free 비대칭으로 값이 틀어지는 것을 막는다 (#1, #2) |

- **static key 전환**: `DEFINE_STATIC_KEY_FALSE(pipe_adapt_key)`는 `pipe_adapt.c`에 둔다. `enabled`가 바뀔 때 [4]의 `pipe_adapt_sysctl()`에서 `static_branch_enable/disable`을 부른다. sleep할 수 있으므로 `spin_lock(&pipe_adapt_config_lock)` 구간 **밖**, `pipe_adapt_sysctl_mutex` 구간 안에서 부른다 (#9에서 [4] 동의). 새 config를 게시한 뒤 전환하며, hook 안의 `config.enabled` 재확인은 유지한다.
- **on 전환 시점**: off 동안 stats는 멈춰 있다가 on이 되면 **초기화 없이 그 값에서 이어서** 쌓인다. [2]는 delta만 쓰므로 문제없다.
  - 기준 시각: off 전에 판단한 적이 있는 pipe는 `t_last_decide`가 off 이전 값으로 남는다. 그대로 두면 off 기간 전체가 `idle_windows`로 잡혀 idle catch-up이 잘못 shrink한다. 그래서 sysctl이 0→1 시각(`pa_enabled_at`)을 기록하고, tick이 그보다 이른 `t_last_decide`를 0("첫 window")으로 되돌린다. [2]는 첫 window에서 snap을 새로 잡고 keep을 반환한다 (#9).
- **대기 도중 전환**: `wait_begin()`이 수집 중이 아니어서 0을 반환한 대기는 `wait_end()`가 무시한다 (그 1회는 빠진다).
- **debug dump**: off에서는 stats가 비어 있으므로 dump 실험은 항상 `fs.pipe-adaptive=1`로 한다 (§5-1과 같음).
- README §2 문구는 [1] 구현 PR에서 "off이면 read/write 경로의 모든 hook([1] 수집 포함)을 건너뛴다. 단, `total_slots` 계열 카운터는 off에서도 갱신한다"로 고쳤다.

### 4-2. debug 출력 형식 (#4 합의)

`fs.pipe-adaptive-debug` (0/1/2, 기본 0)는 PR #12([2])가 공용 테이블과 `struct pipe_adapt_config.debug`로 등록했다 (값 검증 ≤ 2 포함). #4에서는 [1]이 별도 항목으로 등록하기로 했으나, 중복을 피하려고 PR #12 구현을 그대로 쓴다 (PR #12 리뷰). [1]은 `config.debug >= 1`일 때만 dump한다.

| | debug=1 (해제 시 dump) | debug=2 (window 판단 trace) |
|---|---|---|
| 담당 | [1] (`pipe_adapt_release()`) | [2] (`pipe_adapt_tick()` 안) |
| 출력 | `pr_info` → dmesg | `trace_printk` → ftrace 링버퍼 |
| 접두어 | `pipe_adapt_dump:` | `pipe_adapt_win:` |
| 시점 | pipe 해제 시 1줄 | tick이 window를 판단할 때마다 1줄 |
| 컬럼 | 아래 v2 | `v, pipe_id, t_ms, elapsed_ms, cur_slots, nrbufs, target, new_slots, result` + delta 필드 (handoff 2 §3 `struct pa_delta` 순서) |

**해제 dump 컬럼 (debug ≥ 1)**
- 컬럼은 `fs/pipe_adapt.c`의 `pa_dump_cols[]` 표 **한 곳**에서만 정의한다. dump 줄과 debugfs `dump_columns`(CSV 헤더)가 모두 이 표에서 생성된다.
- 컬럼을 바꾸면 `PA_DUMP_VERSION`을 올린다 (debugfs `dump_version`, dump 첫 컬럼 `v`).
- **v3**: 메타 `v,pipe_id,life_ms,buffers,user_set` → README §4 핵심 필드(구조체 순서) → #3 experimental 필드(#3 표 순서) → 시간 신호 `empty_ns,below_half_ns`(해제 시점까지 열린 구간을 닫은 값). `user_set`은 `F_SETPIPE_SZ`로 크기를 정한 pipe를 분석에서 걸러내기 위한 것이다 ([5]).
- v2 → v3: 끝에 `empty_ns`, `below_half_ns` 두 컬럼만 추가했다. `tools/`에 dump를 읽는 코드는 없다.

`last_full`, `last_active`, `t_created`는 pipe 해제 시점 기준 경과 ms다. 기록이 없는 `last_full`과 `last_active`는 `-1`이다.

**debug=2 참고** ([2] 구현, 컬럼 정의는 handoff 2)
- `t_ms`는 `ktime_get_ns()`(CLOCK_MONOTONIC) 기준이다. [5]의 측정과 같은 시간축이다.
- `result`는 반환값이 아니라 allowed 결과와 `cur_slots`·`new_slots`·`target` 비교로 정한다 (denied / 변경 없음 / grow / shrink / 부분 shrink). PR #7의 `pipe_adapt_resize_locked()`는 성공과 보류 모두 0을 반환하기 때문이다.
- adaptive=0이면 tick이 돌지 않으므로 window trace도 없다 (§4-1).

**수집**
- debug=1: `dmesg | grep pipe_adapt_dump: | cut -d' ' -f2-`. pipe가 많으면(W5) printk 버퍼가 넘칠 수 있으니 `CONFIG_LOG_BUF_SHIFT`를 키우거나 `dmesg -w`로 계속 수집한다.
- debug=2 window trace: `/sys/kernel/debug/tracing/trace_pipe`(또는 `trace`)에서 읽는다. 링버퍼는 가득 차면 오래된 줄을 덮어쓰므로, 긴 실험은 `trace_pipe`로 계속 읽거나 `buffer_size_kb`를 키운다.
- `pipe_id`는 두 출력 모두 같은 `%p` 해시라 같은 실행 안에서 이어 붙일 수 있다.
- dump·trace를 켠 실행의 성능 숫자는 쓰지 않는다 ([5]).
- `trace_printk()`가 들어가면 부팅 시 "trace_printk() being used" NOTICE가 뜬다. 기능 문제는 없고, 최종 정리 때 [2]가 tracepoint 전환을 검토한다.

---

## 5. 실험·검증

신호 수집은 "정답이 알려진 워크로드에서 신호가 예상대로 나오는가"와 "얼마나 느려지는가" 두 가지를 확인한다.

### 5-1. 정확성 (QEMU, `config-test`)

`fs.pipe-adaptive=1`, `fs.pipe-adaptive-debug=1`로 두고 해제 시 덤프를 확인.

| 워크로드 | 기대 신호 |
|---|---|
| 빠른 writer + 느린 reader (reader가 read마다 1 ms sleep) | `full_waits`↑, `empty_waits`≈0, `occ_max` = 현재 슬롯 수 |
| 느린 writer + 빠른 reader | `empty_waits`↑, `full_waits`≈0, `occ_max` 작음 |
| `O_NONBLOCK` writer가 full pipe에 계속 write | `eagain`↑, `full_waits`=0 |
| 1 MiB 전송 후 종료 | `bytes_in` = `bytes_out` = 1048576 |
| `fs.pipe-adaptive=0`에서 같은 워크로드 | stats 전부 0 (§4-1) |

### 5-2. 오버헤드 (KVM, `config-perf`)

| 조건 | 측정 |
|---|---|
| vanilla 5.4.214 | 기준 |
| hook 있음, `pipe-adaptive=0` | off일 때 비용 — static key로 **vanilla와 차이 ≈ 0이어야 함** (#1) |
| hook 있음, `pipe-adaptive=1`, decide = no-op | 수집 자체 비용 |

- 워크로드: 1-byte ping-pong 왕복 시간, 64 KiB 블록 스트리밍 처리량. 10회 반복 후 중앙값.
- 목표치는 결과를 보고 팀이 정한다. 보고서에는 "%p 저하"로 적는다.
- debug dump를 켠 실행의 성능 숫자는 쓰지 않는다 (#4, [5]).

### 5-3. (선택) [2]용 실측 trace

[5]의 워크로드를 debug 덤프 상태로 돌려 CSV로 정리 → [2]의 Python 시뮬레이션 입력으로 넘긴다.

---

## 6. 완료 기준

- [ ] stub이 `main`에 merge됨 (PR #7). 빌드 OK, 부팅 OK, sysctl·debugfs 파일이 보임
- [ ] 5-1 표 시나리오가 기대대로 나옴
- [ ] 5-2 결과 표를 PR에 첨부 (off 조건 ≈ 0 확인 포함)
- [ ] `run_qemu_test.sh` 통과 (adaptive off/on), lockdep·KASAN 경고 없음

---

## 7. 주의 사항

- hook 안에서 **sleep 금지, 메모리 할당 금지**. 카운터 덧셈만.
- 1차에서 제외: `fs/splice.c`의 splice/vmsplice/tee 경로는 수집하지 않는다. 그래서 splice 위주 워크로드는 신호가 비어 보인다. 평가 때 이 점을 명시한다. (`total_slots`에는 splice 내부 pipe도 포함된다, #5 결정 5)
- `splice_direct_to_actor()`의 내부 pipe도 같은 해제 경로를 지나므로 debug dump가 1줄씩 나오지만 stats는 전부 0이다. 분석 때 걸러낸다 ([5]).
- reader 쪽 `O_NONBLOCK` EAGAIN(L361)은 experimental `empty_eagain`으로 기록한다 (`PA_EV_EMPTY_EAGAIN`, #3). 정책 판단에 쓰지 않으면 정리 대상.
- 대소문자를 구분하지 않는 macOS에서는 커널 트리가 깨진다(netfilter 헤더 충돌). 빌드·commit은 Linux에서.

## 8. 다른 담당과 합의할 것

- [2]: G3·G4 시간 신호 → #3에 [1] 제안 (`empty_ns`, `below_half_ns`, PR #12 `struct pa_delta`와 같은 이름). idle window 동안의 시간은 [2]가 `empty_gap`/`below_half_gap`(이전 tick이 끝난 시점의 상태, PR #27 리뷰에서 `*_now`를 바꿈)으로 판단해 delta에서 뺀다 (`elapsed_ms`가 활성 구간만이므로)
- [3]: `total_slots`는 [3] 소유, [3] 코드에서 생성·resize·해제 때 off에서도 갱신 (#1, #2). [1]의 `pipe_adapt_init()`/`pipe_adapt_release()`/`pipe_adapt_note_resize()` 안에서는 하지 않는다 (#5 결정 6)
- [4]: `pipe_adapt_sysctl()`에서 static key 전환 — #9 합의, [1] 구현 PR에서 반영
- [5]: debug 덤프 출력 형식 → #4 합의 완료 (§4-2). bpftrace 호출 단위 trace는 [5]가 [2]의 시뮬레이터 입력용으로 따로 제공

## 9. 2차 실험 — 전체 측정 전에 남은 일 (12/01)

계획 전체는 [`PLAN.md`](../PLAN.md) 단계 1·2·4. [1]에 남은 것은 두 가지다.

| 할 일 | 끝난 기준 | 링크 |
|---|---|---|
| 시간 신호 PR merge (`feat/signal-time`: `empty_ns`·`below_half_ns`, [2] 연결은 별도 커밋으로 [2]가 리뷰) | `main`에 merge. 단계 2 (a): G3-S1·G4-S1이 W3-A·W2에서 `grow_count` ≥ 1. W3-A는 KVM에서 확인한다(TCG에서는 writer가 약 3.9 MiB/s라 pipe가 차지 않아 G3가 grow하지 않는다, PR #27) | [#3](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/3), PLAN.md 단계 1·2 |
| 16 / 16 hook 비용 설정의 동작 확인 (성능이 아니라 동작, TCG 가능) | 그 커널에서 `min-slots = max-slots = 16`일 때 새 pipe가 `F_SETPIPE_SZ` 없이 16 slot에서 시작하고, `decide_count`가 늘고, grow·shrink가 둘 다 0이며, 커널 SHA·min/max·window·params를 함께 적은 결과를 #23에 올림 | [#23](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/23) B-4, PLAN.md 단계 4 |
