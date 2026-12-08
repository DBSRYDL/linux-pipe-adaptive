# 설계 감사와 v3 구현 (12/08 밤)

## 1. 기존(Legacy, 2bdbf48ff) 설계의 문제

| 항목 | Legacy 동작 (코드 확인) | 문제 |
|---|---|---|
| 초기 용량과 최소 용량 | 초기 용량은 커널 기본 16 slot(64 KiB). 최소 용량은 `fs.pipe-adaptive-min-slots` 로 이미 따로 있다 (기본 2). | 구조는 분리되어 있었지만, 팀 측정은 모두 min 16 으로 해서 64 KiB 미만 축소를 평가한 적이 없다. |
| 64 KiB 미만 축소 | min 을 2 로 두면 S1 이 절반씩 줄여 2 slot 까지 간다. | 결정이 read/write 끝의 tick 에서만 일어나므로, I/O 가 있어야 줄어든다. |
| 완전 유휴 pipe | I/O 가 없으면 tick 이 없고, 결정도 없다. S1 의 catch-up 은 다음 I/O 때 한꺼번에 줄인다. | 쓰지 않는 pipe 는 예약 용량과 UID 예산을 영원히 붙잡는다. |
| UID 예산 반환 | 축소 성공 시 `account_pipe_buffers()` 가 바로 반환한다 (정상). | 반환을 일으킬 축소가 유휴 pipe 에서는 일어나지 않는다. |
| 예산 거절 후 재시도 | 거절은 기록되지 않고, 다음 window 에 G3 가 다시 grow 를 요청한다. | 재시도 자체는 되지만, 거절 뒤 성공을 셀 방법이 없었다. |
| 축소 뒤 재활성화 | 2 slot 에서 256 slot 까지 window 마다 2배, 사이에 hold window 가 있다. | 2 → 256 에 7번의 grow, 약 1.4 s 이상 걸린다. |

## 2. v3 수정 (브랜치 `feat/adaptive-v3-reclaim`, 커널 커밋 `f6f0f4aba`)

바꾼 파일: `fs/pipe.c` (+5줄), `fs/pipe_adapt.c`, `include/linux/pipe_adapt.h`. 기존 resize, grow 정책, UID 회계 경로는 그대로 쓴다.

1. **유휴 회수 worker** (`pa_reclaim_work_fn`)
   - 새 sysctl `fs.pipe-adaptive-idle-ms` (기본 1000, 0 이면 끔). adaptive 가 켜져 있을 때만 돈다.
   - `system_unbound_wq` 의 delayed work 가 `idle_ms/4` (10~1000 ms) 마다 모든 pipe 를 돈다.
   - `idle_ms` 동안 데이터가 오가지 않은 pipe 를 `max(min_slots, 점유 slot 을 2의 거듭제곱으로 올린 값)` 으로 줄인다. 데이터가 남아 있으면 그만큼은 남긴다.
   - 축소는 기존 `pipe_adapt_resize_locked()` 와 같은 제약·회계 경로를 쓰므로 UID 예산이 즉시 반환된다.
   - 건너뛰는 경우: `F_SETPIPE_SZ` 를 쓴 pipe, 이미 min 인 pipe, 가득 찬 pipe 에서 writer 가 잠든 경우, pipe mutex 를 바로 못 잡는 경우(사용 중).
2. **객체 수명과 동시성**
   - pipe 는 `alloc_pipe_info()` 부터 `free_pipe_info()` 시작까지 전역 리스트에 있다. 둘 다 `pa_pipes_lock` (mutex) 를 잡고, worker 는 순회 내내 이 lock 을 잡으므로 순회 중인 pipe 는 해제될 수 없다.
   - worker 는 `pipe->mutex` 를 `mutex_trylock` 으로만 잡는다. 기다리지 않으므로 새로운 lock 순서가 생기지 않는다.
3. **재활성화**: 유휴 회수 직전 크기를 `reclaimed_from` 에 기억하고, 다음 grow 요청 때 그 크기로 바로 돌아간다 (예산이 허락할 때만, 아니면 기존처럼 2배).
4. **관측**: debugfs `pipe_adapt/` 에 `idle_reclaim_count`, `idle_reclaim_slots`, `idle_scan_count`, `idle_scan_ns`, `idle_skip_busy`, `grow_retry_ok`(예산 거절 뒤 성공한 grow), `reactivate_count`, `nr_pipes`, `uid_pipe_bufs`(읽는 프로세스 UID 의 예약 slot) 를 더했다.
5. **최소 용량**: 2 slot (8 KiB) 를 평가 기본으로 썼다. 1 slot 은 writer 와 reader 가 같은 slot 을 번갈아 써야 해서 완전히 직렬화된다. 2 slot 은 커널 기본값과 같고, 안전성 테스트를 이 값으로 통과했다.

## 3. 알려진 한계

