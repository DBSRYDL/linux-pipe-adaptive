# Handoff 3 — resize 실행

> **C안 통합 계약**: `pipe_adapt_allowed(p, original_target)`는 clamp 후의 목표로 사전 판단한다. `pipe_adapt_resize_locked(p, original_target)`가 범위 재계산 및 원자적 예산 최종 검사를 수행한다. [4]는 pipe/UID 계정을 바꾸지 않으며 [3]만 예약·복구·축소 성공 후 차감한다. 부분 shrink는 1차에 포함한다. 아래 예전의 race 허용/EBUSY-only 설명은 이 계약으로 대체한다. 상세: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

| 항목 | 내용 |
|---|---|
| 담당 | 이윤교 (평가 장치 [5]도 담당 — `5-eval.md` 참고) |
| 브랜치 | `feat/resize` (기존 `pipe_resize_locked()` 초안 있음 → stub merge 후 rebase) |
| 시작 조건 | stub이 `main`에 merge된 후 (11/18 예정) |
| 앞 단계 | [4] 제약 처리 (김대준) — 허용된 target만 들어옴 |
| 뒤 단계 | 없음 (결과는 pipe 상태 변경 + debugfs 카운터 → [5]가 관측) |

```
[1 신호] ─▶ [2 정책] ─▶ [4 제약] ──허용된 target──▶ [3 resize] ──카운터──▶ [5 평가]
                                                     ▲ 여기
```

---

## 1. 해야 할 일

1. [ ] `feat/resize`를 stub이 들어간 `main` 위로 rebase
2. [ ] **`pipe_set_size()`(L1069) 분리**
   - 안쪽 함수 `pipe_resize_ring(pipe, nr_slots)`: **EBUSY 검사 + `kcalloc` + 링 복사 + 교체만** (L1110–1145 부분). 계정 처리와 권한 검사는 하지 않는다.
   - `pipe_set_size()`: vanilla와 똑같이 `round_pipe_size` → 권한·limit 검사 → `account_pipe_buffers` → `pipe_resize_ring()` → 실패하면 계정을 되돌림. **권한·반환값·실패 시 복구는 보존한다.** C안 예외: shrink는 vanilla의 선차감·실패 복구 대신 ring 변경 성공 후 차감한다. 같은 UID의 동시 grow가 아직 성공하지 않은 shrink 예산을 빌리지 못하게 하는 보수적인 차이다. 성공한 수동 설정의 user_set opt-out도 의도된 변경이다.
   - `pipe_resize_ring()`은 `pipe_adapt.c`에서 부를 수 있게 노출한다 (`pipe_fs_i.h`에 선언)
3. [ ] **`pipe_adapt_resize_locked()` 구현** (`fs/pipe_adapt.c`)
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
4. [ ] **전체 슬롯 수 카운터** — 주 지표(예약 용량) 측정용
   - debugfs `total_slots`(현재 합), `peak_total_slots`(최댓값)
   - pipe 생성(`pipe_adapt_init`)에서 `+buffers`, resize에서 `±차이`, 해제에서 `-buffers`
   - 해제 hook `pipe_adapt_free(pipe)`를 `free_pipe_info()`(L711)에 새로 넣는다 → README §6 파일 표에 추가해야 함
5. [ ] resize 비용 카운터: `resize_ns_total` (resize마다 `ktime_get_ns()` 차이를 누적) → [2]의 cooldown 판단과 [5]의 오버헤드 분석에 사용
6. [ ] §5 테스트 작성, smoke test에 추가 (김대준 님과 협의)

---

## 2. 수정할 파일

| 파일 | 위치 | 내용 |
|---|---|---|
| `fs/pipe.c` | `pipe_set_size()` L1069–1151 | 안쪽 `pipe_resize_ring()` 분리 |
| `fs/pipe.c` | `free_pipe_info()` L711 | `pipe_adapt_free(pipe);` hook 1줄 |
| `include/linux/pipe_fs_i.h` | | `pipe_resize_ring()` 선언 (필요하면 `account_pipe_buffers`도) |
| `fs/pipe_adapt.c` | | `pipe_adapt_resize_locked()`, `pipe_adapt_free()`, 카운터 갱신 |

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

| 테스트 | 방법 | 통과 조건 |
|---|---|---|
| 데이터 무결성 | writer가 일련번호 스트림을 쓰고 reader가 검증. 오실레이터 정책 + window 1 ms로 resize를 강제로 계속 발생시킴. 수 분 실행 | 순서·내용 오류 0, `grow_count`·`shrink_count` > 0 |
| 링이 감긴 상태에서 resize | `curbuf`가 끝 근처일 때 grow (head/tail 복사 경로) | 데이터 일치 |
| EBUSY | 가득 찬 pipe에 작은 target | `-EBUSY`, `ebusy_count`+1, 상태 불변 |
| F_SETPIPE_SZ 회귀 | vanilla와 같은 시나리오: 일반 사용자가 1 MiB 초과 → EPERM, 가득 찬 pipe를 축소 → EBUSY, 반환값 = 바이트 크기 | vanilla 커널과 결과 동일 |
| 계정 일관성 | pipe 1000개 생성 → resize 반복 → 모두 close | `total_slots`가 시작값으로 돌아옴. 일반 사용자의 1 MiB pipe 생성 가능 여부가 vanilla와 같음 |
| 동시성 | writer 4 + reader 4가 한 pipe에 접근 + 오실레이터 | lockdep·KASAN 경고 0 |

**측정(실험)**: `resize_ns_total / (grow+shrink)`로 슬롯 수별(16→32, 256→512 등) resize 1회 비용을 표로 만들어 [2]에게 넘긴다. 진동 비용을 판단하는 근거가 된다.

---

## 6. 완료 기준

- [ ] `pipe_set_size()` 분리 후 F_SETPIPE_SZ 회귀 테스트가 vanilla와 동일
- [ ] §5 정확성 테스트 전부 통과, smoke test에 포함
- [ ] debugfs 카운터 7종이 동작
- [ ] resize 비용 표를 [2]·[5]에 전달

---

## 7. 주의 사항

- 5.4는 `nrbufs`/`curbuf`/`buffers` 구조다 (5.5부터 head/tail). 최신 커널 코드나 블로그를 그대로 가져오면 안 된다.
- `buffers`는 반드시 2의 거듭제곱이어야 한다 (인덱스를 `& (buffers - 1)`로 계산).
- `kcalloc(GFP_KERNEL_ACCOUNT)`은 잠들 수 있다. mutex 안이라 허용되지만 spinlock 안에서는 안 된다.
- **예약 용량과 실제 메모리는 다르다.** resize가 할당하는 건 `struct pipe_buffer` 배열(슬롯당 40바이트)뿐이다. 데이터 페이지는 write할 때 생기고 read할 때 해제된다. 그래서 "예약 용량 절감"은 per-UID budget과 최악의 경우 메모리 상한을 줄이는 효과이고, 평상시 실제 메모리 사용량과는 다르다. [5]가 두 지표를 따로 잰다.
- 대소문자를 구분하지 않는 macOS 체크아웃에서 commit하지 말 것.

## 8. 다른 담당과 합의할 것

- [1]: `pipe_adapt_init()` 안의 `total_slots` 갱신 코드 위치
- [4]: `account_pipe_buffers`와 `too_many_*` 노출 방식. 둘 다 `pipe.c`의 static이라 같은 방식으로 정한다
- 팀: README §6 파일 표에 `free_pipe_info()` hook 추가
