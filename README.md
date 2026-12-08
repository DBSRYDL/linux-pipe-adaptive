# Adaptive Pipe Sizing (Linux 5.4.214)

Linux 익명 pipe의 버퍼 크기를 커널이 워크로드에 맞춰 **자동으로 키우고 줄이게** 만든 프로젝트다. 버퍼가 병목인 pipe는 키우고, 덜 쓰거나 쉬는 pipe의 예약 용량은 회수해서, 같은 UID 예산 안에서 바쁜 pipe가 그 몫을 쓰게 한다.

- **기준 커널**: Linux 5.4.214 (stable). `main`의 첫 커밋이 vanilla 5.4.214다.
- **비교 대상**: 원본 커널(고정 64 KiB), 고정 1 MiB, Adaptive
- **최종 구성**: grow **G3** + shrink **S1**, 최소 2 slot(8 KiB), 유휴 회수 1 s (v3)
- **팀**: 손의권 [1] 신호 수집 · 최성욱 [2] 결정 정책 · 이윤교 [3] resize 실행, [5] 평가 · 김대준 [4] 제약 처리

---

## 1. 결과 요약

| 항목 | 결과 |
|---|---|
| 합성 워크로드 (W1–W6) | 큰 pipe가 필요한 경우 1 MiB 고정 성능의 93–96%, 필요 없는 경우 평균 예약 용량 88–94% 절감. 긴 스트리밍은 64 KiB 고정 대비 2.37배 |
| UID 예산 재분배 (W9) | 같은 UID의 유휴·저부하 pipe가 반환한 예산으로 고부하 pipe 처리량이 원본 대비 **+50.1%** |
| 유휴 회수 단독 효과 (W9b) | 예산이 크게 모자랄 때 회수를 끈 v3 대비 +4.7% (원본 대비 +9.6%) |
| 재활성화 (W10) | 유휴 상태에서 갑자기 고부하가 오면 3초 평균 처리량이 원본의 2.3배. 단, 첫 100 ms는 원본보다 느리다 |
| 실제 프로그램 9종 | 원본 대비 −1.3% ~ +4.3%. 같은 조건에서 1 MiB 고정도 −1.6% ~ +5.2%라 큰 pipe의 이득 자체가 작다 |
| 안전성 | selftest 126개, KASAN·lockdep 커널 검사, 모든 실행의 데이터 무결성 검사 통과 |

자세한 수치와 실험 조건은 [`tools/adapt/v3/REPORT.md`](tools/adapt/v3/REPORT.md)에 있다.

---

## 2. 동작 구조

```
pipe_write / pipe_read  (pipe->mutex 보유)
   │  대기 경로: pipe_wait() 전후로 full/empty 대기 횟수·시간 기록
   ▼  함수 끝, __pipe_unlock() 직전
[1] 신호 수집   pipe_adapt_record()      누적 카운터만 갱신
   ▼  adaptive on, F_SETPIPE_SZ 미사용, window(100 ms) 경과 시에만
[2] 결정 정책   pipe_adapt_decide()      G3 / S1로 목표 slot 수 계산
   ▼
[4] 제약 처리   pipe_adapt_allowed()     min/max·점유량 clamp, UID 예산 사전 판단
   ▼  목표 ≠ 현재 크기
[3] resize 실행 pipe_adapt_resize_locked()  예산 원자적 예약 → ring 교체 → 계정 갱신
                                            grow 후 대기 writer 깨우기

유휴 회수 worker (v3, 별도 workqueue)
   idle-ms 동안 데이터가 오가지 않은 pipe를 max(min, 점유량)으로 축소 → UID 예산 즉시 반환
   다시 바빠지면 회수 직전 크기로 바로 복귀 (예산이 허락할 때)
```

- 모든 hook은 이미 `pipe->mutex`를 잡은 상태에서 돈다. 이 경로에서 락을 다시 잡지 않는다.
- `fs.pipe-adaptive=0`(기본값)이면 read/write 경로의 hook을 static key로 건너뛴다. `total_slots` 계열 카운터만 갱신한다.
- `F_SETPIPE_SZ`로 크기를 직접 정한 pipe는 자동 조정과 유휴 회수에서 제외한다.
- 유휴 회수 worker는 `pipe->mutex`를 `mutex_trylock`으로만 잡는다. 사용 중인 pipe, 가득 찬 pipe에서 writer가 잠든 경우, 파일이 없는 내부 splice pipe는 건너뛴다.

### 최종 정책 G3-S1

