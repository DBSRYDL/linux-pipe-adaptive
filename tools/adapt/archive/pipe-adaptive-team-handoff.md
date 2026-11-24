> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# 김대준 작업 공유 — C안 제약 처리와 공용 QEMU 테스트

- 작업 브랜치: `feat/pipe-constraints`
- PR: [#7 — C안 제약 처리 및 공용 QEMU 검증 인프라 통합](https://github.com/DBSRYDL/linux-pipe-adaptive/pull/7)
- 이번 PR은 공용 테스트 인프라와 제약 처리를 함께 담은 통합 PR입니다.
  팀 리뷰 후 먼저 병합하고 후속 모듈 PR의 공용 검증에 사용하면 됩니다.

## 완료한 작업

### 제약 처리와 공용 인터페이스

- README의 C안에 맞춰 `pipe_adapt_allowed(p, original_target)`와
  `pipe_adapt_resize_locked(p, original_target)`를 연결했습니다.
- allowed는 범위·점유량을 clamp한 실효 크기로 사전 판단하며 pipe/UID 회계를
  바꾸지 않습니다. true는 예약이 아닙니다. 실행 함수에 원래 target을 넘기면
  다시 clamp하고 생성자 UID 예산을 원자적으로 예약·최종 확인합니다.
- grow 실패는 예약을 복구하고, shrink는 실제 ring 교체 성공 후 차감합니다.
  점유 19·현재 64·요청 8슬롯이면 32슬롯으로 부분 축소합니다.
- 성공한 F_SETPIPE_SZ는 같은 크기 지정도 user_set=true로 설정합니다.
  실패한 설정은 플래그를 바꾸지 않고, dup/fork에서도 보호가 유지됩니다.
- 자동 grow에는 root도 생성자 soft/hard 제한을 적용합니다. 기존 수동
  F_SETPIPE_SZ의 capability 예외는 유지합니다. 제한 0은 무제한입니다.
- 단일 sysctl 테이블, min/max-slots 검증, window/grow/shrink 공용 설정과
  atomic64 debugfs 카운터를 추가했습니다. 예전 -pages 이름은 제거했습니다.
- stats/snap/t_last_decide/user_set 상태는 공용 헤더에 유지했습니다.
  독립 pipe_adapt_constraint.c는 제거하고 fs/pipe_adapt.c로 통합했습니다.

### 공용 테스트 인프라

- x86_64_defconfig 기반 config-test/config-perf와 재생성 스크립트.
  test는 PROVE_LOCKING/KASAN/DEBUG_ATOMIC_SLEEP을 켜고 perf는 끕니다.
  DEBUG_FS는 둘 다 켭니다.
- static BusyBox 및 테스트 바이너리를 담은 initramfs와 공용 QEMU runner.
  1 GiB·4 vCPU, 가능하면 KVM, 기본 timeout 300초입니다.
- adaptive off/on 각각 256 MiB 패턴·체크섬, fcntl 설정/조회·반올림,
  일반 사용자 EPERM, full nonblocking EAGAIN, 4 writer/4 reader의
  16,000개 레코드 payload 및 exactly-once 전달을 확인합니다.
- 기존 제약·UID 예산·강제 ENOMEM·예약 경합·생명주기·데이터 무결성 검사와
  실제 read/write tick 오실레이터 검사를 공용 실행기에 연결했습니다.
- 결과 누락·중복·불완전한 TAP·커널 경고·비정상 종료·timeout은 실패합니다.
  게스트는 ACPI 없는 설정에서 reboot -f와 QEMU -no-reboot로 종료합니다.

### 인수인계 문서의 추가 시나리오

- 수동 128 KiB pipe에서 8회의 오실레이터 write/read 주기에도 크기와
  grow_count/shrink_count가 유지되는지 검사했습니다.
- 일반 UID의 pipe 3개가 실제 I/O tick으로 48슬롯에서 64슬롯 예산에 도달한
  뒤 추가 grow를 거절하는지 soft-only/hard-only 각각 검사했습니다.
  반복 I/O 중 용량 합계·UID 회계 일치, 예산 이하 유지, denied_budget 증가,
  payload 보존도 확인합니다. 카운터는 부모(root), I/O는 일반 UID가 관측합니다.

## 검증 결과와 재현

2026-11-23 공용 게스트 재검증: x86-64 WSL2, GCC 9.5, QEMU 8.2 소프트웨어
에뮬레이션, 1 GiB·4 vCPU입니다. 성능 측정 결과는 아닙니다.

| 항목 | 결과 |
| --- | --- |
| config-test + selftest | 공용 10항목 + 제약 114항목 통과 |
| config-test + 일반 커널 | 공용 10항목 + 제약 32항목 통과 |
| 로그 검증기 | 7개 테스트 통과 |
| 추가 변경 checkpatch | 오류 0, 경고 0 |
| config-perf / CONFIG_SYSCTL=n | 11월 22일 빌드 통과; 이후 커널 소스 변경 없음 |

전체 게스트 로그:
[selftest](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/feat/pipe-constraints/tools/adapt/archive/pipe-adaptive-results/selftest.log),
[일반 커널](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/feat/pipe-constraints/tools/adapt/archive/pipe-adaptive-results/production.log).
저장본은 LF 줄바꿈·줄 끝 공백을 정리하고 비UTF-8 serial 바이트를 escape로
표시했습니다. 같은 validator로 확인할 수 있습니다.

```sh
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest
python3 tools/adapt/tests/test_validate_qemu_log.py
python3 tools/adapt/validate_qemu_log.py \
    tools/adapt/archive/pipe-adaptive-results/selftest.log --selftest
python3 tools/adapt/validate_qemu_log.py \
    tools/adapt/archive/pipe-adaptive-results/production.log
```

빌드는 Linux 전체 checkout에서 실행해야 합니다. 의존성과 옵션은
[공용 실행 안내](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/feat/pipe-constraints/tools/adapt/README.md),
상세 계약은 [C안 통합 보고서](https://github.com/DBSRYDL/linux-pipe-adaptive/blob/feat/pipe-constraints/tools/adapt/archive/pipe-adaptive-c-integration.md)를 참고해주세요.

## 팀원에게 확인 부탁할 부분

| 담당 | 연결·검토할 내용 |
| --- | --- |
| 신호 수집 | 공용 stats와 note_resize를 보존하고, 실제 수집/static-key gate를 단일 on/off 설정에 연결 |
| 결정 정책 | mutex 보유 상태에서 원래 target으로 allowed → resize 호출. 실제 후보·임계값·snapshot/cooldown 연결 |
| resize 실행 | 공통 UID 예약/복구 및 note_resize callback 유지. 자동 요청은 checked wrapper 사용 |
| 평가 | config-perf로 baseline/성능 측정. 이번 기능 검사 수치를 성능 결과로 사용하지 않기 |
| 공통 | C안 clamp/부분 shrink, root 자동 예산, 단일 sysctl, private test opcode 검토 |

주의할 경계:

- feat/signal stub과 resize 담당자의 prerequisite을 포함합니다.
  feat/signal-impl 실험 브랜치는 포함하지 않았습니다.
- production 신호 수집·정책은 stub입니다. adaptive=1만으로 실제 정책에
  의한 자동 크기 변경이 시작되지는 않습니다. index 99 오실레이터와 private
  ioctl은 PIPE_ADAPT_SELFTEST 빌드 전용이며 일반 커널에 노출하지 않습니다.
- init-slots는 팀 합의가 필요한 제안으로 구현하지 않았습니다.
- main 병합과 후속 모듈 통합은 리뷰 이후 진행해야 합니다. 다른 담당자의
  fs/pipe_adapt.c 변경은 이 PR 기준으로 공용 설정/상태와 맞춰주세요.
