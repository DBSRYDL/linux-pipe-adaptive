# Handoff 5 — 평가 장치

> **C안 통합 변경 (현재 브랜치)**: `pipe_adapt_allowed(p, original_target)`는 clamp 후의 목표로 사전 판단한다. `pipe_adapt_resize_locked(p, original_target)`가 범위 재계산 및 원자적 예산 최종 검사를 수행한다. [4]는 pipe/UID 계정을 바꾸지 않으며 [3]만 예약·복구·축소 성공 후 차감한다. 부분 shrink는 1차에 포함한다. 아래 예전의 race 허용/EBUSY-only 설명은 이 계약으로 대체한다. 상세: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

| 항목 | 내용 |
|---|---|
| 담당 | 이윤교 (resize [3]도 담당 — `3-resize.md` 참고) |
| 브랜치 | `feat/eval-bench` (예전 `feat/eval`은 PR #7의 공용 runner와 겹쳐 쓰지 않는다) |
| 시작 조건 | **지금 바로 가능** — baseline은 vanilla 5.4.214로 잰다. stub을 기다릴 필요 없음 |
| 앞 단계 | [1]–[4] 전체 (sysctl로 제어, debugfs로 관측) |
| 뒤 단계 | [2] 정책 선별, 최종 보고서 |

```
[1]─▶[2]─▶[4]─▶[3] ──debugfs 카운터──▶ [5 평가] ──결과 CSV·표──▶ [2] 조건 선별 / 보고서
                                          ▲ 여기
```

> 세부 수치(임계값, 주 지표의 X, min/max)는 모두 **baseline 측정 후 확정**한다 (11/11 결정). 그래서 [5]의 baseline이 전체 일정의 선행 조건이다.

> **11/30 갱신**: 도구(§1의 1–4)를 `tools/adapt/bench/`에 구현했다. 사용법과 워크로드의 정확한 수치는 `tools/adapt/bench/README.md`가 기준이다. #14에서 정한 대로 아래가 처음 계획과 다르다.
> - 워크로드·sampler를 `pipebench.c` 하나로 합쳤다. 실행마다 직전 `total_slots`를 빼야 해서 표본을 뜨는 쪽과 pipe를 만드는 쪽이 같은 프로세스인 편이 단순하다.
> - W6의 1 MiB 기준선은 LD_PRELOAD shim(`fixsz.c`)이나 `init-slots` 대신 `pipebench exec`가 pipe를 직접 만들어 두 프로그램을 잇는다. 공용 initramfs의 BusyBox가 static이라 shim이 걸리지 않는다.
> - CSV에 `variant`, `pin` 컬럼이 들어갔고, 합의한 16개 뒤에 5개를 덧붙였다.
> - VM은 `-smp 4,sockets=4,cores=1,threads=1`이다. ACPI가 꺼진 게스트라 소켓을 명시해야 CPU 4개가 잡힌다.
> - W3는 writer 쪽 burst이고, pipesim의 A·D를 W3-A·W3-D로 같이 둔다 ([2] 동의).
> - 최댓값은 `peak_total_slots`가 아니라 10 ms 표본의 최댓값이다 (`peak_total_slots`는 부팅 후 최댓값이고 읽기 전용).
>
> 측정(§1의 5–7)은 아직이다. KVM이 되는 장비에서 돌려 #14에 올린다.

---

## 1. 해야 할 일

1. [x] **측정 환경 구축** (KVM QEMU + `config-perf`, §5-1) — `run_bench.sh`
2. [x] **워크로드 W1–W6 구현** (`tools/adapt/bench/`, C, static 링크) — §5-2
3. [x] **sampler**: 실행 중 10 ms마다 debugfs `total_slots`를 읽고, 시작/종료 시 모든 카운터를 스냅샷 → CSV
4. [x] **runner 스크립트**: (설정 × 워크로드 × 반복)을 자동 실행 → `results/*.csv`
5. [ ] **baseline 측정** (vanilla 커널): 고정 64 KiB, 고정 1 MiB → **X 값과 세부 수치 제안의 근거 자료를 팀에 공유**
6. [ ] [2]의 조건쌍 15개 선별 실험 지원 (하네스 제공, 실행 분담은 [2]와 협의)
7. [ ] 최종 비교 (64 KiB / 1 MiB / adaptive 상위 쌍) 및 그래프

---

## 2. 수정할 파일

커널 코드는 고치지 않는다.

| 경로 | 내용 |
|---|---|
| `tools/adapt/bench/pipebench.c` | 워크로드 W1–W6, debugfs 표본, CSV 한 줄 출력 |
| `tools/adapt/bench/plan.py`, `init` | 한 번의 부팅에서 실행할 목록과 그것을 실행하는 게스트 init |
| `tools/adapt/bench/run_bench.sh` | runner |
| `tools/adapt/bench/analyze.py` | 로그 → CSV, CSV → 요약 표 (그래프는 최종 비교 때 추가) |
| `tools/adapt/bench/results/` | 결과 (용량이 크면 요약본만 commit) |
| `tools/adapt/tests/test_bench_tools.py` | plan·parser 단위 테스트 |

---

## 3. 이전 단계에서 받는 정보 (입력)

[5]는 커널 내부 함수를 부르지 않는다. **sysctl(제어)과 debugfs(관측)만** 쓴다. 이게 평가 쪽 추상화 경계다.

### 제어 (`/proc/sys/fs/`)

| sysctl | 제공 | 용도 |
|---|---|---|
| `pipe-adaptive` | [1] stub | on/off |
| `pipe-adaptive-grow`, `-shrink` | [2] | 조건쌍 선택 |
| `pipe-adaptive-window-ms`, `-params` | [2] | 민감도 실험 |
| `pipe-adaptive-min-slots`, `-max-slots` | [4] | 범위 |
| `pipe-adaptive-init-slots` | [4] (제안) | 초기 크기, 1 MiB 기준선 |
| `pipe-adaptive-debug` | [1] (권장) | pipe별 stats 덤프 |

### 관측 (`/sys/kernel/debug/pipe_adapt/`)

| 카운터 | 제공 | 지표 |
|---|---|---|
| `total_slots`, `peak_total_slots` | [3] | **예약 용량 (주 지표)** |
| `grow_count`, `shrink_count`, `resize_ns_total` | [3] | resize 빈도·비용 |
| `ebusy_count`, `enomem_count` | [3] | 1차 범위 밖 상황의 빈도 → 2차 범위 결정 |
| `denied_range`, `denied_budget` | [4] | 제약 개입 빈도 |
| `decide_count` | [2] | 정책 판단 횟수 |

카운터 이름이 바뀌면 [5]의 sampler가 깨진다. 이름은 각 담당이 README §7과 일치시키고, 바꿀 때는 [5]에 알려야 한다.

---

## 4. 다음 단계로 넘기는 정보 (출력)

| 산출물 | 받는 쪽 | 형식 |
|---|---|---|
| baseline 결과 + X·임계값 제안 근거 | 팀 전체 | 표 + 짧은 메모 |
| 조건쌍별 결과 | [2] | `results/policy-<grow>-<shrink>.csv` |
| 최종 비교 그래프 | 보고서 | PNG/SVG |

**CSV 공통 컬럼**
```
config, workload, rep, throughput_MBps, rtt_p50_us, rtt_p99_us,
reserved_avg_slots, reserved_peak_slots, grow, shrink, ebusy, denied, decide, resize_ns
```

---

## 5. 실험 설계

### 5-1. 측정 환경

| 항목 | 설정 |
|---|---|
| 커널 | `config-perf` (KASAN·lockdep 끔 — 켜면 측정값 무의미) |
| VM | KVM QEMU, `-smp 4 -m 4G -enable-kvm -cpu host` |
| 호스트 | CPU governor `performance`, turbo 끔, QEMU를 `taskset`으로 고정 코어에 pinning, 측정 중 다른 작업 금지 |
| 게스트 | writer·reader를 `taskset`으로 **같은 코어 / 다른 코어** 두 조건 모두 측정 (pipe 성능은 코어 배치에 크게 좌우됨) |
| 반복 | warm-up 2회 + 측정 10회. 중앙값과 IQR 보고 |
| 기록 | 커널 commit hash, sysctl 전체 값, 호스트 정보를 결과 CSV 헤더에 |

### 5-2. 워크로드

| ID | 내용 | 무엇을 보는가 |
|---|---|---|
| W1 | 대용량 스트리밍: 1 GiB, write 블록 4 KiB / 64 KiB / 1 MiB | grow 효과 (1 MiB와의 격차) |
| W2 | 느린 consumer: reader가 블록마다 계산 지연 | 버퍼가 커봐야 소용없는 경우 → grow를 참아야 함 |
| W3 | burst: 짧은 대량 쓰기 후 휴지 반복 | grow 후 shrink, 진동 여부 |
| W4 | 작은 메시지 ping-pong (1 B / 512 B) | 지연 시간 p50/p99 — 작은 버퍼가 손해 보지 않는지 |
| W5 | 다수 pipe: 1000개 생성, 각 pipe에 burst 1회 후 대부분 idle, 소수만 계속 활동 | **예약 용량 절감 (주 지표)** + lazy shrink의 한계 |
| W6 | 실제 pipeline: `tar cf - <dir> \| gzip > /dev/null`, `cat bigfile \| sort > /dev/null` | 현실 프로그램 |

> **W5에서 꼭 확인할 것**: lazy shrink는 다음 I/O가 있어야 동작한다. burst 후 완전히 멈춘 pipe는 커진 크기로 남는다. 이 양(예약이 남아 있는 슬롯 수)을 따로 보고해야 2차에 타이머 shrink가 필요한지 판단할 수 있다.

### 5-3. 비교 설정

| 설정 | 방법 |
|---|---|
| 고정 64 KiB | `pipe-adaptive=0` (vanilla 기본값) |
| 고정 1 MiB | W1–W5: 벤치가 직접 `F_SETPIPE_SZ(1 MiB)` 호출 / W6: `init-slots=256`(채택 시) 또는 **LD_PRELOAD shim** (`pipe()`·`pipe2()`를 가로채 F_SETPIPE_SZ 호출 — 커널 수정 없이 동작, 동적 링크 프로그램에만 적용됨) |
| adaptive | `pipe-adaptive=1` + 조건쌍 |

baseline 두 설정은 **vanilla 커널(stub 이전)과 stub 커널 둘 다**에서 재서, hook 자체의 비용이 섞이지 않았는지 확인한다.

### 5-4. 지표 정의

| 지표 | 정의 |
|---|---|
| 처리량 | 전송 바이트 / 경과 시간 (W1–W3, W6) |
| 지연 | 왕복 시간 p50·p99 (W4) |
| 시간 평균 예약 | 10 ms 샘플한 `total_slots` 평균 × 4 KiB |
| 최대 예약 | `peak_total_slots` × 4 KiB |
| 실제 점유 메모리 (선택) | 데이터가 들어 있는 슬롯 수. 지금 카운터가 없음 → 필요하면 [1]에 percpu 카운터를 요청. 예약 용량과 실제 메모리는 다르다는 점을 보고서에 명시 (`3-resize.md` §7) |
| 오버헤드 | `resize_ns_total`, `decide_count`, 5-3의 vanilla 대 stub 비교 |

**주 지표 판정** (README §0): 1 MiB 대비 처리량이 X% 이상이면서 예약을 얼마나 줄였는가. X는 baseline에서 64 KiB와 1 MiB의 격차를 보고 제안한다.

---

## 6. 완료 기준

- [x] `run_bench.sh <config> <workload>` 한 줄로 CSV가 생성됨 (`run_bench.sh baseline --only W1`, `run_bench.sh pair --grow 2 --shrink 1`)
- [ ] vanilla baseline (64 KiB / 1 MiB × W1–W6) 결과와 X 제안을 공유
- [x] [2]가 하네스를 써서 15쌍 실험을 돌릴 수 있음 (`run_bench.sh policy` 또는 쌍마다 `pair`)
- [ ] 최종 비교 표·그래프

---

## 7. 주의 사항

- QEMU(TCG, KVM 없이)로 잰 숫자는 쓰지 않는다. 기능 확인용일 뿐이다.
- 같은 비교 안에서는 반드시 같은 VM, 같은 pinning, 같은 config로 측정한다. 서로 다른 환경의 절대값은 섞지 않는다.
- W6의 `gzip`·`sort`는 CPU 병목이라 pipe 크기 효과가 작게 나올 수 있다. 이건 정상적인 결과이고, 보고서에 "현실에서는 효과가 제한적"이라는 근거로 쓴다.
- resize와 평가를 같은 사람이 맡으므로, resize 버그가 평가 결과를 오염시키지 않게 평가는 **`main`에 merge된 커널로만** 돌린다.

## 8. 다른 담당과 합의할 것

| 상대 | 내용 | 상태 |
|---|---|---|
| [3]·[4]·[2] | debugfs 카운터와 sysctl 이름 | README §7 기준으로 구현. 이름이 바뀌면 `pipebench.c`의 `read_counters()`와 `plan.py`의 `configs()`를 고친다 |
| [4] | `init-slots` | 필요 없음. `pipebench exec`로 해결 (#14) |
| [4]·[2] | W5의 `pipe-user-pages-soft` | 제안대로 구현: 0으로 푼 실행이 주 결과, 기본값 실행은 `-softdef` (#14, 답 대기) |
| [1] | debug 덤프 CSV 형식 | 합의 (#4). [5]는 debug를 켠 실행의 성능 숫자를 쓰지 않는다 |
| [2] | W3-A·W3-D | 합의 (#14) |
| [2] | CSV 컬럼, 15쌍 실험 실행 분담 | #14, 답 대기 |

## 9. 2차 실험 — 전체 측정 전에 남은 일과 실행 절차 (12/01)

계획 전체는 [`PLAN.md`](../PLAN.md). 기준·워크로드는 [#22](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/22)·[#23](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/23)에서 확정했다.

### 9-1. 남은 일

| 할 일 | 끝난 기준 | 링크 |
|---|---|---|
| PR #21 merge | `main` 반영 (12/01 approve) | [PR #21](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/21) |
| PR #26 구간별 shrink 지표 수정 + merge | 한가한 구간마다 시작 크기, 16 slot 도달 시간(미도달이면 표시와 그 구간의 끝 크기), slot × 초가 CSV 컬럼에 남는다. base를 `main`으로 바꾼 뒤 merge | [PR #26](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/26) 리뷰, [#22](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/22) |
| CSV `#` 줄에 window·params 값 | 지금은 `plan=`에 직접 준 인자만 남아, 기본값(100 ms, `0 0 0 0`)으로 돈 실행에는 두 값이 없다. `# window_ms=`, `# params=`가 모든 조건쌍 CSV에 남는다 ([4], #23 B-4) | [#23](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/23) |

### 9-2. 실행 절차

1. **커널**: [1] 시간 신호 PR과 [2] G5 수정([PR #25](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/25))이 모두 merge된 뒤의 `main` commit 하나로 모든 실행을 한다. vanilla `6a0d8f94f`는 hook 비용 ①의 비교 대상으로만 쓴다 (`--src`).
2. **단계 2 스모크** (PLAN.md 단계 2): (a) G3·G4 grow ≥ 1 (G3의 W3-A grow는 KVM에서만 판단한다 (TCG에서는 pipe가 차지 않음, PR #27)), (b) W3-burst·W5에서 고정 64 KiB ≠ 고정 1 MiB (#23에서 KVM 확인됨), (c) W3-E에서 S1–S3 중 하나 이상이 shrink, 한가한 구간 `full_waits` = 0, (d) G5가 tar\|gzip에서 되돌림. **넷 모두 통과해야 단계 4를 시작한다.**
3. **단계 4 실행 목록** (이 순서로, 같은 호스트·같은 pinning):
   1. `run_bench.sh baseline` — main, 고정 64 KiB·1 MiB
   2. `run_bench.sh baseline --src <vanilla 트리>` — hook 비용 ①
   3. `run_bench.sh policy` — 15쌍
   4. `run_bench.sh pair --grow 3 --shrink 1 --min-slots 16 --max-slots 16` — hook 비용 ②. 결과에서 `decide` > 0, grow = shrink = 0을 확인
4. **재현성**: 차이가 큰 세 경우(W1 64 KiB·1 MiB 블록 다른 코어, W3-A)와 W6를 **다른 부팅에서** `--tag`를 붙여 한 번 더 잰다. 같은 tag의 baseline과만 비교된다. 다시 잴 설정은 첫 전체 측정 결과로 기계적으로 정한다:
   - 고정 64 KiB, 고정 1 MiB
   - 조건쌍 중 **#22 처리량 판정 대상 하나라도 고정 1 MiB의 80% 이상**이거나, **W2 또는 W6의 시간 평균 예약이 80 slot 이하**인 쌍 전부 (통과한 쌍과 기준에 가까웠던 쌍)
5. **모든 CSV의 `#` 줄**에 있어야 하는 것: 커널 SHA(`kernel_commit`, `kernel_source_commit`), `workloads=3`, `min_slots`·`max_slots`, window·params, `accel=kvm`. 하나라도 없으면 그 파일은 결과로 쓰지 않는다.
6. **vCPU 고정 기록**: `--host-cpus`로 고정하고, CSV의 `host_cpus`·`host_cpu_core`·`host_cpu_maxmhz`로 P코어·E코어를 구분한다 (#23 B-5).
7. **결과 게시**: CSV는 1차(PR #20)처럼 `tools/adapt/bench/results/`(`run_bench.sh`가 쓰는 이름 그대로) PR로 올리고, 요약(`analyze.py summary`)과 #22 기준 판정은 새 이슈 "[eval] 2차 측정 결과"에 올린다. #14는 1차 이슈로 남기고, 2차 결과가 올라가면 새 이슈 링크를 남기고 닫는다.
