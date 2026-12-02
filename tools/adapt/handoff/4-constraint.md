# Handoff 4 — 제약 처리와 공용 QEMU 인프라 (C안)

담당: 김대준. 작업 브랜치: `feat/pipe-constraints`.
PR #6 합의 문서와 `feat/signal` stub을 의존성으로 포함한다.
팀 최종 리뷰·정책 및 신호 수집 구현 병합은 별도다.

## 입력과 책임

```c
bool pipe_adapt_allowed(struct pipe_inode_info *p, unsigned int original_target);
int pipe_adapt_resize_locked(struct pipe_inode_info *p, unsigned int original_target);
```

두 함수 모두 `pipe->mutex` 보유 상태에서 호출한다. 단위는 슬롯 수이며
입력은 0이 아닌 2의 거듭제곱이다. 정책은 원하는 크기를 전달한다.

1. allowed는 on/off와 user_set을 확인하고 target을 범위·점유량 안으로
   clamp한 **실효 크기**로 사전 판단한다. 범위 밖 원래 target도 조정 후
   실현 가능하면 허용한다. 확장·축소의 방향은 뒤집지 않는다.
2. [4]는 pipe 상태나 UID 계정을 바꾸지 않는다. 전역 불허 카운터만
   갱신한다. true는 예약이 아니며 최종 성공을 보장하지 않는다.
3. resize에 **원래 target을 그대로** 넘긴다. 실행 함수가 크기를 다시
   조정하고 [3] 공통 helper로 grow 증가분을 원자적으로 예약한 후 제한을
   최종 검사한다. 예전의 판단-갱신 사이 race 허용은 폐기한다.
4. grow 거절·실패는 예약 복구, shrink는 실제 ring 교체 성공 후에만 차감.
   다른 pipe가 실패한 축소의 임시 예산을 빌릴 수 없어야 한다.

회계는 `fs/pipe.c` [3] 공통 트랜잭션만 변경한다. 자동 grow는 root에도
soft/hard 제한을 적용하고, 기존 수동 설정 capability 예외는 유지한다.
예산은 현재 호출자가 아닌 생성자 `p->user` 소유다. 제한 0은 무제한이며
정확히 제한값에 도달하는 것은 허용한다.

## 사용자 보호와 크기 범위

- 성공한 F_SETPIPE_SZ는 같은 크기 지정도 포함해 user_set=true. 실패는
  기존 플래그를 유지한다. dup/fork의 FD가 같은 상태를 공유한다.
- min/max-slots는 2의 거듭제곱, `1 ≤ min ≤ max ≤ pipe_max_size/PAGE_SIZE`.
- 임시 기본값은 min=2, max=1 MiB/PAGE_SIZE. baseline 후 조정 가능.
- pipe-max-size가 나중에 내려가 유효 범위가 없으면 보류한다. 설정 변경은
  snapshot 의미이며 기존 pipe를 순회하거나 강제 변경하지 않는다.
- 점유 19슬롯, 현재 64, target=8이면 범위 안에서 32로 부분 축소한다.
- 통계 reset 때 user_set과 selftest completion을 memset으로 지우지 않는다.
  pipe_adapt_init은 생성 시에만 호출한다.

## 배치와 공용 흐름

- `fs/pipe_adapt.c`: 공용 tick·정책/신호 stub·제약 판단·clamp·자동 실행
  wrapper, 단일 sysctl 테이블과 atomic64 debugfs 카운터.
- `fs/pipe.c`: I/O/초기화 hook, ring·공통 회계, F_SETPIPE_SZ 보호.
  실패 주입·ioctl은 PIPE_ADAPT_SELFTEST 전용.
- `pipe_adapt.h`: stats/snap/t_last_decide/user_set 공용 상태 정의 한 곳.
- `pipe_adapt_constraint.c`, 중복 sysctl, `-pages` 별칭은 제거한다.

tick은 decide → allowed → resize를 호출하며 최적화 실패로 I/O 반환값을
바꾸지 않는다. 실제 신호·정책 알고리즘은 아직 stub이다. selftest index=99
오실레이터만 실제 read/write hook 경로를 검증하기 위해 제공한다.

## 관측

`/sys/kernel/debug/pipe_adapt/`:

- grow_count/shrink_count: 자동 경로에서 성공한 크기 변경만. 수동·raw 제외.
- denied_count = denied_range + denied_budget.
- denied_range: 형식·범위상 불가능한 요청. off/user_set/동일 크기·방향 경계 유지는 제외.
- denied_budget: 사전 거절 또는 최종 예약 거절을 각각 1회 기록.
  사전 거절은 뒤 단계로 진행하지 않아 동일 거절의 중복 집계가 없다.
- ebusy_count: 점유로 막힌 자동 shrink(사전 판단 포함). enomem_count: 자동 실행의 할당 오류.
- decide_count: window가 지나 실제 결정 함수를 호출한 횟수.

## 공용 검증

```sh
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest
```

- config-test/perf는 x86_64_defconfig 기반 전체 config이며 test만 디버그
  3종을 켠다. DEBUG_FS는 둘 다 유지한다.
- static BusyBox initramfs, off/on 각각 256 MiB 전송·수동 설정·일반 사용자
  상한·EAGAIN·4 writer/4 reader 검증.
- 제약/UID 예산/강제 ENOMEM/pause 경합/생명주기/실제 tick 오실레이터.
- 수동 128 KiB opt-out의 크기·카운터 보존, 일반 UID pipe 3개의 오실레이터
  soft/hard 예산·denied_budget·반복 I/O payload 보존을 포함한다.
