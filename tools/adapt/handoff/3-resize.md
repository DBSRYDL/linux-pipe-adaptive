# Handoff 3 — resize 실행

> **C안 통합 계약**: `pipe_adapt_allowed(p, original_target)`는 clamp 후의 목표로 사전 판단한다. `pipe_adapt_resize_locked(p, original_target)`가 범위 재계산 및 원자적 예산 최종 검사를 수행한다. [4]는 pipe/UID 계정을 바꾸지 않으며 [3]만 예약·복구·축소 성공 후 차감한다. 부분 shrink는 1차에 포함한다. 아래 예전의 race 허용/EBUSY-only 설명은 이 계약으로 대체한다. 상세: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

| 항목 | 내용 |
|---|---|
| 담당 | 이윤교 (평가 장치 [5]도 담당 — `5-eval.md` 참고) |
| 브랜치 | `feat/resize-counters` (resize 실행 자체는 PR #7로 merge됨. 남은 카운터·검증은 #15) |
| 시작 조건 | PR #7(11/24), PR #13(11/28) merge 완료 |
| 앞 단계 | [4] 제약 처리 (김대준) — 허용된 target만 들어옴 |
| 뒤 단계 | 없음 (결과는 pipe 상태 변경 + debugfs 카운터 → [5]가 관측) |

```
[1 신호] ─▶ [2 정책] ─▶ [4 제약] ──허용된 target──▶ [3 resize] ──카운터──▶ [5 평가]
                                                     ▲ 여기
```

> **11/30 갱신**: resize 실행(§1의 1–3)은 PR #7에서 C안으로 구현되어 merge됐다. 이름이 계획과 달라졌다: `pipe_resize_ring()` → `__pipe_resize_bufs()`, 회계까지 묶은 공통 함수는 `pipe_resize_accounted_locked()`(`fs/pipe.c`), 해제 hook은 `pipe_adapt_release()`([1], PR #13). §1의 4–6은 #15에서 정한 대로 구현했다. 아래 §1–§2의 예전 설명은 계획 당시의 것이고, 실제 구현은 이 문단과 §4–§6이 기준이다.

---

## 1. 해야 할 일

1. [x] `feat/resize`를 stub이 들어간 `main` 위로 rebase (PR #7에 포함)
2. [x] **`pipe_set_size()`(L1069) 분리**
   - 안쪽 함수 `pipe_resize_ring(pipe, nr_slots)`: **EBUSY 검사 + `kcalloc` + 링 복사 + 교체만** (L1110–1145 부분). 계정 처리와 권한 검사는 하지 않는다.
   - `pipe_set_size()`: vanilla와 똑같이 `round_pipe_size` → 권한·limit 검사 → `account_pipe_buffers` → `pipe_resize_ring()` → 실패하면 계정을 되돌림. **권한·반환값·실패 시 복구는 보존한다.** C안 예외: shrink는 vanilla의 선차감·실패 복구 대신 ring 변경 성공 후 차감한다. 같은 UID의 동시 grow가 아직 성공하지 않은 shrink 예산을 빌리지 못하게 하는 보수적인 차이다. 성공한 수동 설정의 user_set opt-out도 의도된 변경이다.
   - `pipe_resize_ring()`은 `pipe_adapt.c`에서 부를 수 있게 노출한다 (`pipe_fs_i.h`에 선언)
3. [x] **`pipe_adapt_resize_locked()` 구현** (`fs/pipe_adapt.c`)
   ```
   if (nr == p->buffers) return 0;
   WARN_ON_ONCE(!is_power_of_2(nr));
   if (nr < p->nrbufs) { ebusy_count++; return -EBUSY; }     // 1차: 거절만 센다
   account_pipe_buffers(p->user, p->buffers, nr);            // 먼저 반영
   ret = pipe_resize_ring(p, nr);
   if (ret) { account_pipe_buffers(p->user, nr, old); enomem_count++; return ret; }
   total_slots += nr - old;
   grow면: wake_up_interruptible_sync_poll(&p->wait, EPOLLOUT | EPOLLWRNORM); grow_count++
   shrink면: shrink_count++
   ```
   - `account_pipe_buffers()`는 `pipe.c`의 static 함수다. 같이 노출하거나 `pipe_adapt.c`에서 `atomic_long_add_return(new - old, &user->pipe_bufs)`로 같은 일을 한다. **계정 처리는 [3]만 한다.**
4. [x] **전체 슬롯 수 카운터** — 주 지표(예약 용량) 측정용 (#15)
   - debugfs `total_slots`(현재 합), `peak_total_slots`(최댓값). 단위는 slot
   - `pipe_adapt_slots_add(long delta)`(`fs/pipe_adapt.c`)를 `fs/pipe.c`의 세 곳에서 부른다: `alloc_pipe_info()`에서 `+pipe_bufs`(soft limit으로 줄어든 뒤의 값), `pipe_resize_accounted_locked()`에서 성공 후 `±차이`, `free_pipe_info()`에서 `-buffers`
   - 모든 pipe, 모든 경로를 센다: adaptive off, `user_set` pipe, F_SETPIPE_SZ, raw resize 포함. static key 밖이다 (#1)
   - `peak_total_slots`는 읽기 전용이고 부팅 후 최댓값이다. 실험 구간별 최댓값이 필요하면 [5] sampler가 `total_slots`를 주기적으로 읽어 구하거나 게스트를 다시 부팅한다
5. [x] resize 비용 카운터: `resize_ns_total` — 자동 resize 중 **실제로 크기가 바뀐 것만** `ktime_get_ns()` 차이를 누적한다 (#15, [2] 동의). `grow_count + shrink_count`와 조건이 같아서 나누면 1회 평균 비용이다. 실패·보류·수동·raw resize는 넣지 않는다
6. [x] §5 테스트 작성: `tools/adapt/tests/pipe_resize.c` (`RESIZE_TEST` 접두어), 공용 runner·validator에 추가

---

## 2. 수정할 파일

| 파일 | 위치 | 내용 |
|---|---|---|
| `fs/pipe.c` | `pipe_set_size()` L1069–1151 | 안쪽 `pipe_resize_ring()` 분리 |
| `fs/pipe.c` | `free_pipe_info()` L711 | `pipe_adapt_free(pipe);` hook 1줄 |
| `include/linux/pipe_fs_i.h` | | `pipe_resize_ring()` 선언 (필요하면 `account_pipe_buffers`도) |
| `fs/pipe_adapt.c` | | `pipe_adapt_resize_locked()`, `pipe_adapt_free()`, 카운터 갱신 |

#15에서 실제로 바꾼 파일:

| 파일 | 내용 |
|---|---|
| `fs/pipe_adapt.c` | `pipe_adapt_slots_add()`, 카운터 3개와 debugfs 파일, `pipe_adapt_resize_locked()` 안의 시간 측정 |
| `include/linux/pipe_adapt.h` | `pipe_adapt_slots_add()` 선언 |
| `fs/pipe.c` | `pipe_adapt_slots_add()` 호출 3줄 (README §6 표에 추가) |
| `tools/adapt/tests/pipe_resize.c` (신규) | [3] 게스트 테스트 |
| `tools/adapt/run_qemu_test.sh`, `initramfs/init`, `validate_qemu_log.py` | 새 테스트 빌드·실행·판정 각 1–2줄 |

---

## 3. 이전 단계에서 받는 정보 (입력)

```c
int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int nr_slots);
```

| 값 | 보장하는 쪽 | 내용 |
|---|---|---|
| `nr_slots` | [2] | 2의 거듭제곱, 1 이상 |
| `nr_slots` | [4] | min/max 범위 안, per-UID budget 안, `user_set == false` |
| 락 | `tick()` 호출 구조 | `p->mutex` 보유 상태로 호출됨 |

**추상화**: [3]은 "왜 이 크기인지"를 모른다. 받은 크기로 바꾸는 일만 한다. 그래서 [2]의 오실레이터 정책(인덱스 99)이나 임의의 target으로 단독 테스트할 수 있다.

`nr_slots < p->nrbufs`(점유가 더 큼)는 [4]가 걸러내지 않는다. 판단 시점과 실행 시점의 점유가 같고 검사 위치를 한 곳에 모으기 위해 [3]이 처리한다.

---

## 4. 다음 단계로 넘기는 정보 (출력)

| 출력 | 형태 | 받는 쪽 |
|---|---|---|
| 반환값 | `0` 성공 / `-EBUSY` 점유 초과 / `-ENOMEM` 할당 실패 | `tick()` (현재는 무시, 카운터만) |
| pipe 상태 | `p->bufs`, `p->buffers`, `p->curbuf = 0` | 이후 read/write (`F_GETPIPE_SZ`도 자동으로 실제 크기 반환) |
| 계정 | `p->user->pipe_bufs` | per-UID limit, [4]의 다음 판단 |
| debugfs | `grow_count`, `shrink_count`, `ebusy_count`, `enomem_count`, `total_slots`, `peak_total_slots`, `resize_ns_total` | [5] 평가 |

**계약**
- 실패하면 pipe 상태와 계정이 호출 전과 **완전히 같아야** 한다.
- grow 성공 시 full로 잠든 writer를 반드시 깨운다 (깨우지 않으면 grow해도 다음 reader 이벤트 전까지 쓰기가 멈춘다).

---

## 5. 실험·검증

resize는 성능 실험보다 **정확성 검증**이 중심이다.

| 테스트 | 방법 | 통과 조건 | 어디서 확인 |
|---|---|---|---|
| 데이터 무결성 | writer가 패턴 스트림(4 MiB, 크기가 불규칙한 write)을 쓰고 reader가 검증. 오실레이터 정책 + window 1 ms로 resize를 계속 발생시킴 | 내용 오류 0, resize 횟수 > 0, 끝난 뒤 `total_slots` 원래 값 | `pipe_resize` `oscillator-stream` (selftest) |
| 링이 감긴 상태에서 resize | `curbuf`가 끝 근처이고 데이터가 감겨 있을 때 grow·shrink (head/tail 복사 경로) | 데이터 일치, `total_slots` 반영 | `fcntl-*-wrapped`, selftest는 `raw-*-wrapped`도 |
| EBUSY | 점유보다 작은 target | `-EBUSY`, 크기·`total_slots` 불변 | `*-busy-unchanged`, `failed-resize-unchanged` |
| 할당 실패 | selftest 실패 주입 뒤 자동 grow | `-ENOMEM`, `enomem_count`+1, 크기·`total_slots`·`resize_ns_total` 불변 | `failed-resize-unchanged` (selftest) |
| F_SETPIPE_SZ 회귀 | 일반 사용자가 1 MiB 초과 → EPERM, 가득 찬 pipe를 축소 → EBUSY, 반환값 = 바이트 크기 | vanilla 커널과 결과 동일 | 공용 `pipe_common_smoke`, [4] `pipe_constraint` |
| 계정 일관성 | adaptive off와 on 각각: pipe 1000개 생성 → 절반은 64 slot, 절반은 4 slot으로 F_SETPIPE_SZ → 모두 close | 단계마다 `total_slots`가 계산값과 같고 끝에 시작값으로 돌아옴. `peak_total_slots`는 최댓값 유지 | `off/…`, `on/…` 3개씩 |
| soft limit 생성 | 일반 사용자가 `pipe-user-pages-soft`를 넘겨 2 slot pipe를 받음 | `total_slots`가 줄어든 크기로 셈 | `soft-limit-create` |
| 부분 shrink | 8 page 점유 중 2 slot 요청 | 8 slot이 되고 `shrink_count`+1, `total_slots` 반영 | `partial-shrink-counted` (selftest) |
| 동시성 | writer 4 + reader 4가 한 pipe로 256 B 레코드 16000개 + 오실레이터 | 모든 레코드가 정확히 한 번, 손상 0, lockdep·KASAN 경고 0 | `oscillator-4-writers-4-readers` (selftest) |

**측정(실험)**: `resize_ns_total / (grow+shrink)`로 resize 1회 비용을 표로 만들어 [2]에게 넘긴다. 진동 비용을 판단하는 근거가 된다.

- 크기 쌍은 실험 범위(16–256 slot)에 맞춰 16↔32, 32↔64, 64↔128, 128↔256, 16↔256이다 (#15, [2] 동의). 처음 계획의 256→512는 범위 밖이라 뺐다.
- `pipe_resize --selftest`가 쌍·방향마다 빈 pipe와 데이터가 찬 pipe로 200회씩 재서 `RESIZE_COST from,to,load,resizes,mean_ns,median_ns` 줄을 출력한다.
- **숫자는 KVM에서 `bash tools/adapt/run_qemu_test.sh --perf --selftest`로 잰 것만 쓴다.** merge 테스트의 TCG 게스트는 clocksource가 refined-jiffies(1 ms 단위)라서 resize 1회가 대부분 0 ns로 나온다. 테스트는 clocksource 이름을 같이 출력하고 jiffies면 경고를 붙인다. [1]의 대기 시간 신호(`full_wait_ns` 등)도 같은 시계를 쓰므로 TCG 로그의 ns 값은 성능 판단에 쓰지 않는다.

---

## 6. 완료 기준

- [x] `pipe_set_size()` 분리 후 F_SETPIPE_SZ 회귀 테스트가 vanilla와 동일 (PR #7)
- [x] §5 정확성 테스트 전부 통과, 공용 runner에 포함
- [x] debugfs 카운터 7종이 동작
- [ ] resize 비용 표를 [2]·[5]에 전달 (KVM 측정 후)

---

## 7. 주의 사항

- 5.4는 `nrbufs`/`curbuf`/`buffers` 구조다 (5.5부터 head/tail). 최신 커널 코드나 블로그를 그대로 가져오면 안 된다.
- `buffers`는 반드시 2의 거듭제곱이어야 한다 (인덱스를 `& (buffers - 1)`로 계산).
- `kcalloc(GFP_KERNEL_ACCOUNT)`은 잠들 수 있다. mutex 안이라 허용되지만 spinlock 안에서는 안 된다.
- **예약 용량과 실제 메모리는 다르다.** resize가 할당하는 건 `struct pipe_buffer` 배열(슬롯당 40바이트)뿐이다. 데이터 페이지는 write할 때 생기고 read할 때 해제된다. 그래서 "예약 용량 절감"은 per-UID budget과 최악의 경우 메모리 상한을 줄이는 효과이고, 평상시 실제 메모리 사용량과는 다르다. [5]가 두 지표를 따로 잰다.
- 대소문자를 구분하지 않는 macOS 체크아웃에서 commit하지 말 것.

## 8. 다른 담당과 합의할 것

| 상대 | 내용 | 상태 |
|---|---|---|
| [1] | `total_slots` 갱신 위치 | #2에서 합의: [1]의 hook 안이 아니라 `fs/pipe.c`에서 hook 옆에 따로 호출. helper 이름 `pipe_adapt_slots_add()`는 #15 제안대로 구현, 리뷰에서 확정 |
| [2] | `resize_ns_total` 범위, 비용 표의 크기 쌍 | 합의 (#15) |
| [4] | `account_pipe_buffers`와 `too_many_*` 노출 방식 | PR #7에서 해결: 노출하지 않고 `fs/pipe.c`의 `pipe_resize_accounted_locked()`가 회계를 맡음 |
| [4] | `peak_total_slots` 리셋, 테스트 추가 방식 | 리셋은 넣지 않음(README §7 읽기 전용 유지). 테스트는 `RESIZE_TEST` 접두어 + validator 한 줄. 리뷰에서 확정 |
| 팀 | README §6 파일 표 | `pipe_adapt_slots_add()` 호출 3줄을 추가함 |

## 9. 2차 실험 — 전체 측정 전에 남은 일 (12/01)

[3]의 코드 작업은 없다. `pipe_resize_accounted_locked()`의 순서(크기 변경 → `pipe_adapt_note_resize()` → `pipe_adapt_slots_add()`)를 그대로 둔다. [1]의 시간 신호가 `note_resize()`에서 새 크기 기준으로 절반 경계를 다시 판정하므로 이 순서에 기댄다. 바꿀 일이 생기면 먼저 [#3](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/3)에 알린다.