| 조건 | 규칙 (기본 파라미터) |
|---|---|
| **G3** (grow) | 한 window 안에서 writer 대기 시간 ≥ 2% **그리고** pipe가 비어 있던 시간 ≥ 5% → 2배 |
| **S1** (shrink) | 10 window 연속으로 최대 점유 < 용량/4 → 절반 |

- grow와 shrink가 동시에 참이면 grow. 크기가 바뀐 다음 window는 판단하지 않는다.
- I/O 없이 지나간 window는 다음 I/O 때 S1이 한 번에 반영한다. 완전히 쉬는 pipe는 유휴 회수 worker가 줄인다.
- 후보 G1–G5, S1–S3의 정의와 선정 근거는 [`tools/adapt/policy/README.md`](tools/adapt/policy/README.md)와 [`tools/adapt/handoff/2-policy.md`](tools/adapt/handoff/2-policy.md)에 있다.

---

## 3. 바뀐 커널 파일

| 파일 | 내용 |
|---|---|
| `fs/pipe_adapt.c` | 신규. 신호 처리, 정책 호출, 제약, 유휴 회수 worker, sysctl, debugfs |
| `include/linux/pipe_adapt.h` | 신규. 모듈 간 인터페이스와 pipe별 상태 |
| `include/linux/pipe_adapt_policy.h` | 신규. 정책 판단 함수. 커널과 `tools/adapt/policy/`의 테스트·시뮬레이터가 같은 코드를 컴파일한다 |
| `fs/pipe.c` | read/write·대기 hook, 생성·해제 hook, 공통 resize(`pipe_resize_locked()`)와 UID 회계, `F_SETPIPE_SZ` 시 `user_set` |
| `include/linux/pipe_fs_i.h` | `struct pipe_adapt_state adapt;` 필드 |
| `fs/Makefile` | `obj-y += pipe_adapt.o` |

시험 전용 ioctl과 실패 주입은 `KCFLAGS=-DPIPE_ADAPT_SELFTEST`로 빌드할 때만 들어간다 (`run_qemu_test.sh --selftest`).

---

## 4. 설정 (sysctl, `/proc/sys/fs/`)

| 이름 | 의미 | 기본값 |
|---|---|---|
| `pipe-adaptive` | adaptive on/off | `0` |
| `pipe-adaptive-grow` | grow 후보: `0` 끔, `1`–`5` = G1–G5 | `0` |
| `pipe-adaptive-shrink` | shrink 후보: `0` 끔, `1`–`3` = S1–S3 | `0` |
| `pipe-adaptive-params` | 정책 파라미터 4개 (`[0]`,`[1]` grow, `[2]`,`[3]` shrink, `0`이면 기본값) | `0 0 0 0` |
| `pipe-adaptive-window-ms` | 정책 판단 window (1–60000) | `100` |
| `pipe-adaptive-min-slots` / `-max-slots` | 자동 조정 하한/상한 (2의 거듭제곱, slot = 4 KiB) | `2` / `256` |
| `pipe-adaptive-idle-ms` | 이 시간 동안 I/O가 없으면 유휴 회수. `0`이면 끔 | `1000` |
| `pipe-adaptive-debug` | `1` 해제 시 pipe별 dump, `2` window마다 trace (`pipe_adapt_win:`) | `0` |

기본값은 모두 꺼져 있다. 최종 구성(G3-S1)은 다음처럼 켠다.

```sh
sysctl -w fs.pipe-adaptive-grow=3
sysctl -w fs.pipe-adaptive-shrink=1
sysctl -w fs.pipe-adaptive=1
# min-slots=2, max-slots=256, idle-ms=1000 은 기본값 그대로
```

## 5. 관측 (debugfs, `/sys/kernel/debug/pipe_adapt/`)

| 파일 | 의미 |
|---|---|
| `grow_count` / `shrink_count` | 자동 resize 성공 횟수 (수동 `F_SETPIPE_SZ` 제외) |
| `ebusy_count` | 점유 때문에 shrink가 보류된 횟수 |
| `denied_count`, `denied_range`, `denied_budget` | 불허 횟수와 사유별 내역 |
| `enomem_count` | 자동 resize 할당 실패 |
| `decide_count` | 정책 판단 횟수 |
| `total_slots` / `peak_total_slots` | 살아 있는 모든 pipe의 예약 slot 합과 최댓값 |
| `resize_ns_total` | 자동 resize에 걸린 시간 합 (ns) |
| `idle_reclaim_count` / `idle_reclaim_slots` | 유휴 회수 횟수와 반환한 slot 수 |
| `idle_scan_count` / `idle_scan_ns` / `idle_skip_busy` | worker 순회 횟수·시간, 사용 중이라 건너뛴 횟수 |
| `grow_retry_ok` | 예산 거절 뒤 성공한 grow |
| `reactivate_count` | 회수 직전 크기로 바로 복귀한 횟수 |
| `nr_pipes` | 현재 pipe 수 |
| `uid_pipe_bufs` | 읽는 프로세스 UID의 예약 slot |

