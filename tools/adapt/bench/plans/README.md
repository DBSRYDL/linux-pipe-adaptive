# 실제 프로그램 pipe 실험 공통 실행 기준

**2026-12-07 Ubuntu 노트북 실행 지시:** [Claude Code용 원본 커널 비교 지시서](04-ubuntu-comparison-instructions.md)를 우선 적용한다. 친구의 현재 Ubuntu 커널을 원본으로 사용하고 추가 구현 없이 기존 도구로 실제 세 워크로드를 모두 평가하는 절차다. 이 실행 모드에서는 아래 설계안의 동일 소스 커널 기준선, pg_dump 보류, 새 실행기·관측 구현 선행 조건을 대체하며 관측·해석 범위를 별도로 제한한다.

작성·수정일: 2026-12-06. [리뷰 #31](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/31)을 반영했다. 문서 검토 기준은 `origin/main`의 `2bdbf48ff660`이며 실제 측정에는 확정한 커널 SHA 하나를 사용한다. 아래는 앞으로 수행할 계획이다.

실제 프로그램에서 자동 pipe 용량 조절의 처리량과 예약 용량을 검증한다. CPU 병목이 지속되는 조건은 과도한 확장 회피를, 큰 pipe가 실제로 이득인 조건은 처리량 유지를 평가한다. 우선순위는 준비 부담과 활용 사례의 다양성을 기준으로 정했다.

## 실행 전 확인 목록

- [ ] 장비 제공자와 실행기 구현 담당자를 실명으로 확정한다.
- [ ] KVM·물리 코어·RAM·디스크를 확인하고 배포판 이미지로 대상 커널을 부팅한다.
- [ ] 실행기의 CPU 집합·파일 출력·부모 fd 닫기·10 ms sampler를 검증한다.
- [ ] 대상 pipe 관측 방식과 구현 담당을 [1]·[5]가 확정한다.
- [ ] fixed64k/fixed1m 예비실험으로 셀 목적을 분류하고 선택한 셀의 adaptive를 확인한다.
- [ ] 진행·축소·종료 결정과 셀 목록·예상 시간을 `execution-manifest`에 기록한다.
- [ ] 선정한 셀만 2부팅 × 준비 2회 + 측정 5회로 정식 실행한다.

| 순위 | 계획서 | 실제 사용 분야 | 이번 실행 범위 |
|---|---|---|---|
| 1순위 | [tar와 pigz 백업](01-tar-pigz.md) | 파일 백업, 연구 데이터 보관, 디렉터리 전달 | 예비실험에서 선정, 정식 최대 4셀 |
| 2순위 | [minimap2와 samtools 유전체 분석](02-minimap2-samtools.md) | 시퀀싱 read 정렬, 좌표순 BAM 생성 | 환경·일정 확보 후 정식 최대 2셀 |
| 3순위 | [pg_dump와 pigz DB 백업](03-pgdump-pigz.md) | PostgreSQL 논리 백업, DB 이전 준비 | 확장 실험, 이번 기본 범위에서 제외 |

정식 실험은 최소 2셀 112회, 최대 6셀 336회다. 예비 결과에 따라 더 줄이거나 생략한다. 기존 세 워크로드 960회를 일괄 수행하는 계획은 폐기한다.

## 1. 비교 설정

| 설정 | adaptive | pipe 초기 용량과 범위 | 정책 |
|---|---:|---|---|
| fixed64k | 0 | 새 pipe가 16 slot인지 확인 | 없음 |
| fixed1m | 0 | 대상 pipe에 `F_SETPIPE_SZ(1048576)` | 없음 |
| adaptive-G3-S1 | 1 | 초기 16, min 16, max 256 slot | G3, S1 |
| adaptive-G4-S1 | 1 | 초기 16, min 16, max 256 slot | G4, S1 |

페이지 4096 바이트, window 100 ms, params `0 0 0 0`, debug 0을 사용한다. params의 0은 기본값을 뜻하므로 실제 정책 기본값도 SHA와 함께 기록한다. 한 셀의 데이터·압축 수준·thread·CPU 배치·저장 위치는 네 설정에서 동일하게 유지한다. 셀마다 성능이 좋은 정책만 골라 합치지 않는다.

adaptive 설정 예시다. 전용 게스트의 관리자 권한으로 적용하고 값을 읽어 확인한다.

```bash
sysctl -w fs.pipe-adaptive=0
sysctl -w fs.pipe-adaptive-max-slots=256
sysctl -w fs.pipe-adaptive-min-slots=16
sysctl -w fs.pipe-adaptive-window-ms=100
sysctl -w fs.pipe-adaptive-params='0 0 0 0'
sysctl -w fs.pipe-adaptive-grow=3
sysctl -w fs.pipe-adaptive-shrink=1
sysctl -w fs.pipe-adaptive-debug=0
sysctl -w fs.pipe-adaptive=1
```

G4는 grow를 4로 바꾼다. fixed는 adaptive=0이다. 매 반복 새 pipe를 만든다. adaptive에서 `F_SETPIPE_SZ`가 성공하면 자동 조절 대상에서 제외되므로 실행기와 프로그램의 호출을 진단한다. fixed1m 크기 설정 실패는 실행 실패다.

## 2. 환경과 담당을 먼저 확정

현재 장비·신규 구현 담당은 미확정이다. 8 vCPU·RAM 16 GiB·디스크 여유 150 GiB는 확보 목표이며 실제 제공 사양이 아니다. 담당자는 호스트에서 아래 결과와 KVM 활성화 부팅 로그를 manifest에 남긴다.

```bash
uname -a
lscpu -e=CPU,CORE,SOCKET,NODE,ONLINE
test -r /dev/kvm && test -w /dev/kvm
free -h
df -h "$DATA_DISK"
```

x86 Linux KVM 환경에서 Intel VT-x 또는 AMD-V와 사용 가능한 `/dev/kvm`을 확인한다. macOS UTM/Apple Silicon과 TCG 결과는 이 성능 비교에 포함하지 않는다. WSL 등 중첩 환경은 가상화와 물리 코어 대응을 별도 확인한다. [KVM 요구 환경](https://www.linux-kvm.org/page/FAQ)

8 vCPU를 다른 물리 코어에 고정하는 기본 배치에는 할당 가능한 물리 코어 8개와 호스트 운영 여유가 필요하다. 장비가 작으면 vCPU·thread·CPU 집합을 줄인 대체 배치를 먼저 확정하고 그 환경에서 예비실험부터 수행한다. SMT 형제, NUMA, governor, turbo, QEMU 인자와 실제 thread affinity를 기록한다. 기본 배치의 CPU 7은 sampler용이다.

일반 배포판 디스크 이미지와 부팅·디스크용 커널 설정을 준비한다. 기존 BusyBox initramfs에는 필요한 프로그램과 라이브러리가 모두 없다. 배포판·glibc의 5.4 커널 부팅 호환성과 패키지 제공 버전을 먼저 확인한다. PostgreSQL은 확장 실험을 선택할 때만 준비한다.

데이터·압축 해제본·sort 임시 파일·출력의 합으로 RAM·디스크 예산을 검증한다. 준비 2회 뒤에도 working set이 RAM보다 크면 cache 조건을 `steady-state / working-set-exceeds-RAM`으로 기록한다. 다운로드·설치·인덱스 생성·DB 적재·출력 검증·정리는 측정 밖에서 수행한다.

| 확정 요청 대상 | 실행 전 산출물 | 현재 상태 |
|---|---|---|
| [5] 이윤교 및 장비 제공자 | 장비 실명·환경, 배포판 이미지, 실행기 구현자, 예비/정식 실행 일정 | 담당·장비 확인 필요 |
| [1] 손의권 · [5] 이윤교 | 대상 pipe 관측 계약, 구현·검증 담당 | 방식 결정 필요 |
| [4] 김대준 | fixed 크기·opt-out·min/max·UID 예산·관측 범위 검토 | 기존 역할에 따른 검토 항목 |
| [2] 최성욱 | 정책 기본값 확인, 예비 결과 해석 | 정책 변경 시 재측정 범위 확정 |

위 표는 새 업무를 일방 배정한 기록이 아니다. manifest의 owner 필드에 수락한 담당자와 날짜가 들어가야 단계 A에 진입한다. 담당 확정은 이번 문서 수정과 별개의 팀 결정이다.

## 3. 선행 구현과 대상 pipe 관측

기존 `pipebench exec`의 두 프로그램 연결 구조를 재사용하되 다음을 구현·검증한다. 새 워크로드 CLI는 아직 구현된 기능이 아니다.

1. **CPU 집합**: `same/diff`의 단일 CPU 고정 대신 단계별 CPU 집합과 sampler 전용 CPU를 지원한다. 다중 thread 프로그램의 실제 affinity를 확인한다.
2. **파일 출력**: 최종 stdout의 `/dev/null` 대신 고유 결과 파일을 사용한다. 두 자식 종료까지 `CLOCK_MONOTONIC`으로 측정한다. 기본 시간은 application 완료이며 fsync 완료 시간을 추가하면 별도 표시한다.
3. **정상 수명과 실패 처리**: 자식 연결 뒤 부모의 pipe 양쪽 fd를 닫는다. 자식 실패·timeout 시 전체 실패를 남기고 남은 자식·임시 파일을 정리한다. 측정용 fd가 pipe 수명을 연장하지 않아야 한다.
4. **로그와 sampler**: stderr와 측정 로그는 일반 파일로 저장한다. 10 ms sampler는 실제 시각과 원본 슬롯 값을 남긴다. 측정용 tee/pv를 데이터 경로에 추가하지 않는다. sampler on/off 비용을 예비 단계에서 확인한다.
5. **입력·write 크기**: 기존 exec의 bytes는 인자값이다. 실제 입력량·단위·전송량을 구분하고 tar write 크기는 별도 기능 진단에서 기록한다.

### 대상 pipe 관측 결정

권고안은 실행기가 생성 직후 `fstat`으로 얻은 식별자와 커널 생성 세대를 연결하고, 그 pipe의 slot 수·생존 여부를 읽는 **읽기 전용 debugfs**다. inode 재사용을 구분하고 부모 fd를 유지하지 않아야 한다. [1]·[5]가 식별·수명·동시 읽기 계약과 구현자를 먼저 확정한다. 이 인터페이스는 아직 제안 상태다.

검증 기준은 fixed64k=16, fixed1m=256, adaptive=16–256 slot, 내부 pipe와 구분, 해제 인식, 생성·해제 race 중 안전한 조회다. debug 0에서 읽을 수 있고 관측이 수명·점유·정책 동작을 바꾸지 않아야 한다. 대상 평균은 실제 생존 구간 기준, 시스템 평균은 전체 작업 구간 기준으로 계산한다. 10 ms 표본 해상도와 해제 시각의 관측 오차를 표시한다.

관측 구현 전에는 기능·예비 시간 측정을 할 수 있다. **대상 평균 64 slot과 대상 pipe의 과도한 확장 판정은 관측 검증 후 진행한다.** 일정상 `total_slots`만 쓰면 `observation_scope=system-only`로 범위를 줄이고 해당 두 판정은 보류한다. 이 선택과 한계를 정식 실행 전에 manifest에 남긴다.

## 4. 예비실험과 진행 여부 결정

### 단계 A 환경·기능 확인

owner·장비·이미지·실행기·관측 범위를 확정하고 kernel SHA, 바이너리 버전·hash, 데이터 manifest를 잠근다. 출력 무결성, 두 자식 종료, F_SETPIPE_SZ, affinity를 확인한다. strace/debug 2는 별도 진단에 사용한다. 기존 검증 워크로드에서 G3·G4 동작을 확인한다.

### 단계 B 기준선 탐색

1순위의 초기 4후보부터 fixed64k/fixed1m을 각각 **준비 1회 + 측정 3회** 수행한다. 2순위 2후보는 자원·일정을 확보하면 추가한다. Q는 해당 작업의 처리량이며 `R = median(Q_fixed1m) / median(Q_fixed64k)`로 분류한다.

- **처리량 유지 후보**: R ≥ 1.05. 두 기준선의 IQR이 겹치면 경계 사례로 남기고 확인 측정을 거친다.
- **확장 회피 대조 후보**: R < 1.05. 별도 점유·대기 진단으로 consumer 병목이 확인되면 과도한 확장 회피를 검증한다. 확인되지 않으면 단순 pipe 비민감 대조로 표시한다.
- 5%는 이번 예비 분류 기준이다. 개별 결과·IQR·최솟값·최댓값을 함께 보관한다.

큰 pipe 이득이 없으면 tar 계획의 사전 정의 후보를 한 번 확장한다. tar 전체 12후보가 탐색 상한이며 artificial sleep, 원본 복제, 정식 결과를 본 뒤 무제한 조건 변경은 포함하지 않는다. 실행 30–180초를 목표로 데이터 규모를 정식 전에 확정하고 짧게 끝나는 실제 데이터도 결과에 남긴다.

### 단계 C 확인과 셀 선정

큰 pipe 이득 후보 최대 2개는 새 고정 seed의 교대 순서로 두 기준선을 각각 **준비 1회 + 측정 5회** 추가 확인한다. R ≥ 1.05가 재현되고 확인 측정의 IQR도 분리되면 처리량 유지 후보로 채택한다. 경계·불일치 사례는 탐색 결과로 남긴다.

정식 후보는 tar 최대 4셀, 유전체 분석 최대 2셀로 제한한다. 확인된 처리량 유지 후보 최소 1셀과 확장 회피/비민감 대조 최소 1셀을 포함한다. 처리량 후보는 R 내림차순으로 최대 2개 확인하고, 대조는 해당 목적에 맞는 후보 ID의 숫자 순서로 선택한다. R 동률도 ID 순서로 해소한다. 두 adaptive 설정은 선정 후보에서 각각 준비 1회 + 측정 3회로 기능·용량·과확장을 확인한다. 셀 선정은 기준선과 목적에 따라 고정하고 adaptive 성능이 나쁘다는 이유로 제외하지 않는다.

| 예비 결과 | 진행 결정 |
|---|---|
| 처리량 유지 후보 ≥1, 대조 ≥1, 무결성·환경·관측 검증 통과 | 최소 2셀부터 정식 실행, 예산 안에서 최대 6셀 |
| 모든 기준선이 비민감하고 선택 후보의 adaptive grow도 0 | 예비 결과 공개 후 정식 반복 생략. 실제 워크로드 성능 향상 근거가 없다고 보고 |
| 처리량 유지 후보 없음, adaptive가 불필요하게 grow | 대조 1셀만 56회로 과확장 확인. 처리량 유지 주장은 보류 |
| 이득 후보 없음, 비민감 대조의 부팅 재현만 필요 | 목적을 기록하고 대조 1셀 56회만 수행 |
| 데이터 오류·KVM 부재·부하 통제 실패 | 측정을 중단하고 선행 문제 해결 |
| 대상 관측 미완료 | 대상 예약량 판정 보류. system-only 축소 실행 여부를 manifest에서 확정 |

선정/제외 셀, R·IQR, grow 여부, 목적, 관측 범위, owner, 예상 시간, 진행 결정을 `pilot-summary`에 남긴다. 선정하지 않은 셀과 adaptive의 불리한 결과도 공개한다. 모든 파일·정책·배치를 잠근 뒤 단계 D로 이동한다.

### 단계 D 축소한 정식 실행

각 선정 셀의 네 설정을 **독립 부팅 2개, 부팅·설정마다 준비 2회 + 측정 5회** 수행한다. 준비는 설정·셀마다 한 번의 2회 묶음이며 이후 5개 측정 블록에서 설정 순서를 고정 seed로 교대한다. 호스트 재부팅 여부도 기록한다.

| 구성 | 준비 포함 실행 수 | 측정 / 준비 |
|---|---:|---:|
| 대조만 1셀 | 1 × 4 × 2 × 7 = 56 | 40 / 16 |
| 최소 2셀 | 2 × 4 × 2 × 7 = 112 | 80 / 32 |
| tar 최대 4셀 | 4 × 4 × 2 × 7 = 224 | 160 / 64 |
| tar 4 + 유전체 2 최대 6셀 | 6 × 4 × 2 × 7 = 336 | 240 / 96 |

예비 탐색은 tar 최대 12 + 유전체 2후보의 두 기준선으로 최대 112회, 선정 최대 6셀의 adaptive 예비 48회, 기준선 확인 최대 24회로 합계 최대 184회다. 이는 모두 확장할 때의 상한이며 초기 tar 기준선 32회부터 필요할 때만 늘린다. 기능 진단·검증·부팅은 별도다.

정식 시간은 예비 셀·설정별 중앙값으로 `2 × 7 × Σ(선정 셀·설정별 초)`를 계산하고 환경 준비·검증·부팅 여유를 더한다. 최대 336회가 평균 60초면 정식 실행만 약 5.6시간이다. 일정이 부족하면 정식 시작 전에 셀 수를 줄인다. 10회 반복으로 늘리는 경우도 전 설정·두 부팅에 같은 반복 수를 적용하며 최대 6셀 576회다.

## 5. 측정과 해석

필수 CSV는 다음 필드를 포함한다. 관측 범위가 system-only이면 target 필드는 0 대신 N/A다.

```text
phase,boot_id,run_id,workload,dataset_id,thread_profile,compression_level,
config,rep,kernel_sha,binary_manifest_sha,dataset_manifest_sha,cache_mode,
elapsed_ms,input_bytes,output_bytes,units_processed,units_per_s,
observation_scope,target_avg_slots,target_peak_slots,target_slot_seconds,
reserved_avg_slots,reserved_peak_slots,slot_seconds,
grow,shrink,ebusy,denied,decide,resize_ns,
writer_exit,reader_exit,validation_status,valid,invalid_reason
```

전체 완료 시간이 공통 성능 지표다. 작업량은 각 계획의 고정 단위를 사용한다. `total_slots`의 작업 직전 대비 증가분은 내부 pipe도 포함한 시스템 지표이며, 10 ms 실제 시각으로 시간 가중 평균과 slot×초를 계산한다. 기준값 변동·음수는 원인을 확인하고 원본을 보존한다.

대상 평균 64 slot 기준은 검증된 target 지표에만 적용한다. GNU tar 등의 내부 pipe를 BusyBox W6의 사례처럼 무조건 16 slot씩 차감하지 않는다. slot은 예약 용량이며 실제 상주 RAM과 구분한다. 프로세스 RSS는 보조 자료다.

grow/shrink/ebusy/denied/decide/resize 시간은 debugfs 전후 차이다. grow/shrink가 전역이면 대상 pipe의 개별 이벤트로 단정하지 않고 target 시계열을 함께 본다. pipe 해제는 shrink와 구분하고, I/O 재개가 없는 lazy shrink 지연은 N/A로 둔다. CPU·점유·대기·write 크기의 상세 진단은 성능 본실험과 분리한다.

## 6. 판정과 보고

| 평가 목적 | 기준과 보고 |
|---|---|
| 처리량 유지 | 확인된 이득 셀에서 Q_adaptive / Q_fixed1m과 기존 0.85 기준을 보고 |
| 과도한 확장 회피 | 비민감 대조에서 target 용량·grow·상한 체류·slot×초를 보고. 별도 진단으로 확인된 병목만 원인으로 설명 |
| 기본값 대비 변화 | 모든 정식 셀의 Q_adaptive / Q_fixed64k와 부팅별 변동 공개 |
| 예약 용량 | target 평균 64 slot 여부와 fixed1m 대비 평균·최대·slot×초. system-only에서는 대상 기준 보류 |
| 적용 한계 | fixed64k와 fixed1m이 같으면 처리량 개선 사례로 주장하지 않고 예비 중단 결과까지 보존 |

부팅별 5회 중앙값·IQR·최솟값·최댓값을 나란히 제시한다. 두 부팅의 반복을 합쳐 독립 표본 수를 부풀리지 않는다. 5회 결과의 변동이 크면 결론을 보류하고 추가 부팅/반복을 별도 계획한다. 예비 결과와 정식 결과는 분리한다.

OOM·프로그램 실패·크기 설정 실패·측정 누락·커널 경고는 원인과 무효 처리 기준을 남긴다. 느렸다는 이유만으로 제외하지 않는다. 두 부팅이 다른 결과를 내면 기존 값을 보존하고 진단한다. 본실험 중 정책·바이너리·데이터·환경을 바꾸면 새 실험 ID로 네 설정을 다시 수행한다.

완료 산출물은 owner·환경·관측 결정 manifest, 전체 pilot-summary와 제외 사유, 정식 CSV, 원본 시계열, 자식 로그, 무결성 기록, 부팅별 요약과 그래프다. 예비에서 중단했다면 중단 이유와 실제 워크로드 적용 한계가 해당 단계의 완료 산출물이다.

## 7. 리뷰 반영과 참조

| #31 항목 | 반영 위치 |
|---|---|
| CPU 병목·셀 목적·빠른 압축 후보·tar write 크기 | 4절과 1·2순위 계획 |
| 예비 후 계속/축소/중단 | 4절 단계 C |
| 장비·배포판·담당 확보 | 실행 전 목록과 2절 |
| 960회와 pg_dump 범위 축소 | 4절과 3순위 확장 계획 |
| 대상 pipe 관측 결정 | 3절 관측 계약과 5절 |

- [기존 벤치 설명](../README.md), [exec 구현](../pipebench.c)
- [정책 정의](../../policy/README.md), [프로젝트 평가 계획](../../PLAN.md)
- [리뷰 #31 원문](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/31)
