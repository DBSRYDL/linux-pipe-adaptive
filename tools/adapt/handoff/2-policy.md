# Handoff 2 — 결정 정책

> **C안 통합 변경 (현재 브랜치)**: `pipe_adapt_allowed(p, original_target)`는 clamp 후의 목표로 사전 판단한다. `pipe_adapt_resize_locked(p, original_target)`가 범위 재계산 및 원자적 예산 최종 검사를 수행한다. [4]는 pipe/UID 계정을 바꾸지 않으며 [3]만 예약·복구·축소 성공 후 차감한다. 부분 shrink는 1차에 포함한다. 아래 예전의 race 허용/EBUSY-only 설명은 이 계약으로 대체한다. 상세: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

| 항목 | 내용 |
|---|---|
| 담당 | 최성욱 |
| 브랜치 | `feat/policy` |
| 시작 조건 | stub이 `main`에 merge된 후 (11/18 예정) |
| 앞 단계 | [1] 신호 수집 (손의권) |
| 뒤 단계 | [4] 제약 처리 (김대준) → [3] resize (이윤교) |

```
[1 신호] ──stats──▶ [2 정책] ──target slots──▶ [4 제약] ─▶ [3 resize]
                      ▲ 여기
```

---

## 1. 해야 할 일

1. [ ] **window 판단과 snapshot 관리**
   - window가 지나지 않았으면 현재 크기를 그대로 반환한다: `time_after(jiffies, s->t_last_decide + window)`가 거짓이면 `return p->buffers;`
   - window가 지났으면 delta(`st - snap`)를 계산하고, 판단한 뒤 `snap = st`, `t_last_decide = jiffies`로 갱신한다.
2. [ ] **delta helper** — 조건 함수들이 공통으로 쓸 구간 값 구조체 (§3)
3. [ ] **조건 후보 포팅** — 시뮬레이션의 grow 후보 G1–G5, shrink 후보 S1–S3를 각각 `pa_cond_fn` 하나로 구현한다.
   - 인덱스 0 = "항상 false" (비활성)
   - `fs.pipe-adaptive-grow`, `fs.pipe-adaptive-shrink`로 고른다 → 15쌍을 재빌드 없이 비교
4. [ ] **크기 결정 규칙**
   - grow가 참이면 `cur * 2`, shrink가 참이면 `cur / 2`, 둘 다 참이면 **grow 우선**
   - idle catch-up (lazy shrink): `idle = jiffies - last_active`가 idle 기준을 넘으면 `k = idle / idle기준`만큼 `cur >> k`로 한 번에 줄인다
   - 결과는 **항상 2의 거듭제곱**이어야 한다 (5.4 ring이 `& (buffers-1)`로 인덱싱하기 때문)
   - min/max 범위 clamp는 하지 않는다. 그건 [4]가 판단한다
5. [ ] **임계값 sysctl** — 조건마다 임계값을 sysctl로 따로 만들지 말고, 정수 배열 `fs.pipe-adaptive-params`(예: 4칸, `proc_dointvec`) 하나로 둔다. 조건 함수가 `params[i]`를 읽는다
6. [ ] **테스트용 정책 (먼저 납품)** — 인덱스 99 = 오실레이터 (window마다 grow/shrink를 번갈아 반환)
   - [3] resize와 [4] 제약이 실제 정책 없이도 테스트할 수 있게 **가장 먼저** 만들어 넘긴다
7. [ ] 커널 실험 (§5) 후 상위 조건쌍 2–3개를 선정하고 결과를 보고

---

## 2. 수정할 파일

| 파일 | 내용 |
|---|---|
| `fs/pipe_adapt.c` | `pipe_adapt_decide()`, delta helper, `grow_conds[]`, `shrink_conds[]`, 오실레이터, 정책 sysctl 등록 |
| `include/linux/pipe_adapt.h` | delta 구조체, sysctl 변수 extern (필요하면) |

`fs/pipe.c`는 고치지 않는다.

---

## 3. 이전 단계에서 받는 정보 (입력)

```c
unsigned int pipe_adapt_decide(struct pipe_inode_info *p, struct pipe_adapt_state *s);
```

| 출처 | 값 | 비고 |
|---|---|---|
| [1] `s->st` | 누적 stats (bytes, full/empty 대기 횟수·ns, eagain, last_full, last_active) | 읽기 전용 |
| [1] `s->st.occ_max` | 이번 window 최대 점유 | decide 후 tick이 리셋 |
| 본인 소유 `s->snap`, `s->t_last_decide` | 직전 window 시점 | 본인이 갱신 |
| `p->buffers` | 현재 슬롯 수 | 읽기 전용 |
| `p->nrbufs` | 현재 점유 슬롯 수 | 읽기 전용 |
| sysctl | grow/shrink 인덱스, window-ms, params[] | |

