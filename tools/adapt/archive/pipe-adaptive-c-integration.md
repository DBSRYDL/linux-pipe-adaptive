> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# C안 인터페이스 통합 및 검증

작업 브랜치: `feat/pipe-constraints`. C안 커널 검증: 2026-11-22 (KST).
인수인계 시나리오 보강 및 공용 게스트 재검증: 2026-11-23 (KST).

PR #6의 C안에 맞춰 기존 제약 구현을 README의 공용 인터페이스로 통합했다.
`docs/readme`의 `c3f8d1d22`와 `feat/signal`의 stub `c50453ae7`을 의존성으로
포함한다. 기존 resize 담당자의 `08825f5`, `2b0b13e` 변경도 원래 저자 정보를
보존한 prerequisite으로 포함되어 있다. 이 문서는 구현 상태를 기록하며,
팀의 최종 리뷰 승인이나 main 병합을 의미하지 않는다.

## 호출 계약

```c
/* pipe->mutex held; original_target is a nonzero power of two, in slots. */
if (pipe_adapt_allowed(pipe, original_target))
        pipe_adapt_resize_locked(pipe, original_target);
```

- `allowed`는 on/off·user_set·범위·점유량을 확인하고, clamp한 실효 크기로
  생성자 UID의 soft/hard 예산을 사전 판단한다. pipe와 UID 회계는 바꾸지
  않으며, 불허 시 전역 카운터만 갱신한다. true는 예산 예약이 아니다.
- 실행 함수에는 원래 target을 전달한다. 실행 시 범위를 다시 계산하고,
  `fs/pipe.c` 공통 트랜잭션에서 증가분을 원자적으로 예약한 뒤 예산을
  최종 검사한다. 다른 pipe가 사전 판단 뒤 예산을 소비해도 초과를 허용하지
  않는다. 직접 실행 함수를 호출해도 동일한 보호를 받는다.
- 성공/보류는 0, 잘못된 입력은 -EINVAL, 최종 예산 거절은 -EPERM,
  기계적 실패는 -EBUSY/-ENOMEM이다. I/O hook은 최적화 실패로 원래
  read/write 결과를 변경하지 않는다.
- 자동 grow에는 root도 생성자 예산을 적용한다. 수동 F_SETPIPE_SZ의 기존
  capability 예외는 유지한다. 제한 0은 무제한, 제한과 같은 값은 허용한다.
- grow 실패는 예약을 복구한다. shrink는 실제 ring 교체 성공 후에만
  차감한다. 실패할 shrink의 임시 여유를 다른 pipe가 빌릴 수 없다.
- 점유 19, 현재 64, 요청 8슬롯이면 32슬롯으로 부분 축소한다. 범위나
  점유량으로 불가능하면 보류하며 요청 방향을 뒤집지 않는다.
- 성공한 F_SETPIPE_SZ는 같은 크기 지정도 user_set=true로 만든다.
  실패는 플래그를 바꾸지 않는다. dup/fork가 같은 pipe 상태를 공유한다.

## 파일 및 설정 이행

| 이전 | 현재 |
| --- | --- |
| fs/pipe_adapt_constraint.c | 제거, 공용 fs/pipe_adapt.c로 통합 |
| pipe_adapt_allowed_locked / constrain / apply_locked | allowed / resize_locked 공용 API |
| pipe-adaptive-min-pages / max-pages | pipe-adaptive-min-slots / max-slots (별칭 없음) |
| 제약 전용 adapt 상태 | 공용 stats/snap/t_last_decide/user_set 상태 |

`fs/pipe_adapt.c`에 단일 sysctl 등록, 제약·clamp·자동 실행 wrapper,
tick 및 debugfs를 둔다. `fs/pipe.c`에는 공통 ring/회계, I/O hook과 수동
opt-out을 둔다. `pipe_resize_auto_locked`는 최종 예약을 담당하는 내부
helper이며, 정책은 공용 `pipe_adapt_resize_locked`를 호출한다.

| fs sysctl | 초기값 / 허용 범위 |
| --- | --- |
| pipe-adaptive | 0 / 0 또는 1 |
| pipe-adaptive-min-slots | 2 / 1 이상의 2의 거듭제곱 |
| pipe-adaptive-max-slots | 1 MiB / PAGE_SIZE / min 이상인 2의 거듭제곱 |
| pipe-adaptive-window-ms | 100 / 1..60000 |
| pipe-adaptive-grow, pipe-adaptive-shrink | 0 / 현재 stub 후보 0 |

min/max 쓰기는 `min <= max <= pipe_max_size/PAGE_SIZE`를 검사한다.
이후 pipe-max-size가 내려가 범위가 불가능해지면 자동 요청을 보류한다.
다른 설정을 복구하거나 adaptive를 끄는 작업은 계속 가능하다. 설정은
일관된 snapshot으로 읽으며 이미 진행 중인 작업은 그 snapshot으로 끝날 수
있다. 초기값은 baseline 후 조정할 임시값이다.

