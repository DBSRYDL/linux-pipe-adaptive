# Handoff 4 — 제약 처리 (+ QEMU 테스트 인프라)

| 항목 | 내용 |
|---|---|
| 담당 | 김대준 |
| 브랜치 | `feat/constraint` (테스트 인프라도 이 브랜치에서 → 먼저 따로 PR) |
| 마감 | **QEMU 테스트 인프라: 최우선** (다른 모든 merge의 조건). 제약 처리: 팀 합의 |
| 앞 단계 | [2] 결정 정책 (최성욱) |
| 뒤 단계 | [3] resize 실행 (이윤교) |

```
[1 신호] ─▶ [2 정책] ──target──▶ [4 제약] ──허용/불허──▶ [3 resize]
                                  ▲ 여기
```

---

## 1. 해야 할 일

### A. QEMU 테스트 인프라 (최우선)

stub 이후의 모든 PR이 이 스크립트를 통과해야 merge된다.

- [ ] `tools/adapt/config-test` — `x86_64_defconfig` 기반 + `CONFIG_DEBUG_FS`, `CONFIG_PROVE_LOCKING`, `CONFIG_KASAN`, `CONFIG_DEBUG_ATOMIC_SLEEP`, `CONFIG_DEVTMPFS(_MOUNT)`, `CONFIG_BLK_DEV_INITRD`, `CONFIG_SERIAL_8250_CONSOLE`
- [ ] `tools/adapt/config-perf` — 위 설정에서 디버그 3종(`PROVE_LOCKING`, `KASAN`, `DEBUG_ATOMIC_SLEEP`)을 끔. `CONFIG_DEBUG_FS`는 유지 (카운터를 읽어야 함)
- [ ] `tools/adapt/initramfs/` — busybox(static) + 테스트 바이너리(static) + `/init`
- [ ] smoke test (C, static 링크) — README §8 기준
  1. 대용량 pipeline: 256 MiB 전송, 체크섬 일치
  2. `F_SETPIPE_SZ` / `F_GETPIPE_SZ`: 설정한 값과 조회한 값 일치, 일반 사용자 상한 EPERM
  3. `O_NONBLOCK` writer: full이면 EAGAIN
  4. writer 4 + reader 4가 한 pipe에 동시 접근, 데이터 누락 없음
  5. (각 모듈이 PR로 추가) resize 무결성, 제약 시나리오 등
- [ ] `/init` 흐름: `mount proc/sys/debugfs` → `pipe-adaptive=0`으로 전체 실행 → `=1`로 전체 실행 → 결과마다 `ADAPT_TEST PASS name` / `FAIL name` 출력 → `poweroff -f`
- [ ] `tools/adapt/run_qemu_test.sh`
  ```
  qemu-system-x86_64 -kernel arch/x86/boot/bzImage -initrd <cpio> \
    -append "console=ttyS0 panic=-1 oops=panic" -nographic -no-reboot \
    -m 1G -smp 4 [-enable-kvm 가능하면]   (timeout 300s)
  ```
  serial 로그에서 판정한다. FAIL이 하나라도 있거나 PASS 개수가 모자라거나, `BUG:`·`WARNING:`·`possible circular locking`·`KASAN:`이 보이면 exit 1. 로그는 `tools/adapt/logs/`에 저장.
- [ ] 사용법을 `tools/adapt/README.md`에 정리

### B. 제약 처리 구현

- [ ] `pipe_adapt_allowed(p, target)` (§4 규칙)
- [ ] `pipe_fcntl()` hook: `F_SETPIPE_SZ`가 성공(반환값 > 0)하면 `p->adapt.user_set = true`
- [ ] sysctl `fs.pipe-adaptive-min-slots`, `fs.pipe-adaptive-max-slots`
  - 값 검증 handler: 2의 거듭제곱, `1 ≤ min ≤ max ≤ pipe_max_size / PAGE_SIZE`(기본 256)
- [ ] 불허 카운터: `denied_range`, `denied_budget` (README의 `denied_count`를 둘로 나눔)
- [ ] (제안, 팀 합의 필요) **초기 크기** sysctl `fs.pipe-adaptive-init-slots` — §7 참고

---

## 2. 수정할 파일

| 파일 | 위치 | 내용 |
|---|---|---|
| `fs/pipe_adapt.c` | | `pipe_adapt_allowed()`, min/max sysctl과 검증 handler, 카운터 |
| `fs/pipe.c` | `pipe_fcntl()` L1176 `case F_SETPIPE_SZ:` | 성공 시 `user_set = true` (1줄) |
| `fs/pipe.c` | `alloc_pipe_info()` L666 | (init-slots 채택 시) 초기 슬롯 수를 hook으로 결정 |
| `tools/adapt/*` | 신규 | config 2종, initramfs, smoke test, `run_qemu_test.sh`, `README.md` |

`too_many_pipe_buffers_soft/hard()`, `is_unprivileged_user()`는 `pipe.c`의 static 함수다. 하지만 기준값 `pipe_user_pages_soft/hard`는 이미 extern 전역이다. 그래서 `pipe.c`를 고치지 않고 `pipe_adapt.c`에서 같은 비교를 다시 구현하는 쪽을 권장한다.

---

## 3. 이전 단계에서 받는 정보 (입력)

```c
bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int target);
```

