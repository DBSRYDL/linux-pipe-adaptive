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
[4] ok = pipe_adapt_allowed(pipe, target)            허용 여부만 판단, 상태 변경 없음
   │
   ▼  ok && target != 현재 슬롯 수
[3] pipe_adapt_resize_locked(pipe, target)           ring 변경 + user->pipe_bufs 갱신
                                                     + grow 시 대기 writer wake-up
                                                     + 실패(EBUSY 등) 시 카운터만 증가
```

- 모든 hook은 **`pipe->mutex`를 이미 잡은 상태**에서 실행된다. 이 경로에서 pipe 락을 다시 잡지 않는다.
- `fs.pipe-adaptive=0`(기본값)이면 [2] 이후를 전부 건너뛴다.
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
| 최대 점유 슬롯 | `occ_max` | write 후 `nrbufs` 비교 |
| 마지막 full 시각 | `last_full` | full 대기 진입 시 (jiffies) |
| 마지막 활동 시각 | `last_active` | read/write 끝 (jiffies) — idle 판정용 |

- 대기 시간은 `ktime_get_ns()`로 잰다. 대기 경로에서만 호출하므로 비대기 hot path 비용은 없다.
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

struct pipe_adapt_state {               /* pipe_inode_info 안에 embed */
	struct pipe_adapt_stats st;
	struct pipe_adapt_stats snap;       /* [2] 소유: 직전 window snapshot */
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

**책임 경계**
- **`user->pipe_bufs` 갱신은 [3]만 한다.** [4]는 "이 크기가 허용되는가"만 판단하고 상태를 바꾸지 않는다.
  - 판단과 갱신 사이 race는 vanilla `pipe_set_size()`와 동일 수준이므로 1차에서 허용.
- grow 직후 full로 대기 중인 writer wake-up은 [3] 책임.
- 필드·이벤트 **추가는 자유**, **삭제·의미 변경은 팀 합의 후**.
- 새 조건이 기존 신호로 계산 불가능하면 → 이벤트 1개 + hook 1줄 추가 (담당: [1]). 함수 시그니처는 바꾸지 않는다.

---

## 5. 1차 범위

| 항목 | 1차 처리 |
|---|---|
| 꽉 찬 pipe shrink (5.4: 현재 `nrbufs`보다 작게 줄이면 `-EBUSY`) | **범위 제외.** 거절 횟수만 debugfs 카운터로 기록. 평가 결과에서 거절이 많으면 2차에 "점유량 이상으로만 부분 shrink" 검토 |
| I/O가 멈춘 pipe shrink | **타이머 없음 (lazy).** 다음 I/O 시 `now - last_active`가 idle 기준을 넘으면 밀린 만큼 한 번에 목표 크기로 판단 |
| `O_NONBLOCK` EAGAIN | 압력만 기록, 그 자리에서 grow하지 않음 |
| `F_GETPIPE_SZ` | 실제 현재 cap 반환 |
| `F_SETPIPE_SZ`를 쓴 pipe | adaptive 대상에서 제외 (`user_set`) |
| 세부 수치 (임계값·idle 기준·min/max) | baseline 측정 후 확정 |

---

## 6. 코드 배치 규칙

**새 로직은 전부 `fs/pipe_adapt.c`.** `fs/pipe.c`에는 hook 호출만 둔다.

`pipe_adapt.c` 밖에서 허용되는 수정:

| 파일 | 수정 내용 | 담당 |
|---|---|---|
| `include/linux/pipe_fs_i.h` | `struct pipe_adapt_state adapt;` 1줄 | [1] (stub) |
| `include/linux/pipe_adapt.h` | 신규 헤더 | [1] (stub), 이후 공용 |
| `fs/pipe.c` | `pipe_write`/`pipe_read` 끝·대기 전후 hook, `alloc_pipe_info` init hook | [1] |
| `fs/pipe.c` | `pipe_set_size()` 핵심부를 `pipe_resize_locked()`로 분리·노출 | [3] |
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
| `pipe-adaptive-grow` | grow 조건 후보 인덱스 | TBD |
| `pipe-adaptive-shrink` | shrink 조건 후보 인덱스 | TBD |
| `pipe-adaptive-window-ms` | 정책 판단 window | `100` |
| `pipe-adaptive-min-slots` / `-max-slots` | 자동 조정 하한/상한 | TBD (baseline 후) |

조건 후보는 배열로 등록 → grow·shrink 조합을 **재빌드 없이** 비교.

### debugfs (`/sys/kernel/debug/pipe_adapt/`) — 카운터 (읽기 전용)

| 파일 | 의미 |
|---|---|
| `grow_count` / `shrink_count` | resize 성공 횟수 |
| `ebusy_count` | 점유 때문에 shrink 거절된 횟수 |
| `denied_count` | [4]가 불허한 횟수 (budget·상하한) |
| `decide_count` | 정책 판단 호출 횟수 (오버헤드 추정용) |

- 연구 중 자유롭게 추가·삭제하기 위해 sysctl이 아닌 debugfs 사용 (`debugfs_create_u64` / `debugfs_create_atomic_t`).
- 이벤트 단위 분석이 필요해지면 tracepoint 추가 검토.

---

## 8. 빌드 & 테스트

### 공용 config 2종 (담당: 김대준)

| 파일 | 용도 | 디버그 옵션 |
|---|---|---|
| `tools/adapt/config-test` | 기능 확인·merge 테스트 | `CONFIG_PROVE_LOCKING`, `CONFIG_KASAN`, `CONFIG_DEBUG_ATOMIC_SLEEP` **켬** |
| `tools/adapt/config-perf` | 성능 측정 | 위 옵션 **모두 끔** (켜면 측정값 무의미) |

```bash
cp tools/adapt/config-test .config      # 또는 config-perf
make olddefconfig
make -j$(nproc)

tools/adapt/run_qemu_test.sh           # exit code로 판정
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
- [ ] grow가 per-UID soft limit에 걸릴 때: 실패 처리 vs 현 크기 유지
- [ ] 벤치마크 워크로드 구성
- [ ] 2차 범위: 점유 중 pipe의 부분 shrink (EBUSY 카운터 결과 보고 결정)

---

## 결정 기록

| 날짜 | 결정 |
|---|---|
| 2026-11-11 | 자원 절약 중심 목표, idle shrink lazy, EAGAIN 압력만 기록, `F_GETPIPE_SZ` 실제 cap 반환, 수치는 baseline 후 |
| 2026-11-16 | 5개 모듈·담당 확정, stub(손의권, ~11/18), QEMU 스크립트·config(김대준), 신호 목록, 호출 위치·window 100ms, 계정 갱신은 resize, EBUSY 1차 제외, debugfs 카운터, 성능은 KVM QEMU + perf config, PR·리뷰 1명 merge 규칙 |

상세 설계: Claude Docs "Adaptive Pipe Sizing — 결정 정책 설계 v2"
