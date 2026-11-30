# 성능 측정 보고서 (Phase 3)

측정일: 2026-11-30. 대상 버전: server_audit 0.2.0 (0.1.0에 아래 "개선 사항" 두 가지를 반영). 별도 표시가 없으면 MySQL 8.4.7 결과이고, 9.7.4와 26.10.0 결과는 ["MySQL 9.7.4"](#mysql-974), ["MySQL 26.10.0"](#mysql-26100) 절에 있습니다.

## 요약

| 목표 (PLAN.md 1.2) | 결과 | 판정 |
|---|---|---|
| `CONNECT`만 기록할 때 TPS 저하 3% 이내 | 8.4.7: read_write -0.6%, point_select -1.1% / 9.7.4: read_write -1.2% / 26.10.0: +1.2%, -4.3% (편차 큼) | 8.4.7·9.7.4 달성. 26.10.0 point_select는 수치상 초과(회차별 -8 / -4 / -0.3%, 조용한 환경에서 재측정 필요) |
| `CONNECT,QUERY` 전체 기록 시 15% 이내 | 8.4.7: read_write -5.9%, point_select -6.7~-11.3% / 9.7.4: -7.7%, -8.9% / 26.10.0: -2.0%, -11.1% | 달성 |

- 비동기 쓰기(ASYNC)의 부하는 MariaDB 방식(SYNC, 세션 스레드가 직접 파일에 씀)의 절반 이하입니다.
- 버퍼가 가득 차면 ASYNC는 DML만 버리고 접속·DDL 기록은 모두 남깁니다(포화 검증 12/12 통과).

## 측정 환경

| 항목 | 값 |
|---|---|
| 호스트 | Windows 11 + Docker Desktop (WSL2), 16 vCPU, Docker VM 메모리 6GB |
| 서버 | `mysql:8.4.7` 공식 이미지, `--cpus=8 --memory=3g` |
| 서버 설정 | `innodb_buffer_pool_size=1G`, `innodb_flush_log_at_trx_commit=2`, binlog 끔 |
| InnoDB 데이터 | **tmpfs** (아래 참고) |
| 감사 로그 | Docker 볼륨(실제 디스크), 200MB마다 로테이션, 2개 보관 |
| 클라이언트 | sysbench 1.0.20, 별도 컨테이너, Docker 브리지 네트워크 |
| 데이터 | 테이블 8개 × 10만 행 |
| 반복 | 설정마다 60초 × 3회, 설정 순서를 번갈아 실행 |

**InnoDB 데이터를 tmpfs에 둔 이유**: 이 PC의 Docker 볼륨은 순차 쓰기는 빠르지만(739MB/s), InnoDB가 쓰는 16KB 동기 쓰기(`O_DIRECT`+`O_DSYNC`)는 초당 7회 정도밖에 못 합니다. 이 상태에서는 플러그인 없이도 `oltp_read_write`가 23 TPS에 그쳐, 어떤 설정이든 디스크 성능만 측정됩니다. tmpfs를 쓰면 서버가 CPU 한계까지 동작하므로, 플러그인의 상대 부하가 가장 크게 드러나는 조건(최악 조건)이 됩니다. 감사 로그는 실서버와 같은 버퍼 append 경로를 타도록 실제 디스크에 썼습니다.

부하 종류:
- `oltp_read_write` (16 스레드): 트랜잭션당 쿼리 20개
- `oltp_point_select` (32 스레드): PK 조회 1건. 초당 이벤트가 가장 많아 감사 부하가 가장 큼
- `connect` (16 스레드, [tests/perf/connect.lua](../tests/perf/connect.lua)): 접속 → `SELECT 1` → 종료 반복

## 결과

### 최종 빌드 (ASYNC, 기본값)

| 부하 | 미설치 | `CONNECT` | `CONNECT,QUERY` | 기록된 이벤트/초 |
|---|---|---|---|---|
| oltp_read_write (TPS) | 3,248 | 3,228 (-0.6%) | 3,057 (**-5.9%**) | 61,000 |
| oltp_point_select (TPS) | 98,206 | 97,142 (-1.1%) | 87,122 (**-11.3%**) | 87,000 |

`oltp_point_select`의 `CONNECT,QUERY`는 회차별로 91.3k / 82.2k / 87.9k로 편차가 컸습니다. 같은 서버에서 따로 3회 반복한 측정에서는 -6.7%가 나왔습니다(아래 "부하 분석").

### 개선 전 빌드와 SYNC 비교 (60초 × 3회)

| 부하 | 설정 | 개선 전 ASYNC | SYNC (MariaDB 방식) |
|---|---|---|---|
| oltp_read_write | `CONNECT` | -3.5% | — |
| oltp_read_write | `CONNECT,DDL,DCL` | -3.0% | — |
| oltp_read_write | `CONNECT,QUERY` | -15.5% | -24.2% |
| oltp_point_select | `CONNECT` | -1.3% | — |
| oltp_point_select | `CONNECT,DDL,DCL` | -2.6% | — |
| oltp_point_select | `CONNECT,QUERY` | -12.7% | -28.8% |
| connect (초당 약 12k 접속) | 모든 설정 | 차이 없음 (±6% 편차 안) | -6.2% |

접속 부하에서는 접속 처리(인증, 스레드 생성) 비용이 압도적이라, 접속당 감사 기록 2~3줄의 비용은 측정 편차에 묻힙니다.

## 개선 사항

첫 측정에서 `CONNECT,QUERY`가 `oltp_read_write` 기준 -15.5%로 목표를 넘어서 두 가지를 고쳤습니다.

1. **사용자 필터 조회에서 전역 락 제거**: `std::atomic_load(shared_ptr)`는 libstdc++에서 주소 해시로 고른 전역 뮤텍스를 잡습니다. 그래서 모든 세션이 이벤트마다 같은 락을 두고 경쟁했습니다. 원자적 raw 포인터로 바꾸고, 교체된 이전 버전은 플러그인을 내릴 때 해제합니다.
2. **writer 깨우기 묶음 처리**: 기존 writer는 버퍼가 빌 때마다 다음 한 줄에 깨어나, 부하가 걸리면 몇 줄마다 스레드 깨우기와 `write()`가 일어났습니다. 이제는 첫 줄에 깨어난 뒤 **최대 10ms 동안 더 모아서** 씁니다. 버퍼가 절반 찼거나, 로테이션·파일 전환·종료 요청이 오면 바로 씁니다. 그 결과 감사 기록이 파일에 나타나기까지 최대 10ms가 걸립니다.

`oltp_read_write`의 `CONNECT,QUERY` 부하가 -15.5%에서 -5.9%로 줄었습니다.

## 부하 분석 (oltp_point_select, `CONNECT,QUERY`)

같은 서버에서 경로를 하나씩 끄며 비교했습니다(30초, 2~3회 평균).

| 조건 | TPS | 미설치 대비 |
|---|---|---|
| 미설치 | 92.9k | — |
| `CONNECT`만 | 93.6k | 0% |
| `QUERY`이지만 `incl_users`로 모든 사용자 제외 | 93.3k | 0% |
| `QUERY`, 로그를 `/dev/null`로 | 86.7k | -7% |
| `QUERY`, 실제 파일 | 86.1k | -7% |
| `QUERY`, 현재 DB 조회를 뺀 실험 빌드 | 87.6k | -6% |
| `QUERY`, 버퍼 쓰기를 뺀 실험 빌드 | 87.2k | -6% |

- 서버가 감사 이벤트를 만들어 플러그인을 부르는 비용과 필터 검사 비용은 측정되지 않을 만큼 작습니다.
- 파일 I/O도 원인이 아닙니다(`/dev/null`과 같음).
- 남은 부하는 현재 DB 조회, 줄 포맷, 버퍼 append에 고르게 나뉘어 있습니다. 하나를 빼도 1%p 정도만 줄어들어 특별한 병목은 없습니다.
- `perf`로 본 플러그인 코드 자체의 CPU 비중은 1.25%였습니다. 이 부하에서 서버 CPU의 60% 이상은 Docker 브리지 네트워크와 TCP 처리에 쓰입니다.

## 버퍼 포화 검증

[tests/perf/saturation.sh](../tests/perf/saturation.sh). 로그 파일 자리에 FIFO를 두고 초당 약 640KB만 읽게 해서 느린 디스크를 흉내 냈습니다. 조건은 버퍼 64KB(최소값), `oltp_point_select` 32 스레드 40초입니다. 같은 시간에 별도 계정이 새 접속을 30회 열어 `CREATE TABLE` / `DROP TABLE`을 실행했습니다.

| 전략 | sysbench TPS | 버린 기록 | 접속·DDL 기록 (기대값 각 30) |
|---|---|---|---|
| `ASYNC` (기본) | 133k | 509만 (모두 DML) | CONNECT 30, DISCONNECT 30, CREATE 30, DROP 30 |
| `ASYNC_NOLOSS` | 5.8k | 0 | 모두 30 |
| `PERFORMANCE` | 131k | 500만 | CONNECT 3, DISCONNECT 1, CREATE 1, DROP 0 |

- ASYNC: 서비스 처리량은 유지하면서 접속·DDL 기록은 하나도 잃지 않았습니다. 이 기록들은 버퍼에 빈자리가 날 때까지 기다리므로, DDL 클라이언트의 30회 실행 시간이 2초에서 5초로 늘었습니다.
- ASYNC_NOLOSS: 유실은 없지만 서비스 처리량이 로그를 쓰는 속도로 떨어집니다.
- PERFORMANCE: 중요한 기록도 버립니다.
- 세 전략 모두 잘린 줄이 없었고, 파일의 줄 수는 `Server_audit_events_written`과 일치했습니다(측정용 상태 조회 쿼리 5줄 차이).

## MySQL 9.7.4

같은 환경과 스크립트로 `MYSQL_VERSION=9.7.4` 빌드를 측정했습니다(ASYNC, 버퍼 8MB, 60초 × 3회).

| 부하 | 미설치 | `CONNECT` | `CONNECT,QUERY` |
|---|---|---|---|
| oltp_read_write (TPS) | 3,639 | 3,595 (-1.2%) | 3,357 (**-7.7%**) |
| oltp_point_select (TPS) | 118,105 | — | 107,641 (**-8.9%**) |

- `oltp_point_select`는 다른 작업이 없는 상태에서 다시 잰 값입니다. 첫 측정 때는 같은 PC에서 다른 컨테이너 작업(RPM 빌드 테스트)이 CPU와 디스크를 쓰고 있었습니다. 그때는 미설치 TPS가 회차별로 91k~119k로 흔들렸고, `CONNECT`는 +0.8%, `CONNECT,QUERY`는 -10.9%였습니다. 또 한 회차에서 DML 기록 14만 건(2.5%)이 버려졌습니다. 감사 로그를 쓰는 디스크가 다른 작업 때문에 밀리면 ASYNC가 설계대로 DML 기록을 버린다는 것을 보여 주는 사례입니다. 다시 잰 3회(약 1,940만 이벤트, 초당 10.8만)에서는 유실이 없었습니다.
- 버퍼 포화 검증 12/12 통과. 결과는 8.4.7과 같습니다. ASYNC는 DML 629만 건을 버리면서도 접속·DDL 기록 30/30/30/30을 모두 남겼습니다. ASYNC_NOLOSS는 유실 0건에 5.8k TPS, PERFORMANCE는 DDL 기록도 버렸습니다(CONNECT 5, DROP 1).
- 결론: 9.7.4에서의 부하와 동작은 8.4.7과 같은 수준이고, 목표(3% / 15%) 안입니다.

## MySQL 26.10.0

같은 환경과 스크립트로 `MYSQL_VERSION=26.10.0` 빌드를 측정했습니다(ASYNC, 버퍼 8MB, 60초 × 3회). 측정하는 내내 같은 PC에서 다른 컨테이너 작업(RPM 빌드 테스트)이 돌고 있어서 회차 간 편차가 큽니다.

| 부하 | 미설치 | `CONNECT` | `CONNECT,QUERY` |
|---|---|---|---|
| oltp_read_write (TPS) | 3,789 | 3,834 (+1.2%) | 3,713 (**-2.0%**) |
| oltp_point_select (TPS) | 118,391 | 113,345 (-4.3%) | 105,277 (**-11.1%**) |

- `oltp_read_write`는 다시 잰 값입니다. 첫 측정에서는 1회차 미설치 TPS가 1,790으로 다른 회차(3,300~3,900)의 절반이어서 결과를 쓸 수 없었습니다. 다시 잰 측정에서도 미설치 TPS가 3,422~4,016으로 ±8% 흔들렸으므로, `read_write` 수치는 "편차 안에서 차이가 없다" 정도로만 읽어야 합니다.
- `oltp_point_select`의 `CONNECT` -4.3%는 회차별로 -8% / -4% / -0.3%였습니다. 감사 대상 이벤트가 회당 68건뿐이라 플러그인 부하라기보다 편차로 봅니다. 같은 설정이 8.4.7과 9.7.4에서는 -1.1%와 +0.8%였습니다.
- 버퍼 포화 검증 12/12 통과. ASYNC는 DML 576만 건을 버리면서도 접속·DDL 기록 30/30/30/30을 모두 남겼습니다. ASYNC_NOLOSS는 유실 0건에 5.7k TPS였습니다. PERFORMANCE도 DML 600만 건을 버렸는데, 이번에는 DDL 클라이언트의 기록이 우연히 모두 남았습니다(PERFORMANCE는 기록 종류를 가리지 않고 버리므로 결과가 회마다 다릅니다).
- 유실은 모든 회차에서 0건이었습니다(약 3,200만 이벤트).
- 결론: 26.10.0에서의 부하와 동작은 8.4.7, 9.7.4와 같은 수준입니다. 조용한 환경에서 다시 재면 수치가 더 정확해집니다.

## 운영 권장

- **버퍼 크기**: 디스크가 정상이어도 ASYNC 측정 9회 중 1회에서 DML 기록 752건이 버려졌습니다(전체 548만 건 중 0.014%). 초당 9만 이벤트에 당시 기본 버퍼 1MB면 writer가 약 80ms만 밀려도 버퍼가 찹니다. 그래서 **기본값을 8MB로 올렸습니다**(같은 부하에서 약 0.6초를 버팀, 이중 버퍼라 메모리는 최대 16MB 사용). 8MB로 다시 측정한 결과 6회(약 2,660만 이벤트) 동안 유실이 없었고, TPS 저하는 1MB일 때와 같았습니다(read_write -5.9%, point_select -10.7%). 그 이상 부하가 걸리는 서버는 값을 더 키우고, 어느 경우든 `Server_audit_events_lost`를 모니터링하세요.
- **`QUERY` 전체 기록**의 부하는 이 측정에서 최대 6~11%(CPU 한계 상황)입니다. 디스크 I/O가 병목인 일반 서버에서는 이보다 작을 것으로 예상합니다. 필요한 범위만 기록하려면 `QUERY_DDL,QUERY_DCL` 또는 `QUERY_DML_NO_SELECT`를 쓰세요.

## 한계

- 측정 환경은 Docker Desktop(Windows)입니다. 같은 설정끼리도 회차별 편차가 ±3~5% 있습니다. EC2(AL2023)에서 다시 측정해야 실제 운영 수치가 됩니다.
- InnoDB 데이터가 tmpfs에 있으므로 실서버보다 TPS가 높고, 그만큼 감사 부하의 비율도 크게 나옵니다.
- 24시간 이상 장시간 부하는 Phase 4에서 진행합니다.

## 재현

```bash
export MYSQL_VERSION=8.4.7           # 또는 9.7.4, 26.10.0
bash scripts/build.sh
bash tests/perf/run.sh                # 전체 (약 1시간). DUR=10 ROUNDS=1 이면 빠른 확인
bash tests/perf/saturation.sh         # 버퍼 포화 검증 (약 5분)
# 결과: out/perf/mysql-<버전>/results.csv, results_summary.txt, saturation.txt
```

환경 변수: `DUR`(초), `ROUNDS`, `STRATEGIES`(`ASYNC SYNC`), `WORKLOADS`, `CONFIGS`(`none connect ddl_dcl query`), `CSV`.
