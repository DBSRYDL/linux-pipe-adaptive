# 2순위 minimap2와 samtools 실제 유전체 분석 실험 계획서

실제 시퀀싱 read를 정렬해 좌표순 BAM을 만드는 `minimap2 | samtools sort`를 평가한다. 1순위 예비실험 뒤 장비·데이터 준비·일정이 확보되면 시작한다. alignment 계산이 지배하면 pipe 비민감 대조/확장 회피가 주 목적이고, 기준선 이득이 확인된 경우에만 처리량 유지를 평가한다. [공통 실행 기준](README.md)을 적용한다.

## 1. 실험 배경과 실제 사용 분야

시퀀싱 장비가 생성한 FASTQ read를 reference에 맞추는 alignment는 유전체 분석의 한 단계다. 결과를 좌표순으로 정렬한 BAM은 후속 분석에서 사용하는 파일 형태다. 여기서는 alignment와 sorting까지만 수행하며 변이 검출 전체를 평가하지 않는다.

HTSlib 공식 워크플로는 minimap2, samtools fixmate, sort, markdup을 Unix pipe로 연결하는 예시를 제공한다. 중간 파일을 줄이고 단계들을 연결하기 위해 pipe를 사용하는 실제 분석 형태다. 본 실험은 그중 alignment→sorting 구간을 최소 단위로 선택한다. 공식 예시가 있다는 근거이며 모든 연구실이 같은 명령을 쓴다는 의미는 아니다. [HTSlib 공식 FASTQ 분석 워크플로](https://www.htslib.org/workflow/fastq.html)

samtools sort는 설정된 메모리에 정렬 데이터를 모두 담지 못하면 임시 파일을 쓴다. `-m`은 thread당 메모리 설정이므로 thread 수와 함께 고정해야 한다. pipe뿐 아니라 계산과 저장장치가 병목이 될 수 있는 실무 조건이다. [sort 공식 매뉴얼](https://www.htslib.org/doc/samtools-sort.html)

## 2. 우리 방식으로 확인할 질문

minimap2가 출력하는 SAM을 samtools가 읽고 정렬한다. 병렬 alignment 결과의 출력과 sort의 입력 소비가 시간적으로 고르지 않을 가능성이 있다. 유효한 burst가 실제로 있는지, 큰 pipe가 이를 완충하는지는 실측할 가설이다.

- 처리 단계 간 CPU 배분을 바꾸면 고정 64 KiB와 1 MiB의 차이가 나타나는가?
- G3-S1·G4-S1은 성능이 필요한 구간에서 용량을 확보하고 불필요한 예약을 줄이는가?
- alignment가 주 병목인 경우, adaptive가 성능을 거의 바꾸지 않으면서 확장을 피하는가?

alignment 종료 뒤 sort가 임시 파일을 병합하는 동안 pipe 입력이 이미 끝날 수 있다. 전체 완료 시간과 pipe가 실제로 살아 있던 구간의 결과를 구분한다. 종료 뒤 fd를 보유해 pipe를 인위적으로 살려 두지 않는다.

## 3. 프로그램과 실제 입력

minimap2, samtools, HTSlib, zlib의 버전·빌드 옵션·바이너리 SHA256을 잠근다. reference 인덱스 생성은 측정에 넣지 않는다.

| 항목 | 기본 선택 | 고정할 정보 |
|---|---|---|
| 시퀀싱 read | HTSlib 예시에 등장하는 `SRR065390`의 paired FASTQ | accession, 원본 URL, 제공처 checksum, 다운로드 SHA256, read pair 수 |
| reference | C. elegans WBcel235, `GCF_000002985.6` | assembly accession, FASTA 파일과 hash, contig 목록 |
| 기본 입력 규모 | 원본 중 처음 2,000,000개의 올바른 read pair | 두 FASTQ의 pair 일치, read 수, 압축 해제 후 바이트와 hash |
| 예비 조정 후보 | 5,000,000 pair 또는 전체 원본 | 정식 실행 전에 한 규모로 확정 |

SRR065390은 공식 예시에서 C. elegans short-read 입력으로 사용한다. reference는 동일 종의 고정 assembly로 선택하며 파일명과 실제 contig를 확인한다. [공식 입력 예시](https://www.htslib.org/workflow/fastq.html), [WBcel235 assembly 설명](https://hgdownload.soe.ucsc.edu/hubs/GCF/000/002/985/GCF_000002985.6/html/GCF_000002985.6_WBcel235.description.html)

준비 단계에서 [ENA accession 페이지](https://www.ebi.ac.uk/ena/browser/view/SRR065390) 또는 SRA Toolkit으로 원본을 확보한다. 제공 API의 실제 파일 목록과 layout을 조회한 뒤 다운로드한다. 다음은 SRA Toolkit을 사용하는 준비 명령 예시다. 원본 전체와 변환 임시 공간을 확보한 뒤 실행한다.

```bash
prefetch SRR065390 --output-directory "$DATA_ROOT/sra"
fasterq-dump "$DATA_ROOT/sra/SRR065390/SRR065390.sra" \
  --split-files -e 4 -O "$DATA_ROOT/fastq-full" -t "$DATA_ROOT/sra-tmp"
```

첫 N pair 추출은 FASTQ record를 4줄씩 읽고 양쪽 read ID를 대조하는 준비 스크립트로 수행한다. 임의의 줄 수로 자르거나 양쪽을 독립적으로 무작위 추출하지 않는다. 마지막 record 완전성, sequence/quality 길이, pair ID 일치를 검사한다. 원본을 단순 반복 복제해 데이터 크기를 늘리지 않는다. prefix 표본이라는 선택 편향은 manifest에 명시한다.

기본 측정은 압축 해제한 FASTQ를 사용해 입력 gzip 해제 비용을 분리한다. gzip FASTQ 직접 입력은 별도 확장 조건이다. 동일한 실제 read에서 가져온 부분집합이므로 synthetic read 생성 실험과 구분한다.

## 4. 실험 행렬과 자원 배분

| 셀 | minimap2 | samtools sort | sampler | 의도 |
|---|---|---|---|---|
| B1 | `-t 2`, CPU 0–3 | `-@ 2 -m 512M`, CPU 4–6 | CPU 7 | alignment 병목/비민감 대조 후보 |
| B2 | `-t 4`, CPU 0–3 | `-@ 2 -m 512M`, CPU 4–6 | CPU 7 | 생산 속도 변화에 따른 큰 pipe 이득 탐색 |

CPU 집합과 sort 설정을 그대로 두고 minimap2 thread만 바꾼다. helper thread를 포함한 실제 thread 수는 버전별로 확인한다. 두 프로필을 "균형"과 "불균형"이라고 사전 단정하지 않는다. 예비 실행의 CPU·대기 관측으로 설명한다.

먼저 두 후보의 fixed64k/fixed1m을 각각 준비 1회 + 측정 3회, 합계 16회 실행한다. 공통 기준에 따라 필요한 확인 측정과 선택 후보의 adaptive 예비실험을 수행한다. 두 기준선이 비슷하면 처리량 유지 사례 대신 확장 회피/비민감 대조로 분류한다. 모든 후보가 비민감하고 adaptive grow도 없으면 이 워크로드의 정식 반복을 생략한다.

정식은 선정 최대 2셀 × 4설정 × 2부팅 × (준비2 + 측정5) = 최대 112회다. 측정 80회, 준비 32회이며 1셀은 56회다. tar에서 대조를 확보했고 유전체 분석이 새 정보를 주지 않으면 예비 결과만 보관한다. sort memory 변경과 추가 데이터는 별도 확장으로 남긴다.

## 5. 실행 명령과 출력

short-read preset을 포함한 인덱스를 측정 밖에서 만든다. 사전 생성한 인덱스의 preset과 사용 옵션이 맞는지 로그를 확인한다.

```bash
minimap2 -x sr -d "$DATA_ROOT/ref-sr.mmi" "$DATA_ROOT/ref.fa"

set -o pipefail
export LC_ALL=C
taskset -c 0-3 minimap2 -t 4 -ax sr \
  "$DATA_ROOT/ref-sr.mmi" "$DATA_ROOT/reads_1.fq" "$DATA_ROOT/reads_2.fq" \
  2>"$RUN_OUT/minimap2.stderr" |
taskset -c 4-6 samtools sort -@ 2 -m 512M -O BAM \
  -T "$RUN_OUT/sorttmp" -o "$RUN_OUT/aligned.bam" - \
  2>"$RUN_OUT/samtools.stderr"
```

B1에서는 `-t 2`로 바꾼다. 고유 RUN_OUT과 충분한 디스크 공간을 확보한다. 임시 파일과 최종 BAM은 동일하게 지정한 가상 디스크에 저장한다. 디스크가 다른 확장 실험과 혼합하지 않는다. 실제 실행기는 생성한 pipe의 설정·시계열·두 자식 종료를 기록한다.

## 6. 수행 절차와 무결성

1. 원본 checksum, FASTQ record·pair 검증, reference hash와 인덱스 hash를 저장한다.
2. 기능 실행에서 두 프로그램 종료 코드, SAM/BAM 처리 오류, sort 임시 파일 정리를 확인한다. strace와 별도 affinity 진단을 수행한다.
3. 두 프로필의 기준선 예비실험으로 R·IQR·CPU·점유를 확인한다. 공통 단계 C에 따라 확인 측정과 선정 후보의 adaptive 예비실험을 수행한다. 30–180초를 목표로 read 수를 확정하고, 전체 원본으로도 짧으면 짧은 결과를 남긴다.
4. 진행/축소/중단 사유를 pilot-summary에 기록한다. 진입한 셀만 공통 기준의 두 부팅·준비 2회+측정 5회로 정식 측정한다. 입력은 변경하지 않고 임시 파일·출력 경로만 실행마다 바꾼다.
5. 매 실행 측정 종료 뒤 `samtools quickcheck -v aligned.bam`을 수행한다. 각 설정·부팅 최소 한 실행은 `samtools view -c`, `samtools flagstat`, `samtools index`를 수행한다. quickcheck만으로 내부 전체가 동일하다고 판정하지 않는다.
6. 고정 reference와 옵션에서 예상한 primary/secondary/supplementary record 수, mapped 수를 비교한다. BAM byte hash는 thread·헤더·동률 정렬 순서로 달라질 수 있으므로 유일한 정답 기준으로 쓰지 않는다. 수가 달라지면 해당 결과는 원인 확인 전 성능 결론에 넣지 않는다.
7. 종료 뒤 sort가 읽지 않는 구간과 pipe 수명을 진단한다. 본실험의 debugfs 예약량과 별도 진단을 연결해 해석한다.

## 7. 측정과 판정

주 지표는 전체 완료 시간과 `입력 read pair 수 / 초`다. FASTQ의 고정 비압축 바이트/초도 보조로 낼 수 있다. SAM 출력 바이트를 실제로 세지 않았다면 FASTQ 바이트를 pipe 전송량이라고 쓰지 않는다. 기존 `pipebench --bytes` 값만으로 실제 SAM 전송량을 주장하지 않는다.

예약량과 정책 카운터는 공통 기준을 따른다. sort RSS·임시 파일 총량·CPU 사용은 병목 설명용 보조 자료다. sort 자체의 큰 메모리 소비와 pipe 예약량 감소를 합쳐 "전체 메모리가 그만큼 절감됐다"고 쓰지 않는다.

| 관측 | 해석 |
|---|---|
| fixed1m이 빠르고 adaptive가 따라감 | 실제 과학 분석에서 pipe 용량 조절의 유용성 |
| 네 설정의 전체 시간이 비슷함 | alignment/sort 계산·디스크가 지배할 가능성. pipe 최적화의 적용 한계로 보고 |
| pipe 구간은 빨라졌지만 전체 시간은 동일 | 국소 효과와 종단 효과를 구분해 보고 |
| 예약량이 낮지만 작업 시간이 늘어남 | 메모리 지표만으로 성공 처리하지 않고 시간 손실을 함께 제시 |
| pipe가 닫힌 뒤 예약량이 사라짐 | 자원 해제이며 shrink 성공과 구분 |

## 8. 완료 산출물

- B1·B2의 예비 기준선, 목적 분류와 선정/중단 사유.
- 선정한 최대 2셀의 네 설정·두 부팅 CSV와 슬롯 시계열. 생략한 경우 예비 결과와 사유를 보관한다.
- accession·reference·read 수·원본과 subset hash·인덱스 manifest.
- BAM quickcheck, record 수, flagstat, index 검증 기록.
- 전체 시간·read pairs/s·평균 예약량·slot×초 표와 sort 임시 파일량.
- 공식 전체 분석 중 alignment→sorting 구간만 평가했다는 실험 범위와 병목 해석.

## 근거 자료

- [HTSlib 공식 FASTQ 분석 워크플로](https://www.htslib.org/workflow/fastq.html)
- [minimap2 공식 저장소와 옵션 설명](https://github.com/lh3/minimap2)
- [samtools sort 공식 매뉴얼](https://www.htslib.org/doc/samtools-sort.html)
- [ENA SRR065390](https://www.ebi.ac.uk/ena/browser/view/SRR065390)
- [WBcel235 assembly 설명](https://hgdownload.soe.ucsc.edu/hubs/GCF/000/002/985/GCF_000002985.6/html/GCF_000002985.6_WBcel235.description.html)
- [공통 실행·판정 기준](README.md)