**추상화: 조건 함수는 아래 구조체만 본다.** 어떤 조건이 채택되든 이 모양은 바뀌지 않는다.

```c
struct pa_delta {                 /* 이번 window 값 (st - snap) */
	u64 bytes_in, bytes_out;
	u64 full_wait_ns, empty_wait_ns;
	u32 full_waits, empty_waits, eagain;
	u32 occ_max;
	u32 elapsed_ms;               /* 이번 window 실제 길이 */
	u32 idle_ms;                  /* jiffies - last_active */
	unsigned int cur_slots, occ_now;
};
typedef bool (*pa_cond_fn)(const struct pa_delta *d, const int *params);
```

> README §4의 시그니처 `(pipe, state)`를 `(delta, params)`로 바꾸는 제안이다. 조건 함수가 pipe 내부를 직접 만지지 못하게 막고, 같은 함수를 유저스페이스 시뮬레이터에서도 그대로 컴파일할 수 있게 하기 위해서다. 채택하면 README를 갱신한다.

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
- shrink 요청이 현재 점유보다 작아서 EBUSY가 날 수 있어도 그대로 낸다. 거절 횟수는 [3]이 센다 (1차 범위 결정).
- debugfs `decide_count`를 window가 지나 실제로 판단한 경우에만 증가시킨다.

---

## 5. 실험

### 5-1. 시뮬레이션 → 커널 이식 확인
- Python 시뮬레이션에서 가장 좋았던 G2, G3를 먼저 포팅한다.
- [1]이 넘겨주는 실측 trace(선택)를 시뮬레이터에 넣었을 때 판단 순서와 커널 판단 순서가 같은지 확인한다 (debug 덤프 비교).

### 5-2. 조건쌍 선별 (KVM, `config-perf`, [5]의 벤치 하네스 사용)

| 변수 | 수준 |
|---|---|
| 조건쌍 | grow 5 × shrink 3 = 15 (+ 고정 64 KiB, 고정 1 MiB 기준선) |
| 워크로드 | [5]의 W1–W6 |
| 반복 | 쌍 × 워크로드마다 10회, 중앙값 |

**지표** (README §0과 동일)
1. 1 MiB 대비 처리량 비율 (주 지표의 조건: X% 이상)
2. 시간 평균 예약 슬롯 수, 최대 예약 슬롯 수
3. resize 횟수 (진동 여부), `ebusy_count`

**선별 규칙**: 1번에서 X%를 만족하는 쌍 중 2번이 가장 작은 쌍. X를 정하기 전이라면 1번과 2번의 Pareto front를 보고한다.

### 5-3. 민감도
상위 2–3쌍에 대해 window 50/100/200 ms, params ±50%를 바꿔 보고, 결과가 안정적인지 확인한다.

### 결과물
`tools/adapt/bench/results/policy-*.csv`와 요약 표 (쌍별 처리량 비율 / 평균 예약 / resize 횟수).

---

## 6. 완료 기준

- [ ] 오실레이터 정책이 `main`에 들어가 [3]·[4]가 테스트에 쓰고 있음
- [ ] 15쌍 전부 sysctl로 선택 가능, `run_qemu_test.sh` 통과
- [ ] 5-2 결과표와 선정한 쌍, 그 근거를 보고

---

## 7. 주의 사항

- 커널에는 **부동소수점이 없다**. 비율은 정수로 계산한다 (예: `full_wait_ns * 100 / (elapsed_ms * 1000000)` → 퍼센트).
- u64 나눗셈은 `div64_u64()`를 쓴다. 나눗셈은 window가 지났을 때만 수행한다 (hot path 아님).
- jiffies를 비교할 때는 `time_after()`를 쓴다 (wrap 대비).
- decide 안에서 `p->bufs`를 만지거나, sleep하거나, 락을 잡지 않는다.
- grow와 shrink가 window마다 번갈아 나오는 진동이 보이면, 1차 대응은 "grow 후 N window 동안 shrink 금지"(cooldown, params 한 칸)로 한다.

## 8. 다른 담당과 합의할 것

- [1]: 조건 후보가 쓰는 신호가 §3 목록에 다 있는지 (없으면 [1]에 이벤트 추가를 요청)
- [4]: grow를 요청했는데 budget 때문에 불허되면 정책 상태(cooldown 등)를 어떻게 할지
- [5]: 워크로드 목록과 결과 CSV 형식
- 팀: §3의 조건 함수 시그니처 변경안 채택 여부
