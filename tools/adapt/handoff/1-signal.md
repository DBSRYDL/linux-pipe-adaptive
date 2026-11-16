# Handoff 1 — 신호 수집 (+ stub)

| 항목 | 내용 |
|---|---|
| 담당 | 손의권 |
| 브랜치 | stub → `main` 직접 PR / 이후 `feat/signal` |
| 마감 | **stub: 11/18(수)**, 신호 수집 구현: 팀 합의 |
| 앞 단계 | 없음 (커널 이벤트가 입력) |
| 뒤 단계 | [2] 결정 정책 (최성욱) |

```
pipe_write / pipe_read ──▶ [1 신호 수집] ──stats──▶ [2 정책] ─▶ [4 제약] ─▶ [3 resize]
                              ▲ 여기
```

---

## 1. 해야 할 일

### A. stub 커밋 (11/18까지, 다른 사람 전원이 이걸 기다림)

모든 함수가 **아무 일도 하지 않지만 컴파일·부팅되는** 뼈대를 `main`에 올린다.

- [ ] `include/linux/pipe_adapt.h` — README §4 인터페이스 전체 (enum, 구조체, 함수 선언)
- [ ] `fs/pipe_adapt.c`
  - `pipe_adapt_init()`: `memset(&p->adapt, 0, ...)`
  - `pipe_adapt_record()`: 빈 함수
  - `pipe_adapt_tick()`: `if (!sysctl_pipe_adaptive || p->adapt.user_set) return;` 후 decide → allowed → resize 호출 골격
  - `pipe_adapt_decide()`: `return p->buffers;` (변경 없음)
  - `pipe_adapt_allowed()`: `return true;`
  - `pipe_adapt_resize_locked()`: `return 0;`
  - sysctl `fs.pipe-adaptive` (기본 0) — `register_sysctl("fs", table)`을 `fs_initcall`에서
  - debugfs 디렉터리 `/sys/kernel/debug/pipe_adapt/` 와 카운터 파일 (README §7, 전부 0)
- [ ] `include/linux/pipe_fs_i.h` — `struct pipe_inode_info` 끝에 `struct pipe_adapt_state adapt;`
- [ ] `fs/Makefile` — `obj-y += pipe_adapt.o`
- [ ] `fs/pipe.c` hook (아래 §2 위치표의 호출만, 내용은 빈 함수)
- [ ] 빌드 → QEMU 수동 부팅 → `ls /proc/sys/fs/pipe-adaptive`, `ls /sys/kernel/debug/pipe_adapt/` 확인 → 로그 첨부해 PR

### B. 신호 수집 구현 (`feat/signal`)

- [ ] `pipe_adapt_record()`에서 이벤트별로 stats 갱신 (§4 표)
- [ ] full/empty 대기 시간 측정 (`ktime_get_ns()`를 `pipe_wait()` 전후)
- [ ] `occ_max`: write 루프에서 버퍼를 하나 채울 때마다 갱신
- [ ] `last_full`, `last_active` 갱신 (jiffies)
- [ ] (권장) off일 때 비용 0: `DEFINE_STATIC_KEY_FALSE(pipe_adapt_key)`, sysctl handler에서 `static_branch_enable/disable`
- [ ] (권장) 검증용 덤프: sysctl `fs.pipe-adaptive-debug=1`이면 pipe 해제 시 stats를 `pr_info`로 1줄 출력 → §5 실험과 [2]의 시뮬레이션 입력에 사용

---

## 2. 수정할 파일과 hook 위치 (5.4.214 기준 줄 번호)

| 파일 | 위치 | 넣을 것 |
|---|---|---|
| `include/linux/pipe_adapt.h` | 신규 | 인터페이스 |
| `include/linux/pipe_fs_i.h` | `struct pipe_inode_info` 끝 | `struct pipe_adapt_state adapt;` |
| `fs/pipe_adapt.c` | 신규 | `record()`, `init()`, sysctl·debugfs 등록, `tick()` 골격 |
| `fs/Makefile` | | `obj-y += pipe_adapt.o` |
| `fs/pipe.c` `pipe_write` | L496–500 `O_NONBLOCK` 분기 안 | `record(PA_EV_EAGAIN, 0)` — 압력만, grow 안 함 |
| `fs/pipe.c` `pipe_write` | L488 `pipe->nrbufs = ++bufs;` 직후 | `occ_max` 갱신 |
| `fs/pipe.c` `pipe_write` | L511–513 `pipe_wait(pipe)` 전후 | `last_full = jiffies`, 시간 측정 → `record(PA_EV_FULL_WAIT, ns)` |
| `fs/pipe.c` `pipe_write` | L515 `out:` 뒤, L516 `__pipe_unlock` **직전** | `if (ret > 0) record(PA_EV_WRITE, ret);` → `pipe_adapt_tick(pipe);` |
| `fs/pipe.c` `pipe_read` | L374 `pipe_wait(pipe)` 전후 | 시간 측정 → `record(PA_EV_EMPTY_WAIT, ns)` |
| `fs/pipe.c` `pipe_read` | L376 `__pipe_unlock` **직전** | `if (ret > 0) record(PA_EV_READ, ret);` → `pipe_adapt_tick(pipe);` |
| `fs/pipe.c` `alloc_pipe_info` | L666~, `pipe->bufs` 할당 성공 후 | `pipe_adapt_init(pipe);` |