| 값 | 출처 | 비고 |
|---|---|---|
| `target` | [2] | 2의 거듭제곱. `!= p->buffers`일 때만 호출됨 |
| `p->buffers` | pipe | 현재 슬롯 수 |
| `p->user->pipe_bufs` | 계정 ([3]이 갱신) | 읽기만 |
| `p->adapt.user_set` | 본인 (`pipe_fcntl` hook) | |
| sysctl | `min/max-slots`, `pipe_user_pages_soft/hard`, `pipe_max_size` | |

**추상화**: [4]는 target이 어떤 조건에서 나왔는지 모른다. "이 크기가 지금 허용되는가"만 본다.

---

## 4. 다음 단계로 넘기는 정보 (출력) — 판단 규칙

`true`면 [3]이 실행하고, `false`면 이번 window는 끝난다. **상태를 바꾸지 않는다** (계정 반영은 [3]).

| 순서 | 규칙 | 결과 |
|---|---|---|
| 1 | `p->adapt.user_set` | false (tick에서도 걸러지지만 이중 안전장치) |
| 2 | `target < min_slots` 또는 `target > max_slots` | false, `denied_range`++ |
| 3 | shrink (`target < p->buffers`) | **true** (budget 검사 불필요) |
| 4 | grow: `예상 = pipe_bufs - p->buffers + target` | |
| 4a | `hard 한도 > 0 && 예상 > hard` | false, `denied_budget`++ |
| 4b | `soft 한도 > 0 && 예상 > soft` | false, `denied_budget`++ |
| 5 | 그 외 | true |

- 판단과 실행 사이의 race(다른 pipe가 동시에 계정을 늘림)는 vanilla `pipe_set_size()`와 같은 수준이라 1차에서 허용한다.
- 점유량보다 작은 shrink(EBUSY)는 여기서 거르지 않는다 → [3]이 처리.

---

## 5. 실험·검증

제약 처리는 성능 실험 대상이 아니다. 시나리오별 **기능 검증**을 한다. 아래를 smoke test에 추가한다 (오실레이터 정책 `pipe-adaptive-grow=99` 사용).

| 시나리오 | 설정 | 통과 조건 |
|---|---|---|
| 사용자 설정 제외 | pipe에 `F_SETPIPE_SZ(128 KiB)` 후 오실레이터 | 크기가 128 KiB 그대로, `grow/shrink_count` 변화 없음 |
| 범위 제한 | `min=4`, `max=32` | 크기가 항상 4–32 슬롯, `denied_range` > 0 |
| per-UID soft | 일반 사용자(uid 1000), `pipe-user-pages-soft`를 작게 설정 후 pipe 여러 개를 grow | 합계가 soft를 넘지 않음, `denied_budget` > 0 |
| per-UID hard | 위와 같고 hard 기준 | 동일 |
| shrink는 항상 허용 | budget 초과 상태에서 shrink | 성공 |
| sysctl 검증 | `min-slots=3`, `min > max` 등 잘못된 값 | 쓰기가 거부됨(EINVAL), 값 유지 |

initramfs에서 일반 사용자로 실행하려면 busybox `su`나 setuid 래퍼가 필요하다 (`setuid(1000)` 후 exec하는 작은 C 프로그램 권장).

---

## 6. 완료 기준

- [ ] `run_qemu_test.sh` + config 2종이 `main`에 merge됨. 다른 사람이 명령 한 줄로 실행 가능
- [ ] §5 시나리오 전부 smoke test에 포함되어 통과
- [ ] F_SETPIPE_SZ hook 이후에도 F_SETPIPE_SZ 회귀 테스트가 vanilla와 동일

---

## 7. 주의 사항 및 제안

- **권한 처리**: vanilla는 특권 사용자(CAP_SYS_RESOURCE/ADMIN)를 limit에서 면제한다. adaptive에서도 면제할지는 팀 결정이다. 권장은 **면제하지 않음**이다. 자원 절약이 목표이고, tick은 pipe와 무관한 프로세스의 문맥(`current`)에서 실행되므로 권한 검사의 의미가 애매하기 때문이다.
- **soft 한도에 걸린 grow**: 위 규칙대로 현재 크기를 유지(불허)한다. README TBD 항목을 이렇게 확정하자고 제안한다.
- **초기 크기 sysctl 제안 (`pipe-adaptive-init-slots`)**
  - 자원 절약의 핵심은 "작게 시작해서 필요하면 키우는 것"이다. 지금 구조는 항상 16슬롯(64 KiB)에서 시작한다.
  - `pipe-adaptive=0`이면서 `init-slots=256`으로 두면 **수정 없는 프로그램(셸 pipeline 등)으로도 고정 1 MiB 기준선**을 만들 수 있다 → [5]가 필요로 한다.
  - `alloc_pipe_info()`의 초기 계정 처리(L681–690)와 함께 바뀌므로 [3]과 같이 검토해야 한다.
- 대소문자를 구분하지 않는 macOS 체크아웃에서 commit하지 말 것. initramfs 빌드도 Linux에서 할 것.

## 8. 다른 담당과 합의할 것

- [3]: `account_pipe_buffers` 노출 방식 (같은 static 문제)
- [2]: 불허됐을 때 정책 상태 처리 (cooldown 등)
- [5]: config-perf 내용, init-slots를 기준선 측정에 쓸지
- 팀: 특권 사용자 면제 여부, soft 한도 처리, init-slots 채택 여부