- 결과 누락·중복·게스트 비정상 종료·커널 경고·sysctl 중복은 실패.
- 상세 실행·로그·남은 팀 검토: `tools/adapt/archive/pipe-adaptive-c-integration.md`.

## 남은 협의

- [1]: 실험 stats/static-key 구현을 합칠 때 단일 on/off 설정과 수집 gate 연결.
- [2]: 실제 조건 후보·임계값·snapshot/cooldown. 현재 0과 selftest 99만 제공.
- [3]: 공통 회계와 note_resize callback 유지, 예약 용량·비용 관측 확장.
- [5]: baseline·성능 실험. init-slots는 아직 제안이며 구현하지 않음.
- 팀: C안·root 예산 의미·private opcode 최종 리뷰. main은 승인 PR로만 병합.


## 2026-11-24 PR #7 review follow-up (#8, #9)

- `grow_count` / `shrink_count` count successful automatic capacity changes only.
  Raw resize and F_SETPIPE_SZ still invoke the occupancy correction hook, but
  never increment these automatic counters. Partial shrink is a success.
- A directional min/max boundary is a keep (no denied counter). Occupancy that
  prevents shrink increments `ebusy_count`; malformed/infeasible ranges increment
  `denied_range`. `allowed()` remains advisory; actual capacity is authoritative.
- [4] adds cheap enabled/user_set/window tick gates before the global config
  snapshot, with full locked-snapshot revalidation. [1] owns the later static-key
  wrappers and enabled sysctl transition under the sysctl mutex, outside the
  config spinlock. Total/peak slot accounting must stay active while disabled.
- Preserve zero `t_last_decide` initialization: PR #12 uses it for first-window
  snapshot establishment. Do not apply the older initialize-to-jiffies proposal.
- Experimental policy range: min=16/max=256. Current default min=2 stays temporary
  until baseline results decide the final default; shrinking a current capacity
  below a newly raised minimum does not reverse into a grow.
- `bash tools/adapt/run_qemu_test.sh --perf --selftest` enables debug-free guest
  smoke runs for [3]. This is separate from both required debug merge runs and
  provides no hardware/KVM performance claim. Production has no index-99 policy.

Latest full verification: [2026-11-24 results](../results/2026-11-24/README.md).

## 2차 실험 — 전체 측정 전에 남은 일 (12/01)

계획 전체는 [`PLAN.md`](../PLAN.md). [4] 커널 제약 계약은 바꾸지 않는다 (#22, #23). 남은 것은 공용 runner `tools/adapt/run_qemu_test.sh`의 두 가지다.

| 할 일 | 끝난 기준 | 링크 |
|---|---|---|
| TCG 콘솔 flake: init의 `reboot -f`가 직렬 출력이 다 나가기 전에 재부팅해 로그가 잘림(`reboot` 앞 `sleep 2`로 4/4 PASS였음). 커널 info 메시지(`busybox (66) used greatest stack depth: …`)가 verdict 줄 중간에 끼어듦 | TCG production gate를 반복 실행해도 잘림·끼어듦으로 인한 FAIL이 없음 | [PR #13](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/13) 본문 "runner 참고" |
| SIGTTOU: `timeout … -serial stdio`에 `< /dev/null`이 없어, 터미널에서 직접 실행하면 QEMU가 멈춘 채 `ADAPT_TIMEOUT`까지 서 있음 ([5]가 `run_bench.sh`에서 같은 문제를 고침) | 터미널에서 직접 실행해도 끝까지 돈다 | [PR #21 댓글](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/21#issuecomment-7306688006) |

### 12/02 수정 및 검증

위 두 항목은 [PR #28](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/28)에서 수정했다.

- QEMU stdin을 `/dev/null`로 고정해 timeout의 별도 process group에서 터미널 제어를
  시도하지 않게 했다.
- guest는 테스트 동안 console loglevel을 5로 두어 info/debug 메시지 끼어듦을 막는다.
  WARNING/error는 console에 유지하고, 마지막에 전체 kernel ring을 다시 출력해
  host validator가 숨겨진 info 수준의 오류도 검사한다.
- 고정 sleep 대신 static `pipe_console_drain`의 `tcdrain()`으로 최종 verdict까지
  전송한 뒤 재부팅한다. drain 실패 시에는 재부팅하지 않아 host timeout으로 실패한다.

검증 환경: x86-64 WSL2, GCC 9.5, QEMU 8.2 TCG, 1 GiB/4 vCPU.
config-test의 KASAN/lockdep 및 기본 300초 guest timeout을 사용했다.

| 검사 | 결과 |
|---|---|
| production gate (일반 2회, controlling PTY 1회, info 200개 주입 1회) | 4/4 PASS. 각 공용 10 + 제약 32 및 정책/resize suite PASS |
| selftest gate | 공용 10 + 제약 126 및 정책/resize suite PASS |
| stdin 리다이렉션 없는 PTY 대조군 | QEMU stopped 상태 재현. 수정 버전은 정지 없이 exit 0, 터미널 속성 유지 |
| info 주입 | 200개 모두 최종 kernel ring dump에만 나타나며 정상 gate PASS |
| 숨긴 오류 주입 (`<6>INFO: possible ...`) | kernel ring dump에서 검출, host gate exit 1 |
| host 회귀 검사 | 28 tests PASS (tty drain 성공/실패 및 log validator 포함) |

이 결과는 기능·종료 안정성 검증이며 KVM 성능 측정은 아니다.
