# 1순위 tar와 pigz 실제 파일 백업 실험 계획서

`tar | pigz`로 실제 디렉터리를 압축 백업하면서, adaptive pipe가 고정 1 MiB 수준의 완료 시간을 유지하고 예약 용량을 줄이는지 검증한다. 기존 W6의 tar·gzip 실행 구조를 활용할 수 있어 가장 먼저 수행한다. [공통 실행 기준](README.md)은 이 계획의 일부다.

## 1. 실험 배경과 실제 사용 분야

tar는 여러 파일과 디렉터리를 한 스트림으로 묶고 pigz는 그 스트림을 gzip 형식으로 압축한다. 디렉터리 구조를 보존하는 파일 백업, 연구 데이터 보관, 다른 시스템으로 전달할 압축 묶음 생성에 사용할 수 있다. Texas A&M 고성능컴퓨팅센터는 사용자 안내에서 `tar cf - ... | pigz ... > backup.tgz`와 압축 thread 수 지정 예시를 제공한다. 실제 HPC 사용자에게 안내되는 작업이라는 근거다. 산업 전체 사용 비율이나 가장 많이 쓰이는 백업 방식이라는 주장은 하지 않는다. [HPC 운영 기관의 사용 예시](https://hprc.tamu.edu/kb/Software/pigz/)

pigz는 입력을 기본 128 KiB 단위로 나누어 병렬 압축하며 `-p`로 압축 thread 수를 지정한다. 이 애플리케이션의 처리 단위를 커널 pipe 크기와 혼동하지 않는다. `-p 1`과 `-p 4`는 소비자의 자원 사용 조건을 바꾸는 실제 프로그램 옵션이다. [pigz 공식 매뉴얼](https://www.zlib.net/pigz/pigz.pdf)

## 2. 우리 방식으로 확인할 질문

작은 파일을 순회하는 tar는 파일 열기·메타데이터 처리와 데이터 복사를 번갈아 한다. 큰 파일 묶음에서는 긴 스트리밍이 발생한다. 여기에 압축 속도가 다른 consumer를 붙였을 때 버퍼가 유용한 경우와 압축 자체가 병목인 경우를 구별할 수 있는지 본다. 실제 시간 변화와 병목은 측정할 가설이다.

- fixed1m이 fixed64k보다 빠르면 G3-S1·G4-S1이 그 이득을 얼마나 유지하는가?
- 압축 thread가 적어 consumer가 병목이면 불필요하게 256 slot까지 커지지 않는가?
- 파일 구성에 따라 결과가 달라지는가? 자연스러운 저부하 구간이 있으면 용량이 줄어드는가?

`pigz`의 기본 블록이 128 KiB라는 사실만으로 64 KiB pipe가 부족하다고 판정하지 않는다. 여러 번 읽어서 블록을 채울 수 있으므로 기준선 실측이 필요하다.

## 3. 프로그램과 입력 데이터

측정 전 GNU tar·pigz·coreutils·util-linux의 설치 버전과 바이너리 SHA256을 고정한다. `GZIP`, `PIGZ` 환경변수는 비워 숨은 옵션을 제거하고, `LC_ALL=C`, pigz `-6 -b 128 -n`을 사용한다. 다운로드·압축 해제·manifest 작성은 측정 밖에서 수행한다.

| 데이터 ID | 실제 데이터와 준비 방법 | 기본 규모 | 대표하는 작업 |
|---|---|---|---|
| SRC | upstream Linux 5.4.214 소스 전체, `.git`과 빌드 결과 제외 | 원본 전체 1개 | 작은 소스·헤더·문서가 많은 디렉터리 백업 |
| MIX | SRC + IMDb 공개 `title.basics.tsv` 원본 압축 해제 파일 | 원본 파일을 각각 1회 포함 | 작은 파일과 큰 텍스트 파일이 섞인 백업 |

SRC는 Windows의 sparse checkout 대신 Linux 파일시스템에 upstream 아카이브를 풀어 사용한다. 버전·파일 수·총 regular-file 바이트·tar 스트림 바이트·디렉터리별 목록을 기록한다. [upstream 배포 아카이브 위치](https://cdn.kernel.org/pub/linux/kernel/v5.x/)

IMDb 파일은 공개 실데이터다. 매일 갱신되므로 한 번 내려받은 파일을 보관하고 다운로드 일시, URL, SHA256을 고정한다. 라이선스는 제공 페이지의 비상업 이용 조건을 따른다. 실제 데이터이지만 운영 백업에서 수집한 고객 데이터는 아니라는 범위를 보고한다. [데이터 제공 설명](https://data.imdb.com/non-commercial-datasets/)

기본 입력을 여러 번 복제하거나 sleep을 넣어 실행 시간을 늘리지 않는다. 예비 실행에서 너무 짧으면 SRC는 그대로 짧은 사례로 남기고 MIX에 동일 제공처의 `title.akas.tsv`를 추가하는 확장안을 **정식 실행 전** 확정할 수 있다. 그 경우 4개 기본 셀 전체의 manifest를 다시 고정한다.

## 4. 실험 행렬과 CPU 배치

| 셀 | 입력 | 압축 thread | 게스트 CPU 배치 |
|---|---|---:|---|
| T1 | SRC | 1 | tar 0, pigz 1–4, sampler 7 |
| T2 | SRC | 4 | tar 0, pigz 1–4, sampler 7 |
| T3 | MIX | 1 | tar 0, pigz 1–4, sampler 7 |
| T4 | MIX | 4 | tar 0, pigz 1–4, sampler 7 |

pigz의 CPU 허용 집합은 두 조건 모두 1–4로 유지하고 `-p`만 바꾼다. 실제 helper thread를 포함한 thread 수와 affinity를 예비 실행에서 확인한다. 각 셀은 fixed64k, fixed1m, G3-S1, G4-S1의 네 설정에서 수행한다.

정식 실행: `4셀 × 4설정 × 2부팅 × (준비2 + 측정10) = 384회`. 측정 320회, 준비 64회다. `-p 2`와 동시 백업 여러 개는 별도 확장 실험이다.

## 5. 실행 명령과 파일 출력

아래는 실험할 프로그램 조합이다. 실제 실행기는 직접 만든 pipe를 두 명령 사이에 연결하고 공통 기준의 pipe 설정과 관측을 적용한다. `DATASET_ROOT`, `RUN_OUT`은 각 실행 manifest에 기록된 고유 절대 경로다.

```bash
set -o pipefail
export LC_ALL=C
unset GZIP PIGZ

taskset -c 0 tar --sort=name -cf - -C "$DATASET_ROOT" . \
  2>"$RUN_OUT/tar.stderr" |
taskset -c 1-4 pigz -6 -b 128 -n -p 4 \
  >"$RUN_OUT/backup.tar.gz" 2>"$RUN_OUT/pigz.stderr"
```

T1·T3은 `-p 1`로 바꾼다. tar의 파일 순서와 metadata는 입력 manifest 생성 뒤 변경하지 않는다. 결과는 입력과 다른 게스트 파일시스템 디렉터리에 둔다. 기본은 실제 파일 출력이며 `/dev/null` 출력은 출력 저장 비용을 분리하는 진단으로만 추가한다.

예비 실행에서 압축 전 tar 스트림 길이를 별도 계산해 기록한다. 정식 실행에 `wc`나 `pv`를 끼우지 않는다. 주 지표는 완료 시간이고 보조 처리량은 `고정 tar 스트림 바이트 / 완료 시간`의 MiB/s다. 파일 내용 총바이트 기반 처리량을 함께 쓰면 별도 필드명으로 구분한다.

## 6. 수행 절차

1. SRC·MIX를 준비하고 파일별 hash, 크기, 개수, tar 스트림 길이와 데이터 출처를 manifest에 저장한다.
2. 기능 실행에서 두 프로그램 종료 코드, pigz 압축 해제 가능 여부, 복원 파일 manifest 일치를 확인한다. strace로 내부 pipe와 `F_SETPIPE_SZ`를 점검한다.
3. 공통 기준의 예비 실행을 수행한다. 압축 파일 크기, 전체 실행 시간, CPU 사용과 디스크 병목을 확인하고 timeout을 가장 느린 예비 실행 시간의 3배 이상으로 정한다.
4. 준비 2회 후 정식 측정 10회를 두 부팅에서 수행한다. 매 실행 새 pipe와 고유 출력 경로를 사용하고 결과 파일을 보관하거나 무결성 검증 뒤 측정 밖에서 정리한다.
5. 측정 시간 밖에서 각 압축 파일에 `pigz -t`를 실행한다. 각 설정·부팅에서 최소 한 개는 별도 디렉터리에 추출해 원본의 파일 내용·종류·심볼릭 링크·실행 권한을 확인한다. 확인 전 출력 파일을 덮어쓰지 않는다.
6. 전체 시간·평균 예약량·슬롯 시계열을 부팅별로 요약한다. 데이터와 thread 조건별 결과를 모두 공개한다.

출력 파일이 warm-cache에서 RAM을 압박하지 않도록 검증과 정리를 반복 사이에 수행한다. 이러한 준비·정리 시간은 application 완료 시간과 분리한다. 압축 파일 hash는 부가 자료이며 복원 내용 검증을 대신하지 않는다.

## 7. 예상 결과와 판정

공통 기준의 85% 성능 유지와 fixed64k 대비 변화, 예약량 절감을 모두 보고한다. 다음은 결과를 해석할 규칙이다.

| 관측 | 해석 |
|---|---|
| fixed1m이 빠르고 adaptive가 따라가며 예약량이 작음 | 실제 백업에서 유용한 용량 조절 사례 |
| fixed64k와 fixed1m이 비슷하고 adaptive가 16 slot 유지 | 큰 버퍼가 필요 없는 조건에서 확장을 피한 사례 |
| adaptive가 커졌지만 시간은 동일 | 과도한 확장 가능성. producer/consumer 대기와 예약량 시계열 진단 |
| 전체 시간이 출력 디스크 속도로 결정됨 | 해당 저장 환경의 종단 결과로 보고하고, `/dev/null` 진단과 분리 |
| shrink가 관측되지 않음 | 저부하 중 후속 I/O가 있었는지 확인. 단일 백업만으로 shrink 효과를 주장하지 않음 |

세 실험 중 우선 수행하는 이유는 준비·통합 부담이 작기 때문이다. G3-S1이 반드시 가장 빠르거나 압축 thread를 늘리면 반드시 pipe가 커질 것이라고 가정하지 않는다.

## 8. 완료 산출물

- T1–T4의 네 설정·두 부팅 정식 CSV와 원본 시계열.
- 실제 입력의 출처·SHA256·파일 수·내용 바이트·tar 스트림 바이트 manifest.
- 압축 파일 무결성 및 복원 검증 기록.
- 데이터별 완료 시간, 평균 예약 slot, slot×초, 정책별 확장·축소 횟수 표.
- `tar | gzip` 기존 결과와 비교할 때 바이너리·입력·출력 경로가 달라졌다는 설명. 기존 W6와 값을 직접 이어 붙이지 않는다.

## 근거 자료

- [Texas A&M HPRC tar와 pigz 사용 예시](https://hprc.tamu.edu/kb/Software/pigz/)
- [pigz 매뉴얼](https://www.zlib.net/pigz/pigz.pdf)
- [Linux kernel 5.x 배포 아카이브](https://cdn.kernel.org/pub/linux/kernel/v5.x/)
- [IMDb 공개 데이터 설명과 이용 조건](https://data.imdb.com/non-commercial-datasets/)
- [공통 실행·판정 기준](README.md)