debugfs `/sys/kernel/debug/pipe_adapt/`의 카운터는 atomic64다.
`denied_count = denied_range + denied_budget`이며, 사전 거절은 실행으로
진행하지 않아 같은 실패를 중복 집계하지 않는다. off/user_set/동일 크기
보류는 거절 수에 포함하지 않는다. `enomem_count`, `ebusy_count`는 자동
실행의 기계적 실패다. `grow_count`, `shrink_count`는 성공한 공통 resize
callback에서 수동/raw 변경도 집계한다. `decide_count`는 실제 결정 호출 수다.

## 재현과 결과

Linux 전체 checkout에서 [공용 실행 안내](../tools/adapt/README.md)의
의존성을 설치한 뒤 실행한다. Windows sparse checkout은 편집에 사용하고
빌드는 WSL ext4의 전체 소스에서 수행했다.

```sh
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest
python3 tools/adapt/tests/test_validate_qemu_log.py
ADAPT_BUILD=.adapt-build/perf bash tools/adapt/run_qemu_test.sh \
    --config tools/adapt/config-perf --build-only
```

환경: x86-64 Ubuntu WSL2, GCC 9.5.0, QEMU 8.2 소프트웨어 에뮬레이션,
1 GiB RAM·4 vCPU, static BusyBox initramfs.

| 검증 | 결과 |
| --- | --- |
| config-test + selftest | off/on 공용 10항목 + 제약 114항목 통과 |
| config-test + 일반 커널 | off/on 공용 10항목 + 제약 32항목 통과 |
| config-perf 일반 커널 | bzImage 빌드 통과 |
| CONFIG_SYSCTL=n | bzImage 빌드 통과 |
| 로그 검증기 | 정상/누락/중복/순서/커널 경고/거짓 성공 7개 테스트 통과 |

각 모드는 off/on에서 각각 256 MiB 패턴·체크섬 전송, F_SETPIPE_SZ 반올림,
일반 사용자 상한, full nonblocking EAGAIN, 4 writer/4 reader의 16,000개
레코드 전체 payload·exactly-once 전달을 검사한다. 제약 suite에는 기존
예산/실패 주입/경합/생명주기 검사가 포함된다. C안 추가 검사는 사전 허용 후
예산 변경 시 최종 거절·회계 복구, 동일 clamp, 불허 카운터, 단일 설정 이름,
실제 read/write tick의 grow/shrink 및 off/user_set 보존을 확인한다.

인수인계 시나리오를 추가 보강했다. 수동 128 KiB 설정 후 8회의 write/read
주기에서도 크기와 grow/shrink 카운터가 유지되는지 확인한다. 서로 다른
일반 UID에서 pipe 3개를 생성하고, 실제 오실레이터 I/O로 48슬롯에서
64슬롯 예산에 도달한 뒤 추가 grow가 거절되는지 검사한다. soft-only와
hard-only 각각에서 denied_budget 증가, 반복 I/O 중 합계 64 이하,
관측 UID 회계와 실제 용량 합계 일치, payload 보존을 확인한다. debugfs
관측은 부모(root), I/O와 pipe 생성은 setuid한 자식에서 수행한다.

selftest는 컴파일 옵션 PIPE_ADAPT_SELFTEST로만 활성화한다. 정책 index 99
오실레이터와 private ioctl 0x80..0x88은 이 빌드에서만 제공하고, 일반 커널은
index 99를 거부하며 private ioctl을 노출하지 않는다. init은 ACPI를 끈
게스트에서 `reboot -f`와 QEMU `-no-reboot`로 정상 종료한다.

host 검증기는 게스트 종료 코드, off/on 이름별 1회 결과, 연속된 TAP 및
최종 PASS 2개를 모두 요구한다. timeout, 커널 경고, sysctl 중복, 누락된
결과는 실패한다. serial 로그는 `tools/adapt/logs/`와 빌드 경로 `qemu.log`에
남긴다. 이번 로컬 증거는 `.constraint-results/c-shared-*-qemu.log`에 있다.
Linux 5.4의 오래된 host 도구에서 OpenSSL 3 deprecated API 및 linker 경고가
있었으나 빌드는 성공했고, 게스트 검사에서는 커널 경고가 검출되지 않았다.

## 팀 통합 때 남은 일

- 신호 수집은 `feat/signal` stub 상태다. `feat/signal-impl` 실험 구현은
  포함하지 않았다. 해당 담당자가 실제 수집/static-key gate를 단일 on/off
  설정에 연결해야 한다. static-key off 비용이나 성능은 이번에 검증하지 않았다.
- 실제 정책은 no-op이다. read/write 경로 검증은 selftest 오실레이터를 쓴다.
  정책 담당자의 조건 후보·임계값·snapshot/cooldown 구현이 필요하다.
- init-slots 제안, baseline 및 성능 실험은 포함하지 않았다. config-perf
  빌드 성공은 성능 결과가 아니다.
- 팀 리뷰에서 C안 호출 계약, 자동 root 예산, 공통 회계 callback, private
  opcode를 확인한다. main에는 승인받은 PR로 병합한다.

이전 day1/reliability 문서의 -pages 이름과 독립 제약 파일, 과거 측정은
당시 이력이다. 현재 계약과 실행 방법은 이 문서 및 공용 README를 따른다.
