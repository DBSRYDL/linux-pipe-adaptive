# Adaptive Pipe Sizing (Linux 5.4.214)

Linux pipe 버퍼 크기를 워크로드에 따라 **커널이 자동으로 grow/shrink** 하도록 만드는 연구 프로젝트.

- **저장소**: https://github.com/DBSRYDL/linux-pipe-adaptive
- **기준 커널**: Linux **5.4.214** (stable). `main`의 첫 커밋 = vanilla 5.4.214.
- **비교 대상**: 고정 64 KiB(기본값) · 고정 1 MiB · adaptive

---

## 0. 연구 목표와 평가 지표

**자원 절약 중심** (2026-11-11 결정)

| 구분 | 지표 |
|---|---|
| **주 지표** | 고정 1 MiB 대비 처리량 **X% 이상 유지**하면서, 예약 용량(평균·최대, per-UID 합계)을 얼마나 줄였는가 |
| 보조 지표 | 고정 64 KiB 대비 처리량 향상 |
| 부가 관측 | grow/shrink 횟수, EBUSY 거절 횟수, 정책 판단 오버헤드 |

> X는 baseline 측정 후 확정. 대용량 전송에서는 1 MiB가 64 KiB보다 크게 빠르므로 "64 KiB 대비 +N%" 단독으로는 주장하지 않는다.

---

## 1. 모듈 구성과 담당

| # | 모듈 | 담당 | 역할 | 브랜치 |
|---|---|---|---|---|
| 1 | 신호 수집 | 손의권 | pipe 이벤트를 누적 기록 (+ **stub 커밋**) | `feat/signal` |
| 2 | 결정 정책 | 최성욱 | stats → grow/shrink/유지 판단, 목표 슬롯 수 산출 | `feat/policy` |
| 3 | resize 실행 | 이윤교 | 락 보유 상태에서 ring 크기 변경, `user->pipe_bufs` 계정 갱신 | `feat/resize` |
| 4 | 제약 처리 | 김대준 | 목표 크기 허용 여부 판단 (+ **QEMU 테스트 스크립트·공용 .config**) | `feat/constraint` |
| 5 | 평가 장치 | 이윤교 | baseline·벤치마크·성능 측정 환경, debugfs 카운터 수집 | `feat/eval` |

### 착수 순서

1. **stub 커밋 → `main`** — 손의권, **~11/18(수)**
   - `include/linux/pipe_adapt.h`, 빈 함수만 있는 `fs/pipe_adapt.c`, `fs/Makefile` 1줄, `fs/pipe.c` hook, `pipe_fs_i.h` 필드 1줄, on/off sysctl, debugfs 디렉터리 생성
   - QEMU 테스트 스크립트가 아직 없으므로 **stub에 한해 "수동 QEMU 부팅 확인 로그" 첨부로 merge 허용** (예외는 이 커밋 1회)
2. **QEMU 테스트 스크립트·공용 .config** — 김대준. 이후 모든 merge는 이 스크립트 통과가 조건.
3. stub이 `main`에 들어간 뒤 각자 브랜치를 `main` 기준으로 rebase하고 시작.
   - 참고: `feat/resize`에 `pipe_resize_locked()` 초안이 있음 (컴파일 확인, 부팅 미확인) → stub merge 후 rebase.

---

## 2. 동작 흐름

```
pipe_write / pipe_read
   │  (대기 경로) pipe_wait() 전후로 full/empty 대기 횟수·시간 기록   ← [1]
   │
   ▼  함수 끝, __pipe_unlock() 직전 (pipe->mutex 보유)
[1] pipe_adapt_record(pipe, event, bytes)            누적 카운터 갱신만
   │
   ▼  adaptive on && !user_set && window(100ms) 경과 시에만
[2] target = pipe_adapt_decide(pipe, &state)         현재 슬롯 수 반환 = 변경 없음
   │                                                 (idle이었다면 밀린 만큼 한 번에 판단)
   ▼
[4] ok = pipe_adapt_allowed(pipe, target)            clamp된 크기로 사전 판단 (pipe/계정 불변)
   │
   ▼  ok && target != 현재 슬롯 수
[3] pipe_adapt_resize_locked(pipe, target)           clamp 재계산 + 원자적 예산 예약·최종 검사 + ring 변경
                                                     + grow 시 대기 writer wake-up
                                                     + 실패(EBUSY 등) 시 카운터만 증가
```