- `pipe_write`의 `goto out` 경로(-EPIPE 등)도 전부 `out:`을 지나므로 hook 하나로 커버된다.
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
| `PA_EV_EAGAIN` | 0 | `O_NONBLOCK` writer가 full을 만남 |

**호출 조건**: 항상 `pipe->mutex` 보유 상태. 그래서 stats 갱신에 atomic이 필요 없다.

---

## 4. 다음 단계로 넘기는 정보 (출력)

`p->adapt.st` (`struct pipe_adapt_stats`). [2]는 이것만 읽는다.

| 필드 | 단위 | 의미 | 누적/구간 |
|---|---|---|---|
| `bytes_in` / `bytes_out` | byte | 총 쓴/읽은 양 | 누적 |
| `full_waits` / `full_wait_ns` | 회 / ns | writer 대기 | 누적 |
| `empty_waits` / `empty_wait_ns` | 회 / ns | reader 대기 | 누적 |
| `eagain` | 회 | nonblock writer 압력 | 누적 |
| `occ_max` | slot | 이번 window 최대 점유 | **구간** (예외: tick이 decide 후 0으로 리셋) |
| `last_full` | jiffies | 마지막 full 대기 진입 | 시각 |
| `last_active` | jiffies | 마지막 read/write | 시각 |

**계약**
- 누적 필드는 절대 리셋하지 않는다. 구간 값은 [2]가 `snap`과의 차이로 계산한다.
- `occ_max`만 예외로, 누적 최대값은 판단에 쓸모가 없어서 window마다 리셋한다. 리셋은 `tick()`이 decide 직후에 한다.
- 필드를 **추가**하는 건 자유. 의미를 바꾸거나 삭제하려면 [2]와 합의.
- [2]가 기존 신호로 계산할 수 없는 조건을 원하면 → 이벤트 1개 + hook 1줄 추가는 [1]이 한다.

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

### 5-2. 오버헤드 (KVM, `config-perf`)

| 조건 | 측정 |
|---|---|
| vanilla 5.4.214 | 기준 |
| hook 있음, `pipe-adaptive=0` | off일 때 비용 (static key 쓰면 ≈0이어야 함) |
| hook 있음, `pipe-adaptive=1`, decide = no-op | 수집 자체 비용 |

- 워크로드: 1-byte ping-pong 왕복 시간, 64 KiB 블록 스트리밍 처리량. 10회 반복 후 중앙값.
- 목표치는 결과를 보고 팀이 정한다. 보고서에는 "%p 저하"로 적는다.

### 5-3. (선택) [2]용 실측 trace

[5]의 워크로드를 debug 덤프 상태로 돌려 CSV로 정리 → [2]의 Python 시뮬레이션 입력으로 넘긴다.

---

## 6. 완료 기준

- [ ] stub이 `main`에 merge됨. 빌드 OK, 부팅 OK, sysctl·debugfs 파일이 보임
- [ ] 5-1 표 4개 시나리오가 기대대로 나옴
- [ ] 5-2 결과 표를 PR에 첨부
- [ ] `run_qemu_test.sh` 통과 (adaptive off/on), lockdep·KASAN 경고 없음

---

## 7. 주의 사항

- hook 안에서 **sleep 금지, 메모리 할당 금지**. 카운터 덧셈만.
- 1차에서 제외: `fs/splice.c`의 splice/vmsplice/tee 경로는 수집하지 않는다. 그래서 splice 위주 워크로드는 신호가 비어 보인다. 평가 때 이 점을 명시한다.
- reader 쪽 `O_NONBLOCK` EAGAIN(L361)은 1차에서 기록하지 않는다. 필요하면 `PA_EV_EMPTY_EAGAIN`을 추가한다.
- 대소문자를 구분하지 않는 macOS에서는 커널 트리가 깨진다(netfilter 헤더 충돌). 빌드·commit은 Linux에서.

## 8. 다른 담당과 합의할 것

- [2]: 리셋되는 `occ_max` 외에 구간 필드가 더 필요한지
- [3]: `pipe_adapt_init()` 안에서 debugfs `total_slots`를 갱신하는 코드를 [3]이 넣는다 (계정 담당)
- [5]: debug 덤프 출력 형식(CSV 컬럼 순서)