---

## 6. 빌드와 테스트

리눅스 파일시스템(ext4 등)의 전체 소스 체크아웃에서 실행한다. 필요한 패키지는 [`tools/adapt/README.md`](tools/adapt/README.md)에 있다. 커널은 QEMU에서만 부팅하며, 호스트에 설치하지 않는다.

| config | 용도 |
|---|---|
| `tools/adapt/config-test` | 기능 검사. `PROVE_LOCKING`, `KASAN`, `DEBUG_ATOMIC_SLEEP` 켬 |
| `tools/adapt/config-perf` | 성능 측정. 디버그 옵션 모두 끔 |

```sh
# 빌드
cp tools/adapt/config-test .config      # 성능 측정은 config-perf
make olddefconfig
make -j"$(nproc)"

# QEMU 통합 테스트 (adaptive off/on 각각, 결과는 exit code)
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest   # 실패 주입·경합·resize 검사 포함

# 사용자 공간 테스트
make -C tools/adapt/policy test                              # 정책 단위 테스트
python3 -m unittest discover -s tools/adapt/tests -p "test_*.py"
```

통과 기준: 빌드 성공, QEMU 부팅, pipe smoke test(대용량 pipeline 무결성, `F_SETPIPE_SZ`/`F_GETPIPE_SZ`, `O_NONBLOCK` EAGAIN, 다중 reader/writer), `dmesg`에 BUG·WARNING·lockdep·KASAN 보고 없음.

### 성능 측정

- 합성 워크로드 W1–W6: [`tools/adapt/bench/README.md`](tools/adapt/bench/README.md) (`run_bench.sh`)
- v3 실험(W7–W12, W9 예산 재분배, 실제 프로그램): `tools/adapt/v3/` (`runvm.sh`, `orch2.sh`, 계획 파일은 `plans/`, 재현 스크립트는 `repro/`)
- 측정 환경: i5-1240P, KVM 게스트 4 vCPU, `config-perf`, 호스트 governor=performance·turbo 끔

---

## 7. 알려진 한계

- **작은 메시지**: 64 B 단방향 스트림은 64 KiB 고정 대비 처리량이 약 28% 낮다. v3 이전 adaptive에도 같은 차이가 있다.
- **pipe 생성·해제**: 유휴 회수용 전역 리스트 mutex 때문에 초당 생성·해제 수가 원본 대비 약 14% 낮다.
- **단일 코어의 다수 pipe**: pipe 1,000개를 같은 코어에서 돌리면 64 KiB 고정 대비 −26%.
- **재활성화 지연**: 2 slot으로 회수된 pipe가 다시 바빠지면 첫 100 ms 처리량이 낮다.
- **최소 크기**: 트래픽이 계속 있는 pipe는 S1 규칙상 4 slot 아래로 줄지 않는다. 2 slot은 유휴 회수로만 도달한다.
- splice/vmsplice/tee만으로 쓰는 pipe는 활동 시각이 갱신되지 않아 유휴로 보일 수 있다. 축소는 점유량을 지키므로 데이터는 안전하다.

---

## 8. 디렉터리와 문서

```
fs/pipe_adapt.c, fs/pipe.c          커널 구현
include/linux/pipe_adapt*.h         인터페이스·정책
tools/adapt/
├── README.md                       QEMU 통합 테스트 설명
├── config-test, config-perf        공용 .config
├── run_qemu_test.sh                QEMU 통합 테스트
├── initramfs/, tests/              게스트 init, smoke·제약·resize 테스트
├── policy/                         정책 단위 테스트, 시뮬레이터(pipesim)
├── bench/                          W1–W6 벤치마크와 1·2차 결과
├── v3/                             최종(v3) 실험 도구·결과·보고서
│   ├── REPORT.md                   최종 실험 보고
│   └── REPORT_design.md            v3 설계 감사와 커널 변경 설명
├── handoff/                        모듈별 설계·인수인계 문서 (1–5)
├── results/, archive/              이전 실험 기록 (보존용)
└── PLAN.md                         초기 계획 (보존용)
```

| 커밋 | 의미 |
|---|---|
| `6a0d8f94f` | 원본 비교 기준 커널 |
| `2bdbf48ff` | 2차 측정 커널 (v3 이전, min 16) |
| `396c0eaa3` | 최종 커널 (v3 + 내부 splice pipe 회수 제외 수정) |