- 전역 리스트 mutex 를 pipe 생성/해제마다 잡는다. 비용은 W12 churn 에서 잰다.
- worker 는 매 주기 모든 pipe 를 본다 (O(N)). 비용은 `idle_scan_ns` 로 잰다.
- splice/vmsplice/tee 만으로 쓰는 pipe 는 `last_active` 가 갱신되지 않아 유휴로 보일 수 있다. 축소는 점유량을 지키고 mutex 아래에서 하므로 데이터는 안전하지만, 그런 pipe 는 불필요하게 줄어들 수 있다 (미검증).
- `reclaimed_from` 은 짧은 burst 에도 예전 크기로 바로 돌아가게 한다.
- W7 (50 ms 마다 256 B): 10 s 안에 4 slot(16 KiB)에서 멈춘다 (syn-NEW 1차 측정 `slots_end=4`, `t_le8k_ms=-1`). S1 은 "최대 점유 < 용량/4" 일 때만 줄이는데, 4 slot 에서 1/4 은 1 slot 이고 메시지 하나가 1 slot 을 차지하므로 조건이 성립하지 않는다. 메시지가 계속 오면 유휴 회수(1000 ms 무 I/O)도 일어나지 않는다. 즉 트래픽이 있는 pipe 는 S1 로 4 slot 아래로 가지 않는다. 2 slot 은 완전 유휴 회수로만 도달한다.

## 4. 측정 도구 버그 (12/08 01:25 발견, 고침)

- `pbnew` 의 W9/W10/W11/SMALL 처리량은 "틱 수 × 명목 시간"(예: 150 틱 × 100 ms = 15 s)으로 나눴다. busy pipe 100개(W9b)처럼 CPU 가 꽉 차면 측정 스레드가 늦게 깨어 실제 경과 시간이 명목보다 훨씬 길어지고, 처리량이 부풀려진다. syn-NEW 1차의 W9b `busy_mbps=313107.4` 가 그 예다 (4 vCPU 로 불가능한 값).
- 고친 판: 실제 경과 시간(`now_ns`)으로 나누고, `elapsed_ms`, `tick_late_max_ms`, V3TL 의 `t_real_ms` 를 같이 남긴다. 큐 항목 `pbnew-fix` 가 QEMU 가 없을 때 다시 빌드하고, `syn-NEW-redo` 가 syn-NEW 를 고친 도구로 다시 잰다 (1차 결과는 `results/_pbnew-v1/` 로 옮김).
- syn-NEW 1차의 W9(busy 2) 값은 측정 스레드 지연이 작아 영향이 작을 것으로 보지만, 보고서에는 다시 잰 값만 쓴다.
- 확인 (고친 도구, syn-NEW 2차): W9b rep1 `elapsed_ms=781005`, `tick_late_max_ms=766005`, `busy_mbps=6356.7`. 명목 15 s 짜리가 실제 781 s 걸렸고, 처리량은 다른 W9 값(6,300~6,760 MB/s)과 같은 수준이 되었다. busy 2 인 W9 는 `tick_late_max_ms` 4~5 로 영향이 없었다. W9b 의 시간축(타임라인)은 측정 스레드가 굶어서 해석하지 않는다.

## 5. v3 커널 버그와 수정 (12/08 13:20)

- 증상: 실제 워크로드 A 재측정(realA-new2, 커널 f6f0f4aba, G3/G4-S1-m2)에서 09:41 부터 게스트가 멈추고, 63 s 마다 `rcu_sched self-detected stall` 이 찍혔다. 스택은 `do_sendfile → do_splice_direct → splice_direct_to_actor → generic_file_splice_read → shmem_file_read_iter`. 로그는 `~/lpa-v3/real2/logs/_hung/` 에 있다.
- 원인: `splice_direct_to_actor()` 의 태스크별 내부 pipe(`current->splice_pipe`)는 `pipe->mutex` 없이 채우고 비운다. 유휴 회수 worker 는 `mutex_trylock` 이 성공하고, 이 pipe 의 마지막 활동 시각은 갱신되지 않으므로 유휴로 보고 크기를 바꿨다. 전송 도중 `buffers` 가 바뀌어 ITER_PIPE 반복자가 깨졌다. Legacy 는 read/write 경로의 tick 에서만 크기를 바꿔 이 pipe 를 건드리지 않는다.
- 수정: 커밋 `396c0eaa3`. 파일이 없는 pipe(`!pipe->files`, 내부 splice pipe)는 유휴 회수에서 뺀다. 같은 config, gcc-11 로 빌드해 실제 워크로드 New 를 다시 잰다.
- 합성(W7–W12), W9-H0, 혼합 D, W1–W6 의 New 값은 f6f0f4aba 로 잰 것이다. 그 실험들은 내부 splice pipe 를 쓰지 않았거나 멈추지 않았다. 수정은 내부 splice pipe 만 건너뛰게 하므로 그 값에 영향이 없다고 보지만, 수정 커널로 다시 재지는 않았다. KASAN/lockdep 검사도 수정 커널로는 다시 하지 않았다.
- 3장의 "splice 만으로 쓰는 pipe 가 유휴로 보일 수 있다 (미검증)" 는 사용자 pipe 에서는 mutex 로 안전하지만, 내부 splice pipe 에서는 실제 버그였다.