- 모든 hook은 **`pipe->mutex`를 이미 잡은 상태**에서 실행된다. 이 경로에서 pipe 락을 다시 잡지 않는다.
- `fs.pipe-adaptive=0`(기본값)이면 read/write 경로의 모든 hook([1] 수집 포함: `record`, `wait_begin/end`, `tick`)을 static key로 건너뛴다. 단, `total_slots` 계열 카운터는 off에서도 갱신한다 (#1, #9).
- window 판정: `time_after(jiffies, s->t_last_decide + window)`. 매 I/O마다 정책 전체를 돌리지 않는다.

---

## 3. 수집 신호 (stats 구조체)

결정 정책 시뮬레이션에서 성능이 가장 좋았던 조건(G2, G3)이 **reader 대기 신호**를 사용하므로 처음부터 포함한다.

| 신호 | 필드 | 기록 위치 |
|---|---|---|
| 쓴 바이트 | `bytes_in` | `pipe_write` 끝 |
| 읽은 바이트 | `bytes_out` | `pipe_read` 끝 |
| full 대기 횟수·시간 | `full_waits`, `full_wait_ns` | `pipe_write`의 `pipe_wait()` 전후 |
| empty 대기 횟수·시간 | `empty_waits`, `empty_wait_ns` | `pipe_read`의 `pipe_wait()` 전후 |
| EAGAIN 횟수 | `eagain` | `pipe_write`의 `O_NONBLOCK` 반환 경로 (압력만 기록) |
| 최대 점유 슬롯 | `occ_max` | write 후 `nrbufs` 비교. tick이 판단 뒤 현재 `nrbufs`로 리셋 (window 시작 점유 포함) |
| 마지막 full 시각 | `last_full` | full 대기 진입 시 (jiffies) |
| 마지막 활동 시각 | `last_active` | read/write 끝 (jiffies) — idle 판정용 |
| 비어 있던 시간 · 절반 미만이던 시간 | `empty_ns`, `below_half_ns` | read/write 끝, 대기 시작, resize에서 상태(`nrbufs == 0`, `nrbufs * 2 < buffers`)가 바뀔 때만 `ktime_get_ns()` (G3·G4용, #3) |

- 대기 시간은 `ktime_get_ns()`로 잰다. 대기 경로와, 시간 신호의 상태가 바뀔 때만 호출한다. 상태가 그대로인 read/write에서는 `nrbufs` 비교만 한다.
- 모든 값은 **누적만**, 리셋하지 않는다. 구간 값은 [2]가 snapshot과의 delta로 계산.

---

## 4. 모듈 간 인터페이스 (고정 계약)

```c
/* include/linux/pipe_adapt.h */

enum pipe_adapt_event {
	PA_EV_WRITE,          /* bytes */
	PA_EV_READ,           /* bytes */
	PA_EV_FULL_WAIT,      /* bytes = 대기 ns */
	PA_EV_EMPTY_WAIT,     /* bytes = 대기 ns */
	PA_EV_EAGAIN,
};

struct pipe_adapt_stats {               /* [1] 소유. 누적값만 */
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u32 full_waits, empty_waits;
	u32 eagain;
	u32 occ_max;
	unsigned long last_full;            /* jiffies */
	unsigned long last_active;          /* jiffies */
};

struct pipe_adapt_snap {                /* [2] 소유: 누적 핵심 필드 7개만 (#3) */
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u32 full_waits, empty_waits;
	u32 eagain;
};

struct pipe_adapt_state {               /* pipe_inode_info 안에 embed */
	struct pipe_adapt_stats st;
	struct pipe_adapt_snap snap;        /* [2] 소유: 직전 window snapshot */
	struct pa_policy_state pol;         /* [2] 소유: pipe별 정책 상태 (pipe_adapt_policy.h) */
	unsigned long t_last_decide;        /* [2] 소유 */
	bool user_set;                      /* [4] 소유: F_SETPIPE_SZ 사용 시 true */
};

void         pipe_adapt_init(struct pipe_inode_info *p);
void         pipe_adapt_record(struct pipe_inode_info *p, enum pipe_adapt_event ev, u64 val);
void         pipe_adapt_tick(struct pipe_inode_info *p);   /* 흐름 [2]→[4]→[3] 진입점 */

unsigned int pipe_adapt_decide(struct pipe_inode_info *p, struct pipe_adapt_state *s);
bool         pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target);
int          pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots);

/* 조건 후보: 함수 하나 = 후보 하나, sysctl 인덱스로 선택 */
typedef bool (*pa_cond_fn)(struct pipe_inode_info *p, struct pipe_adapt_state *s);
```

> **[2] 정책 구현**: 조건 후보는 `include/linux/pipe_adapt_policy.h`에 window delta(`struct pa_delta`)와 정책 상태만 보는 함수로 구현한다(handoff 2 §3). 커널과 `tools/adapt/policy/`의 단위 테스트·시뮬레이터가 같은 코드를 컴파일한다. `pa_cond_fn` 시그니처 변경은 팀 결정 전이라 그대로 둔다.

**책임 경계**
- **`user->pipe_bufs` 갱신은 [3]만 한다.** [4]는 "이 크기가 허용되는가"만 판단하고 상태를 바꾸지 않는다.
  - [4]는 **조정된 목표 크기**로 사전 판단한다. 원래 target이 범위 밖이라는 이유만으로 clamp 전에 거절하지 않는다.
  - [3]의 실행 함수는 **원래 target**을 받아 범위를 다시 계산하고, grow 증가분을 원자적으로 예약한 뒤 soft/hard 한도를 재검사한다. 사전 허용은 예약이 아니다.
  - grow 실패·예산 거절 시 예약을 복구하고, shrink는 실제 ring 변경 성공 후에만 계정을 차감한다. 이 shrink 차감 순서는 vanilla의 선차감·실패 복구 순서와 다르며 동시 grow에 더 보수적이다. `pipe->mutex`는 서로 다른 pipe의 UID 회계를 직렬화하지 않는다.
  - 자동 grow는 root도 제한을 따른다. 수동 `F_SETPIPE_SZ`의 기존 capability 예외는 유지한다.
  - clamp는 min/max·현재 점유 슬롯을 반영하고 요청 방향을 뒤집지 않는다. 변경 불가능하면 현 크기를 유지한다. 반환값 0은 성공 또는 보류, `-EINVAL`/`-EPERM`/`-ENOMEM` 등은 실패다.
  - 설정 변경은 snapshot 의미다. 진행 중 요청은 취득한 설정으로 완료할 수 있다. tick은 최적화 실패를 원래 I/O 오류로 전파하지 않는다.
- grow 직후 full로 대기 중인 writer wake-up은 [3] 책임.
- 필드·이벤트 **추가는 자유**, **삭제·의미 변경은 팀 합의 후**.
- 새 조건이 기존 신호로 계산 불가능하면 → 이벤트 1개 + hook 1줄 추가 (담당: [1]). 함수 시그니처는 바꾸지 않는다.

---

## 5. 1차 범위

| 항목 | 1차 처리 |
|---|---|
| 점유 중 pipe shrink | **부분 shrink 포함.** target을 점유 슬롯 이상인 2의 거듭제곱으로 올린 뒤 범위 안이면 축소. 불가능하면 유지. raw resize의 `-EBUSY` 동작은 유지 |
| I/O가 멈춘 pipe shrink | **타이머 없음 (lazy).** 다음 I/O의 tick에서 I/O 없이 지나간 window 수(`idle_windows`)만큼 **선택한 shrink 조건이** 한 번에 판단. shrink 인덱스 0이면 줄이지 않음 (#8). 가득 찬 pipe에서 writer가 막혀 있던 구간은 idle로 세지 않음 |
| `O_NONBLOCK` EAGAIN | 압력만 기록, 그 자리에서 grow하지 않음 |
| `F_GETPIPE_SZ` | 실제 현재 cap 반환 |
| `F_SETPIPE_SZ`를 쓴 pipe | adaptive 대상에서 제외 (`user_set`) |
| 세부 수치 (임계값·idle 기준·min/max) | baseline 측정 후 확정 |

---

## 6. 코드 배치 규칙

**정책·제약·sysctl·debugfs는 `fs/pipe_adapt.c` 한 곳.** `fs/pipe.c`에는 기존 hook과 [3] 공통 ring/회계 트랜잭션을 둔다. 시험 전용 ioctl·실패 주입은 `PIPE_ADAPT_SELFTEST`로 격리한다.

`pipe_adapt.c` 밖에서 허용되는 수정:

| 파일 | 수정 내용 | 담당 |
|---|---|---|
| `include/linux/pipe_fs_i.h` | `struct pipe_adapt_state adapt;` 1줄 | [1] (stub) |
| `include/linux/pipe_adapt.h` | 신규 헤더 | [1] (stub), 이후 공용 |
| `include/linux/pipe_adapt_policy.h` | 신규 헤더: 정책 판단 함수(커널·사용자 공간 공용). `fs/pipe_adapt.c`만 `PA_POLICY_IMPL`로 함수를 포함 | [2] |
| `fs/pipe.c` | `pipe_write`/`pipe_read` 끝·대기 전후 hook, `alloc_pipe_info` init hook | [1] |
| `fs/pipe.c` | `free_pipe_info()` 맨 앞(`account_pipe_buffers()` 전) `pipe_adapt_release()` 해제 hook (#2) | [1] |
| `fs/pipe.c` | `pipe_resize_locked()` 및 공통 회계/ring 처리. 내부 `pipe_resize_auto_locked()`가 원자적 UID 예산 최종 검사 | [3], 제약 통합 검토 |
| `fs/pipe.c` | `pipe->buffers`가 바뀌는 세 곳(`alloc_pipe_info()`, `pipe_resize_accounted_locked()`, `free_pipe_info()`)에서 `pipe_adapt_slots_add()` 1줄씩 (#2, #15) | [3] |
| `fs/pipe.c` | `pipe_fcntl`(F_SETPIPE_SZ)에서 `user_set` 설정 | [4] |
| `fs/Makefile` | `obj-y += pipe_adapt.o` | [1] (stub) |

- sysctl·debugfs 등록은 모두 `pipe_adapt.c` 안에서 (`kernel/sysctl.c` 수정 안 함).
- 위 목록 밖 파일을 고쳐야 하면 PR 전에 팀에 공유.

---

## 7. 설정 및 관측 인터페이스

### sysctl (`/proc/sys/fs/`) — 동작 제어

| 이름 | 의미 | 기본값 |
|---|---|---|
| `pipe-adaptive` | adaptive on/off | `0` (off) |
| `pipe-adaptive-grow` | grow 조건 후보 인덱스: `0` 끔, `1`–`5` = G1–G5 | `0`, selftest만 `99` 오실레이터 |
| `pipe-adaptive-shrink` | shrink 조건 후보 인덱스: `0` 끔, `1`–`3` = S1–S3 | `0`, selftest만 `99` 오실레이터 |
| `pipe-adaptive-params` | 정책 파라미터 정수 4개. `[0]`,`[1]` = grow, `[2]`,`[3]` = shrink, `0`이면 기본값 (`tools/adapt/policy/README.md`) | `0 0 0 0` |
| `pipe-adaptive-debug` | `1` = 해제 시 pipe별 dump ([1]), `2` = window 판단마다 trace ([2], `trace_printk`, `pipe_adapt_win:`) | `0` |
| `pipe-adaptive-window-ms` | 정책 판단 window | `100` |
| `pipe-adaptive-min-slots` / `-max-slots` | 자동 조정 하한/상한 | `2` / `1 MiB / PAGE_SIZE` (임시 기본값, baseline 후 조정) |

`min/max`는 2의 거듭제곱이며 `1 ≤ min ≤ max ≤ pipe_max_size / PAGE_SIZE`로 설정한다. window는 1–60000 ms. sysctl 테이블과 on/off 값은 한 곳만 소유한다. 구 `-pages` 별칭은 등록하지 않는다.

조건 후보는 배열로 등록 → grow·shrink 조합을 **재빌드 없이** 비교.

### debugfs (`/sys/kernel/debug/pipe_adapt/`) — 카운터 (읽기 전용)

| 파일 | 의미 |
|---|---|
| `grow_count` / `shrink_count` | 자동 resize 성공 횟수만. 수동 F_SETPIPE_SZ·raw resize 제외 |
| `ebusy_count` | 점유 때문에 shrink 거절된 횟수 |
| `denied_count` | 전체 불허 횟수 (`denied_range` + `denied_budget`) |
| `denied_range` / `denied_budget` | 형식/불가능한 범위와 예산 거절. 이미 도달한 방향 경계는 유지로 처리하며 점유 차단은 ebusy_count에 기록 |
| `enomem_count` | 자동 실행 할당 실패 횟수 |
| `decide_count` | 정책 판단 호출 횟수 (오버헤드 추정용) |
| `total_slots` | 현재 살아 있는 모든 pipe의 `buffers` 합 (예약 용량, 단위 slot). adaptive off, `user_set` pipe, 수동·raw resize도 포함 |
| `peak_total_slots` | 부팅 후 `total_slots`의 최댓값 |
| `resize_ns_total` | 자동 resize 중 실제로 크기가 바뀐 것에 걸린 시간 합(ns). `resize_ns_total / (grow_count + shrink_count)` = 1회 평균 비용 |

- 연구 중 자유롭게 추가·삭제하기 위해 sysctl이 아닌 debugfs 사용 (`debugfs_create_u64` / `debugfs_create_atomic_t`).
- 이벤트 단위 분석이 필요해지면 tracepoint 추가 검토.

---

## 8. 빌드 & 테스트

### 공용 config 2종 (담당: 김대준)

| 파일 | 용도 | 디버그 옵션 |
|---|---|---|
| `tools/adapt/config-test` | 기능 확인·merge 테스트 | `CONFIG_PROVE_LOCKING`, `CONFIG_KASAN`, `CONFIG_DEBUG_ATOMIC_SLEEP` **켬** |
| `tools/adapt/config-perf` | 성능 측정 | 위 옵션 **모두 끔** (켜면 측정값 무의미) |

> `config-test`/`config-perf`는 x86_64_defconfig에서 initramfs QEMU에 불필요한 장치를 줄인 **전체 config**다. debugfs는 둘 다 유지한다. `tools/adapt/generate_configs.sh`로 재생성한다.

```bash
cp tools/adapt/config-test .config      # 또는 config-perf
make olddefconfig
make -j$(nproc)

bash tools/adapt/run_qemu_test.sh      # production, exit code로 판정
bash tools/adapt/run_qemu_test.sh --selftest  # 실패 주입·경합·tick 통합 포함
```

### QEMU 테스트 통과 기준 (adaptive off/on 각각)

1. 커널 빌드 성공 (`config-test`)
2. QEMU 부팅 성공 (busybox initramfs)
3. pipe smoke test 통과 — 대용량 pipeline, `F_SETPIPE_SZ`/`F_GETPIPE_SZ`, `O_NONBLOCK` EAGAIN, 다중 프로세스 동시 read/write
4. `dmesg`에 `BUG` / `WARNING` / lockdep / KASAN 보고 없음

> 커널은 **QEMU에서만** 부팅한다. 실제 머신 설치는 `main` 통합 테스트 통과 후에만.

### 성능 측정 환경 (담당: 이윤교)

| 용도 | 환경 |
|---|---|
| 기능 확인 | QEMU (`config-test`) |
| **성능 측정** | **KVM QEMU** (`config-perf`) — vCPU pinning, 호스트 CPU 주파수 고정, 반복 측정 |
| 최종 확인 (선택) | 여유 장비가 있으면 5.4.214 직접 부팅 |

- 64 KiB · 1 MiB · adaptive를 **같은 환경에서 상대 비교**하므로 KVM 측정으로 타당성 확보.
- 최신 하드웨어에서 5.4 직접 부팅은 드라이버 문제 가능성이 있어 필수로 하지 않는다.

---

## 9. 브랜치 & merge 규칙

```
main                 vanilla 5.4.214 + stub (항상 부팅 가능)
 ├─ feat/signal      [1] 손의권
 ├─ feat/policy      [2] 최성욱
 ├─ feat/resize      [3] 이윤교
 ├─ feat/constraint  [4] 김대준
 └─ feat/eval        [5] 이윤교
```

- **`main`에 직접 push 금지. PR로만 merge.**
- merge 조건:
  1. `main` 기준으로 rebase된 상태
  2. `run_qemu_test.sh` 통과 로그를 PR에 첨부
  3. **1명 이상 리뷰 승인**
- GitHub branch protection으로 강제: `main`에 "Require a pull request before merging" + "Require approvals: 1".
- 기능 브랜치에는 자유롭게 push.
- 예외: stub 커밋 1회는 수동 QEMU 부팅 로그로 대체 (§1).

---

## 10. 디렉터리 구조

```
.
├── fs/
│   ├── pipe.c                 # hook 호출 + pipe_resize_locked() 분리
│   └── pipe_adapt.c           # 새 로직 전부 (sysctl·debugfs 포함)
├── include/linux/
│   ├── pipe_fs_i.h            # adapt 필드 1줄
│   └── pipe_adapt.h           # 인터페이스
└── tools/adapt/
    ├── config-test            # 기능 확인용 .config (디버그 on)
    ├── config-perf            # 성능 측정용 .config (디버그 off)
    ├── run_qemu_test.sh
    ├── initramfs/             # busybox + smoke test
    ├── bench/                 # 벤치마크 (64K / 1M / adaptive)
    └── handoff/               # 모듈별 인수인계 문서
```

---

## 11. 미정 사항 (TBD)

- [ ] grow/shrink 조건 후보 최종 목록 → §3 신호가 전부 커버하는지 확인
- [ ] 임계값·idle 기준·min/max 슬롯 수 (baseline 측정 후)
- [ ] 주 지표의 X (1 MiB 대비 유지할 처리량 비율, baseline 후)
- [x] 자동 grow의 soft/hard 제한 초과: 예약 복구 후 거절, 현재 크기 유지 (root 포함)
- [ ] 벤치마크 워크로드 구성
- [x] C안 구현: 점유량 이상으로 부분 shrink, 원자적 예산 예약 및 실패 복구 포함

---

## 결정 기록

| 날짜 | 결정 |
|---|---|
| 2026-11-11 | 자원 절약 중심 목표, idle shrink lazy, EAGAIN 압력만 기록, `F_GETPIPE_SZ` 실제 cap 반환, 수치는 baseline 후 |
| 2026-11-24 | C안: 원자적 UID 예산 예약·부분 shrink, 자동 전용 카운터, off/user_set/window fast path. 기본 min=2 임시 유지, 정책 실험 min=16/max=256, 최종 기본값은 baseline 후 확정. static key wrapper/sysctl 전환은 #9의 [1] 후속 작업 |
| 2026-11-16 | 5개 모듈·담당 확정, stub(손의권, ~11/18), QEMU 스크립트·config(김대준), 신호 목록, 호출 위치·window 100ms, 계정 갱신은 resize, EBUSY 1차 제외, debugfs 카운터, 성능은 KVM QEMU + perf config, PR·리뷰 1명 merge 규칙 |

상세 설계: Claude Docs "Adaptive Pipe Sizing — 결정 정책 설계 v2"

## C안 통합 검증과 상태

C안 제약과 공용 테스트는 README/stub 계약을 기준으로 통합한다. 신호 수집 실험 구현(`feat/signal-impl`)과 실제 정책은 포함하지 않는다. 공용 상태·hook은 보존하며, 실제 read/write hook 경로는 selftest 오실레이터로 검증한다. production의 정책은 no-op stub이다.

현재 계약·리뷰 후속 조치: `tools/adapt/handoff/4-constraint.md`.
이전 실행 보고서는 `tools/adapt/archive/`에 보존한다.
