# 3순위 pg_dump와 pigz 실제 데이터베이스 백업 확장 실험 계획서

**확장 실험이며 이번 1·2순위 정식 범위와 실행 수에서 제외한다.** 공개 실데이터를 적재한 PostgreSQL의 `pg_dump | pigz` 논리 백업을 평가한다. 1순위와 구조가 비슷하고 DB 적재·복원 비용이 커서, DB export를 추가로 검증할 목적·담당·시간이 확보된 경우에만 수행한다. [리뷰 #31](https://github.com/DBSRYDL/linux-pipe-adaptive/issues/31)과 [공통 실행 기준](README.md)을 따른다.

## 1. 실험 배경과 실제 사용 분야

PostgreSQL의 pg_dump는 데이터베이스를 재생성할 수 있는 SQL 스크립트나 archive로 내보내는 논리 백업 도구다. SQL dump는 백업·복원과 다른 시스템으로의 이전 준비에 쓰인다. PostgreSQL 공식 관리 문서는 `pg_dump dbname | gzip > filename.gz`를 압축 백업 방법으로 제시한다. 본 실험은 이 외부 압축 단계를 pigz로 바꾸고 thread 수를 지정한다. [PostgreSQL 공식 SQL dump 안내](https://www.postgresql.org/docs/16/backup-dump.html)

운영 DB의 모든 백업이 이 방법을 쓰는 것은 아니다. physical backup, WAL 기반 복구, custom/directory dump 등 다른 방법도 있다. 본 실험은 **plain SQL dump를 외부 프로그램으로 압축하는 방식**의 성능을 평가한다. 운영 DB를 직접 측정하거나 전체 백업 시장의 사용 빈도를 추정하지 않는다.

DB 서버와 pg_dump 사이의 연결은 Unix-domain socket이며, 본 프로젝트가 조절하는 대상은 pg_dump와 pigz 사이의 익명 pipe다. 서버 소켓의 버퍼를 키우는 실험으로 설명하지 않는다.

## 2. 우리 방식으로 확인할 질문

pg_dump는 서버에서 데이터를 읽고 SQL/COPY 형식으로 출력하며 pigz는 이를 압축한다. 테이블 경계와 데이터 읽기 과정에서 생산 속도가 달라질 수 있다. 실제 burst와 큰 pipe의 효용은 측정해 확인한다.

- 데이터 규모와 압축 thread 수에 따라 pipe 크기의 효과가 달라지는가?
- 서버·직렬화·압축이 병목인 조건에서 G3-S1·G4-S1이 불필요한 확장을 피하는가?
- fixed1m이 이득인 조건에서 adaptive가 성능과 예약량의 균형을 유지하는가?

DB 환경 준비와 캐시·서버 부하 통제가 필요해 3순위로 둔다. 단순히 파일 백업과 같은 결과가 나오더라도 DB 직렬화·서버 통신이 포함된 별도 실제 애플리케이션 사례로 보고한다.

## 3. 서버 환경과 실제 데이터

기본 선택은 배포판에서 설치 가능한 PostgreSQL major 하나이며 서버·pg_dump·psql major를 맞추고 정확한 버전과 hash를 고정한다. PostgreSQL 16은 필수가 아니다. Ubuntu 20.04 기본 패키지의 PostgreSQL 12를 선택하면 해당 버전 옵션·복원을 검증한다. 16이 꼭 필요하면 현재 지원되는 배포판/PGDG 저장소 또는 별도 빌드를 확보하고 5.4 커널 부팅 호환성을 확인한다. 오래된 배포판에 현재 PGDG 패키지가 제공된다고 가정하지 않는다. 설치 경로와 버전을 확장 실행 전에 기록한다. [공식 Ubuntu 패키지 안내](https://www.postgresql.org/download/linux/ubuntu/)

pigz 버전은 1순위와 같게 한다. shared_buffers 1 GiB, 연결 수·autovacuum·checkpoint 관련 값을 manifest에 기록한다. 데이터 적재·ANALYZE·필요한 VACUUM을 끝낸 뒤 정식 실험 중 쓰기 작업을 멈춘다. durability 설정은 고정한다.

| 데이터 ID | 공개 실데이터 | 용도 |
|---|---|---|
| DB-S | IMDb `title.basics.tsv.gz` 전체를 한 테이블에 적재 | 실제 제목 metadata를 담은 단일 테이블 백업 |
| DB-L | DB-S + 같은 날짜의 `title.akas.tsv.gz` 전체를 별도 테이블에 적재 | 다국어 제목 데이터가 포함된 더 큰 DB 백업 |

IMDb는 UTF-8 gzip TSV를 제공하고 매일 갱신하며 `\N`을 결측값으로 사용한다. 동일 날짜의 파일을 한 번 확보해 두 실험에서 재사용하고 hash·행 수·실제 테이블 크기를 고정한다. 비상업 이용 조건과 출처를 manifest에 보관한다. [IMDb 데이터 제공 설명](https://data.imdb.com/non-commercial-datasets/)

실제 내용의 공개 데이터를 PostgreSQL에 적재한 연구용 DB다. 운영 서비스에서 채집한 production DB나 동시 거래가 있는 운영 환경이라고 부르지 않는다. 기본 실험에는 pgbench로 생성한 가상 거래 데이터를 사용하지 않는다.

## 4. 데이터 적재와 검증 절차

1. 격리된 실험 인스턴스에 `pipe_imdb_s`, `pipe_imdb_l` 두 데이터베이스를 생성한다. 기존 서비스 DB를 사용하지 않는다.
2. `title_basics` 9개 열과 `title_akas` 8개 열을 원본 순서대로 생성한다. 실험의 목적은 dump이므로 모든 열은 text로 두어 원본 값의 형 변환과 결측 처리 변경을 줄인다. 스키마 SQL을 저장한다.
3. TSV를 record 단위로 읽는 적재기로 열 수·UTF-8·누락값을 검사한다. `\N`만 SQL NULL로 바꾸고 나머지는 그대로 넣는다. COPY CSV로 변환할 때는 csv writer로 quoting을 처리한다. 원본의 따옴표를 CSV quote로 오해하는 단순 `COPY FORMAT csv` 사용을 피한다.
4. DB-S와 DB-L의 title_basics는 같은 입력으로 적재한다. DB-L에만 title_akas를 추가한다. 원본 파일별 행 수, 테이블 COUNT, NULL 수, 논리 내용 digest를 대조한다.
5. ANALYZE와 데이터 크기 기록을 마친 뒤 적재기를 종료한다. 원본 compressed/plain 파일과 DB, 백업 출력의 공간 합이 게스트 디스크 여유 안에 들어가는지 확인한다.
6. 예비 dump에서 실제 SQL 스트림 길이를 측정 밖에서 계산해 고정한다. `pg_database_size`에는 인덱스·내부 구조가 들어갈 수 있으므로 이를 pipe 전송 바이트로 쓰지 않는다.

실제 배포 환경과 가까운 typed schema·index가 필요하면 별도 확장한다. 기본 두 DB는 데이터 내용과 규모 차이를 확인하는 통제된 조건이다.

## 5. 실험 행렬과 CPU 배치

| 셀 | DB | pigz thread | 게스트 CPU 배치 |
|---|---|---:|---|
| P1 | DB-S | 1 | PostgreSQL 0–1, pg_dump 2, pigz 3–6, sampler 7 |
| P2 | DB-S | 4 | 위와 동일 |
| P3 | DB-L | 1 | 위와 동일 |
| P4 | DB-L | 4 | 위와 동일 |

서버는 postmaster부터 CPU 0–1을 상속하도록 실행해 backend도 같은 집합을 사용하게 한다. 기존 전역 서버의 affinity를 바꾸는 대신 실험 전용 인스턴스를 사용한다. 서버 worker와 pigz helper thread를 포함한 실제 affinity를 확인한다.

P1–P4는 확장 예비 후보이며 자동으로 전부 정식 실행하지 않는다. 확장 진입 시 fixed 두 설정을 준비 1회+측정 3회로 비교하고, 선정 후보에서 adaptive를 확인한다. `-6`이 consumer 병목이면 과도한 확장 회피가 목적이다. 처리량 유지 목적에는 공통 기준의 기준선 이득 확인이 필요하며, `-1` 등 추가 후보는 확장 manifest에 먼저 기록한다.

확장 정식도 셀당 4설정 × 2부팅 × (준비2 + 측정5) = 56회다. 권고는 대조 또는 이득 후보 1셀부터 최대 2셀 112회이며, 전부 비민감하고 grow가 없으면 예비에서 종료한다. 이 횟수는 1·2순위 최대 336회에 포함하지 않는다. 동시 거래 부하·원격 서버·여러 DB 동시 백업은 더 뒤의 확장이다.

## 6. dump 명령과 캐시 조건

다음은 DB-S의 프로그램 조합이다. DB-L은 접속 DB명만 바꾼다. `PGHOST`는 전용 Unix socket 디렉터리이며 인증 정보는 로그에 넣지 않는다. 측정에 사용할 계정·권한·인증은 미리 구성한다.

```bash
set -o pipefail
export LC_ALL=C
unset GZIP PIGZ

taskset -c 2 pg_dump -h "$PGHOST" -U "$PGUSER" \
  -d pipe_imdb_s --format=plain --compress=0 \
  --no-owner --no-privileges \
  2>"$RUN_OUT/pg_dump.stderr" |
taskset -c 3-6 pigz -6 -b 128 -n -p 4 \
  >"$RUN_OUT/backup.sql.gz" 2>"$RUN_OUT/pigz.stderr"
```

P1·P3은 `-p 1`이다. custom format `-Fc`나 directory format `-Fd`는 사용하지 않는다. 외부 pigz가 압축하도록 pg_dump 내부 압축을 0으로 명시한다. plain SQL은 psql로 복원하며 pg_restore 입력으로 취급하지 않는다. [pg_dump 형식·압축 옵션](https://www.postgresql.org/docs/16/app-pgdump.html)

정식 실험의 준비 2회로 캐시를 안정화한다. DB-L 전체가 RAM에 들어가지 않으면 warm-cache로 표현하지 않고 steady-state 조건으로 표시한다. 서버 재시작이나 캐시 비우기를 일부 설정에만 수행하지 않는다. 각 반복 전후 background checkpoint·autovacuum과 디스크 I/O를 기록해 이상 원인을 설명한다.

## 7. 수행 절차와 백업 복원 검증

1. DB-S·DB-L 적재와 데이터 검증을 끝낸다. schema, table COUNT, 내용 digest, DB 크기, 서버 설정을 저장한다.
2. 기능 실행에서 pg_dump와 pigz 종료 코드, F_SETPIPE_SZ 여부, 실제 대상 pipe를 확인한다. 서버 연결용 socket과 측정 대상 pipe를 구분한다.
3. 후보의 두 fixed 기준선을 먼저 비교한 뒤 선정 후보의 adaptive 예비실험을 수행한다. 실제 시간·SQL 바이트·압축 파일 크기·서버/압축 CPU와 디스크 병목을 확인하고 정식 데이터와 timeout을 확정한다.
4. 확장 진행 결정과 선정 목적을 기록한 뒤, 선택 셀만 두 부팅에서 준비 2회+측정 5회를 수행한다. 서버와 데이터는 같은 이미지에서 시작하고 실행 순서를 교대한다.
5. 매 백업 파일에 측정 밖에서 `pigz -t`를 수행한다. 각 DB·설정·부팅에서 최소 하나를 새 검증 DB로 복원한다. 아래는 기능 검증 예시이며 본실험 시간에 포함하지 않는다.

```bash
set -o pipefail
# RESTORE_DB는 매번 새로 만든 전용 검증 DB다.
pigz -dc "$RUN_OUT/backup.sql.gz" |
  psql -X -v ON_ERROR_STOP=1 -h "$PGHOST" -U "$PGUSER" -d "$RESTORE_DB"
```

6. 복원 DB의 schema·행 수·NULL 수·논리 내용 digest를 원본과 비교한다. digest는 명시적 NULL 표식·필드 길이·고정 열 순서를 사용하고, 정렬 키가 중복될 수 있으면 모든 열로 동률을 해소한다. 행 순서나 dump 파일 byte hash만으로 내용 차이를 판정하지 않는다.
7. 복원은 서버 캐시를 바꾸므로 정식 측정 사이에 섞지 않는다. 해당 측정 블록이 끝난 뒤 별도 검증 단계에서 수행한다. 새 부팅의 정식 준비 절차는 동일하게 반복한다.

SQL dump에 실행 시각 등의 주석이 포함될 수 있어 모든 파일 hash 일치를 정답으로 요구하지 않는다. `pigz -t`는 압축 스트림 검사이고 DB 복원 성공·내용 일치를 대신하지 않는다.

## 8. 지표와 판정

주 지표는 백업 완료 시간이다. 보조 지표는 예비 단계에서 구한 SQL stream 바이트/초이며 데이터베이스 physical size/초와 혼동하지 않는다. SQL 길이가 실행마다 달라질 여지가 있으면 전체 시간을 기본 비교로 사용하고 검증 단계에서 비압축 길이를 확인한다.

예약량·slot×초·grow/shrink·ebusy·denied는 공통 기준으로 수집한다. 서버의 기존 pipe는 기준값에 포함되고, 측정 중 생긴 내부 pipe는 증가분에 포함될 수 있다. 모든 증가분을 대상 pipe 하나의 용량으로 해석하지 않는다.

| 관측 | 해석 |
|---|---|
| fixed1m이 빠르고 adaptive가 성능 유지 | 실제 DB export·압축 연결에서 용량 조절 효과 |
| thread를 늘려도 전체 시간이 동일 | 서버 읽기·직렬화·저장장치가 병목일 가능성 |
| 1-thread 압축에서 adaptive가 작게 유지 | 확장 이득이 없는 consumer 병목을 피했는지 확인 |
| DB-L에서만 편차가 커짐 | 캐시 초과·디스크 I/O·background 작업을 함께 진단 |
| 복원 또는 내용 검증 실패 | 성능 비교보다 데이터 무결성 해결이 우선이며 해당 실행은 실패 |

공통 기준의 85% 성능 유지와 fixed64k 대비 변화, 예약량을 함께 보고한다. 쓰기 거래가 없는 공개 데이터 DB의 백업 결과를 운영 서비스 전체의 성능 개선으로 일반화하지 않는다.

## 9. 완료 산출물

- 확장 실행 목적·owner·패키지 버전·예산 확정 기록.
- P1–P4 예비 결과와 선정/중단 사유, 선정 셀의 네 설정·두 부팅 CSV와 원본 슬롯 시계열.
- PostgreSQL 설정·버전·데이터 출처·schema·적재 검증 manifest.
- 압축 검사와 DB 복원·내용 비교 기록.
- 완료 시간·SQL MiB/s·평균 예약량·slot×초·서버/압축 병목 표.
- plain SQL 외부 압축 백업이라는 범위, cache 조건, background 작업 변동 설명.

## 근거 자료

- [PostgreSQL 공식 SQL dump와 외부 압축 백업](https://www.postgresql.org/docs/16/backup-dump.html)
- [pg_dump 공식 형식·압축·복원 설명](https://www.postgresql.org/docs/16/app-pgdump.html)
- [pigz 공식 매뉴얼](https://www.zlib.net/pigz/pigz.pdf)
- [IMDb 실제 데이터 설명과 이용 조건](https://data.imdb.com/non-commercial-datasets/)
- [공통 실행·판정 기준](README.md)
