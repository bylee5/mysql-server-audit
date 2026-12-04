# MySQL Community 8.4 Audit Plugin 개발 계획

> 문서 상태: v3 (결정 사항 반영, 개발 착수)
> 대상 서버: MySQL Community Server **8.4.7**, **9.7.4**, **26.10.0** (9.7.4·26.10.0은 2026-11-30 추가) / **Amazon Linux 2023**
> 기준 모델: **AWS RDS for MySQL의 감사 기능 (`MARIADB_AUDIT_PLUGIN` 옵션)**
> 플러그인 이름(가칭): `server_audit`

---

## 1. 배경 및 목표

### 1.1 배경
- MySQL Community 8.4에는 **감사 로그(audit_log) 플러그인이 없다.** `audit_log`는 MySQL Enterprise Edition 전용이다.
- Percona Server(`audit_log` / 8.4는 `audit_log_filter`)와 MariaDB(`server_audit`)는 자체 감사 기능을 제공한다.
- **AWS RDS for MySQL**은 옵션 그룹의 `MARIADB_AUDIT_PLUGIN` 옵션으로 감사 기능을 제공한다. 이 옵션은 **MariaDB `server_audit` 플러그인을 MySQL용으로 맞춘 것**이며, 로그 포맷과 설정 항목도 MariaDB `server_audit`를 따른다.
- 감사 플러그인을 만들 수 있는 Plugin API(`MYSQL_AUDIT_PLUGIN`)는 Community 소스에도 그대로 있다. (`include/mysql/plugin_audit.h`, 예제 `plugin/audit_null`)

### 1.2 목표
1. Community 8.4에 `INSTALL PLUGIN` 또는 `--plugin-load-add`로 적재 가능한 감사 플러그인 개발
2. **로그 포맷을 RDS MySQL 감사 로그(= MariaDB server_audit 포맷)와 동일하게 출력**
   → RDS용으로 만든 파서, 수집기 설정, 대시보드, 감사 보고서를 그대로 재사용
3. **설정 항목(시스템 변수) 이름과 의미를 RDS 옵션 그룹 설정과 1:1로 맞춤**
   → RDS 운영 경험을 그대로 온프레미스/EC2 MySQL에 적용
4. 서비스 성능 영향 최소화 (목표: sysbench OLTP 기준 TPS 저하 `CONNECT`만 기록 시 **3% 이내**, `CONNECT,QUERY` 전체 기록 시 **15% 이내**)
5. 비밀번호 등 민감정보 마스킹

### 1.3 비목표 (1차 범위 제외)
- RDS의 CloudWatch Logs 자동 게시 기능 → 대신 파일 + 수집기(Fluent Bit / CloudWatch Agent / Filebeat) 연동 가이드 제공
- MySQL Enterprise `audit_log_filter`의 JSON 필터 문법 호환
- 로그 암호화/압축, 이벤트 차단(abort) 기능

---

## 2. 기준 모델: RDS MySQL 감사 기능 분석

### 2.1 RDS 옵션 설정 항목 (`MARIADB_AUDIT_PLUGIN`)

| RDS 옵션 | 의미 | 허용 값 / 기본값 |
|---|---|---|
| `SERVER_AUDIT_FILE_PATH` | 로그 파일 위치 | RDS는 `/rdsdbdata/log/audit/` 고정 |
| `SERVER_AUDIT_FILE_ROTATE_SIZE` | 이 크기에 도달하면 로그 파일 로테이션 | 1 ~ 1,000,000,000 bytes |
| `SERVER_AUDIT_FILE_ROTATIONS` | 보관할 로그 파일 개수 | 0 ~ 100 |
| `SERVER_AUDIT_EVENTS` | 기록할 이벤트 유형 | `CONNECT`, `QUERY`, `QUERY_DDL`, `QUERY_DML`, `QUERY_DML_NO_SELECT`, `QUERY_DCL` (조합 가능) |
| `SERVER_AUDIT_INCL_USERS` | 이 사용자만 기록 | 쉼표로 구분한 사용자 목록 |
| `SERVER_AUDIT_EXCL_USERS` | 이 사용자는 제외 | 쉼표로 구분한 사용자 목록 |
| `SERVER_AUDIT_LOGGING` | 로깅 활성화 | `ON` |
| `SERVER_AUDIT_QUERY_LOG_LIMIT` | 기록할 쿼리 텍스트 최대 길이 | 1 ~ 2,147,483,647 (기본 1024) |

- RDS는 `TABLE` 이벤트와 syslog 출력을 지원하지 않는다. (MariaDB 원본은 지원)
- `INCL_USERS`와 `EXCL_USERS`를 함께 지정하면 `INCL_USERS`가 우선한다.

### 2.2 로그 포맷

한 줄에 이벤트 하나씩, 쉼표로 구분한 10개 필드:

```
[timestamp],[serverhost],[username],[host],[connectionid],[queryid],[operation],[database],[object],[retcode]
```

| 필드 | 내용 |
|---|---|
| `timestamp` | `YYYYMMDD HH:MM:SS` (초 단위) |
| `serverhost` | DB 서버 호스트 이름 |
| `username` | 접속 사용자 이름 |
| `host` | 클라이언트 호스트/IP |
| `connectionid` | 세션(연결) ID |
| `queryid` | 쿼리 ID (접속 이벤트는 0) |
| `operation` | 이벤트 유형 (아래 표) |
| `database` | 현재 기본 DB |
| `object` | QUERY: 작은따옴표로 감싼 쿼리 텍스트 / TABLE: 테이블 이름 / CONNECT: 비어 있음 |
| `retcode` | 결과 코드 (0 = 성공, 그 외 MySQL 에러 번호) |

**operation 값**

| 분류 | 값 |
|---|---|
| 접속 | `CONNECT`, `DISCONNECT`, `FAILED_CONNECT`, `CHANGEUSER` |
| 쿼리 | `QUERY`, `QUERY_DDL`, `QUERY_DML`, `QUERY_DCL` (설정한 `SERVER_AUDIT_EVENTS`에 따라 분류 표기) |
| 테이블 (2차, MariaDB 확장) | `READ`, `WRITE`, `CREATE`, `DROP`, `ALTER`, `RENAME` |

**예시**
```
20261127 05:12:33,db-prod-01,app,10.0.0.5,42,0,CONNECT,shop,,0
20261127 05:12:33,db-prod-01,app,10.0.0.5,42,10232,QUERY,shop,'UPDATE orders SET status=\'PAID\' WHERE id=7',0
20261127 05:12:40,db-prod-01,app,10.0.0.5,42,10233,QUERY,shop,'SELECT * FROM no_such_table',1146
20261127 05:12:41,db-prod-01,hacker,10.0.0.9,43,0,FAILED_CONNECT,,,1045
20261127 05:13:02,db-prod-01,app,10.0.0.5,42,0,DISCONNECT,shop,,0
```

### 2.3 Phase 0에서 확인할 사항
RDS 테스트 인스턴스를 쓸 수 없으므로(11장 결정), **RDS 감사 기능의 원본인 MariaDB `server_audit`를 Docker로 띄워 실제 로그를 수집하고 이것을 기준 샘플(골든 파일)로 삼는다.** MariaDB 소스(`server_audit.c`)로 규칙을 교차 확인한다.
- RDS가 MySQL용으로 수정하면서 달라졌을 수 있는 부분은 AWS 공개 문서의 예시로만 확인하고, 차이가 의심되는 항목은 문서에 "미검증"으로 표시한다.
- [ ] 따옴표, 백슬래시, 줄바꿈, 탭, 멀티바이트(한글) 문자의 이스케이프 방식
- [ ] `timestamp`의 시간대 (RDS는 기본 UTC) — 서버 `time_zone` / 시스템 시간대 중 무엇을 따르는지
- [ ] `QUERY_DDL`/`QUERY_DML`/`QUERY_DCL` 설정 시 `operation` 표기와 분류 기준
  (예: `QUERY_DML` 설정 시 `SELECT`도 포함되는지, `operation`이 `QUERY`로 찍히는지 `QUERY_DML`로 찍히는지)
- [ ] 비밀번호 포함 문장(`CREATE USER ... IDENTIFIED BY`, `ALTER USER`, `SET PASSWORD`)의 마스킹 표기
- [ ] 쿼리가 `QUERY_LOG_LIMIT`보다 길 때 잘리는 형태
- [ ] Prepared statement, 저장 프로시저 내부 문장, 다중 문장(multi-statement) 기록 방식
- [ ] 접속 실패 시 `username`/`database` 값, `rdsadmin` 계정 처리
- [ ] 로테이션된 파일 이름 규칙 (`server_audit.log.1` 등)
- [ ] 버전에 따라 필드가 추가되었는지 여부 (최신 RDS 버전 출력과 비교)

> 목표는 "같은 쿼리를 실행하면 MariaDB server_audit(= RDS 기준 모델)와 바이트 단위로 같은 줄이 나온다"(타임스탬프·ID·호스트명 제외)이다.

---

## 3. 접근 방식

| 후보 | 설명 | 판단 |
|---|---|---|
| A. MariaDB `server_audit` 소스 포팅 | 포맷·동작이 RDS와 원천적으로 같음 | MariaDB 서버 내부 구조(`THD` 필드 직접 접근, MariaDB 전용 API)에 의존하는 부분이 많아 MySQL 8.4에서는 대부분 다시 써야 함 |
| B. 신규 개발 (MySQL Audit API 기반) | `audit_null`을 골격으로 작성 | MySQL 8.4 공개 API만 사용해 버전 변화에 강함 |

**결정: B(신규 개발) + MariaDB `server_audit` 소스를 동작 명세로 참조.**
- 로그 포맷, 이스케이프, 마스킹, 이벤트 분류는 MariaDB `server_audit.c`와 RDS 실제 출력을 기준으로 맞춘다.
- 서버와의 연결부(이벤트 수신, 사용자/쿼리 정보 추출)는 MySQL 8.4 Audit API로 새로 작성한다.
- 라이선스: MySQL 플러그인은 서버와 링크되므로 **GPLv2**. MariaDB 코드 일부를 차용하면 저작권 표기를 유지한다.
- **플러그인 이름을 `server_audit`로 정한다.** MySQL은 시스템 변수 이름 앞에 플러그인 이름을 붙이므로, 이렇게 하면 변수 이름이 `server_audit_events`, `server_audit_file_rotate_size` 등 RDS/MariaDB와 똑같아진다.

---

## 4. 기술 기반: MySQL Audit Plugin API

### 4.1 플러그인 골격
```c
static struct st_mysql_audit server_audit_descriptor = {
  MYSQL_AUDIT_INTERFACE_VERSION,
  nullptr,                     /* release_thd */
  server_audit_notify,         /* event_notify */
  { /* 구독할 이벤트 클래스별 subclass 마스크 */ }
};

mysql_declare_plugin(server_audit) {
  MYSQL_AUDIT_PLUGIN, &server_audit_descriptor, "server_audit", ...,
  plugin_init, nullptr, plugin_deinit,
  0x0100, status_vars, system_vars, nullptr, 0
} mysql_declare_plugin_end;
```

### 4.2 RDS 이벤트 ↔ MySQL Audit API 이벤트 매핑

| RDS operation | MySQL 이벤트 | 비고 |
|---|---|---|
| `CONNECT` | `CONNECTION_CLASS` / `CONNECT`, status = 0 | |
| `FAILED_CONNECT` | `CONNECTION_CLASS` / `CONNECT`, status ≠ 0 | retcode = 에러 번호 (예: 1045) |
| `DISCONNECT` | `CONNECTION_CLASS` / `DISCONNECT` | |
| `CHANGEUSER` | `CONNECTION_CLASS` / `CHANGE_USER` | |
| `QUERY*` | `GENERAL_CLASS` / `STATUS` (쿼리 종료 시점, 에러 코드 포함) | 쿼리 텍스트·결과 코드 확보 |
| DDL/DML/DCL 분류 | `QUERY_CLASS` / `START`·`STATUS_END`의 `sql_command_id` | 키워드 문자열 비교 대신 서버가 파싱한 명령 종류로 분류 → 주석·공백으로 시작하는 쿼리도 정확히 분류 |
| `queryid` | `mysql_event_query`/`general`의 query id | Phase 0에서 확보 경로 확인 |
| `READ`/`WRITE`/... (2차) | `TABLE_ACCESS_CLASS` | RDS 미지원, MariaDB 확장 기능 |

**명령 분류 기준 (sql_command → 그룹)**
- `QUERY_DDL`: CREATE/ALTER/DROP/RENAME/TRUNCATE (TABLE, DATABASE, INDEX, VIEW, PROCEDURE, FUNCTION, TRIGGER, EVENT 등)
- `QUERY_DML`: SELECT, INSERT, UPDATE, DELETE, REPLACE, LOAD DATA, CALL 등
- `QUERY_DML_NO_SELECT`: `QUERY_DML`에서 SELECT 제외
- `QUERY_DCL`: GRANT, REVOKE, CREATE/ALTER/DROP/RENAME USER, SET PASSWORD, CREATE/DROP ROLE, SET DEFAULT ROLE
- 그 외(SET, SHOW, USE 등): `QUERY` 설정 시에만 기록
- 세부 목록은 MariaDB 소스의 분류 표와 RDS 실제 결과로 확정한다.

### 4.3 핵심 제약 사항
- **ABI 호환성**: 서버와 **같은 8.4.x 소스 버전으로 빌드**해야 한다. 마이너 버전이 바뀌면 다시 빌드하고 회귀 테스트를 돌린다.
- **동기 호출**: `event_notify`는 세션 스레드에서 동기적으로 호출된다 → 디스크 I/O는 별도 스레드로 분리.
- **스레드 안전성**: 여러 세션이 동시에 호출 → 공유 자료구조의 잠금 구간을 최소화.
- **공개 API만 사용**: `THD` 내부 필드 직접 접근 금지 (버전 간 호환성 보장).

---

## 5. 기능 요구사항

### 5.1 시스템 변수 — RDS 호환 (1차 필수)

| 변수 | RDS 대응 | 동적 변경 | 비고 |
|---|---|---|---|
| `server_audit_logging` | `SERVER_AUDIT_LOGGING` | O | `ON`/`OFF` |
| `server_audit_events` | `SERVER_AUDIT_EVENTS` | O | `CONNECT,QUERY,QUERY_DDL,QUERY_DML,QUERY_DML_NO_SELECT,QUERY_DCL` (`TABLE`은 2차), **기본값 `CONNECT`** |
| `server_audit_incl_users` | `SERVER_AUDIT_INCL_USERS` | O | 지정 시 `excl_users`보다 우선 |
| `server_audit_excl_users` | `SERVER_AUDIT_EXCL_USERS` | O | |
| `server_audit_file_path` | `SERVER_AUDIT_FILE_PATH` | O | 기본 `<datadir>/server_audit.log` |
| `server_audit_file_rotate_size` | `SERVER_AUDIT_FILE_ROTATE_SIZE` | O | 범위·기본값 RDS와 동일 |
| `server_audit_file_rotations` | `SERVER_AUDIT_FILE_ROTATIONS` | O | 0 ~ 100 |
| `server_audit_query_log_limit` | `SERVER_AUDIT_QUERY_LOG_LIMIT` | O | 기본 1024 |

### 5.2 시스템 변수 — MariaDB 원본 호환 (1차 포함)

| 변수 | 의미 |
|---|---|
| `server_audit_file_rotate_now` | `SET GLOBAL ... = ON` 시 즉시 로테이션 |
| `server_audit_output_type` | `file` (1차), `syslog` (2차) |

### 5.3 시스템 변수 — 자체 확장 (RDS에 없음, 성능·운영용)

| 변수 | 의미 | 기본값 |
|---|---|---|
| `server_audit_write_strategy` | `ASYNC`(아래 중요도별 처리) / `ASYNC_NOLOSS`(가득 차면 모두 대기) / `PERFORMANCE`(가득 차면 모두 버림) / `SYNC`(버퍼 없이 직접 기록) | `ASYNC` |
| `server_audit_buffer_size` | 메모리 버퍼 크기 | 8MB (2026-11-30 결정, 측정 결과 반영) |
| `server_audit_file_mode` | 로그 파일 권한 | `0640` (CloudWatch Agent가 읽을 수 있게) |

> 확장 변수는 기본값으로 두면 RDS와 같은 결과가 나오도록 설계한다.

**버퍼 포화 시 이벤트 중요도별 처리 (11장 결정 5)**

| 이벤트 | 버퍼가 가득 찼을 때 |
|---|---|
| `CONNECT`/`FAILED_CONNECT`/`DISCONNECT`/`CHANGEUSER`, `QUERY_DCL`, `QUERY_DDL`, 그 외 `QUERY` | 대기 (유실 없음) |
| DML (`SELECT`/`INSERT`/`UPDATE`/`DELETE` 등) | **버림** + `Server_audit_events_lost` 증가 + 에러 로그 경고(초당 1회로 제한) |

### 5.4 상태 변수 (MariaDB 호환 + 확장)

| 변수 | 출처 |
|---|---|
| `Server_audit_active` | MariaDB 호환 |
| `Server_audit_current_log` | MariaDB 호환 |
| `Server_audit_last_error` | MariaDB 호환 |
| `Server_audit_writes_failed` | MariaDB 호환 |
| `Server_audit_events_written` / `_filtered` / `_lost` | 확장 |

### 5.5 로그 포맷
- 2.2절의 RDS 포맷을 그대로 출력한다. 필드 순서, 구분자, 따옴표·이스케이프 규칙, 타임스탬프 형식 모두 RDS 골든 파일과 일치해야 한다.
- 문자셋: 쿼리 텍스트는 클라이언트 문자셋 그대로 기록하는 MariaDB 동작을 따를지, utf8mb4로 변환할지 Phase 0 결과를 보고 결정한다.

### 5.6 민감정보 마스킹
- RDS/MariaDB와 같은 방식으로 비밀번호를 가린다 (예: `IDENTIFIED BY '*****'` 형태, 정확한 표기는 Phase 0에서 확인).
- 대상: `CREATE USER`, `ALTER USER`, `SET PASSWORD`, `GRANT ... IDENTIFIED BY`, `CHANGE REPLICATION SOURCE TO ... SOURCE_PASSWORD` 등
- 구현: 서버가 general log용으로 만드는 재작성 쿼리를 받을 수 있으면 우선 사용하고, 아니면 플러그인 자체 패턴 마스킹을 쓴다.

### 5.7 로그 파일 관리
- 크기 기반 로테이션: `server_audit.log` → `server_audit.log.1` → … → `server_audit.log.N` (규칙은 RDS와 동일하게)
- `server_audit_file_rotations = 0`이면 로테이션하지 않음 (MariaDB 동작)
- 쓰기 실패(디스크 풀 등) 시 서버는 계속 동작하고, `Server_audit_writes_failed` 증가 + 에러 로그 경고

### 5.8 보안·관리
- 변수 변경은 `SYSTEM_VARIABLES_ADMIN` 권한 보유자만 가능
- 무단 제거 방지: `--server-audit=FORCE_PLUS_PERMANENT` 로드 옵션 권장
- 감사 설정 변경(`SET GLOBAL server_audit_*`) 자체도 감사 로그에 남도록 함

---

## 6. 아키텍처

```
 ┌──────────── mysqld ─────────────────────────────────────────────┐
 │  Session threads (N)                                            │
 │   └─ event_notify(thd, class, event)                            │
 │        ├─ 1) server_audit_logging / events 마스크 확인 (빠른 거부)  │
 │        ├─ 2) incl/excl users 필터          ← 설정 스냅샷 (RCU)    │
 │        ├─ 3) sql_command → DDL/DML/DCL 분류                      │
 │        ├─ 4) 비밀번호 마스킹, query_log_limit 적용                  │
 │        ├─ 5) RDS 포맷 한 줄로 직렬화 (thread-local 버퍼)            │
 │        └─ 6) 링 버퍼에 추가                                        │
 │                      ▼                                          │
 │             ┌──────────────────┐                                 │
 │             │   Ring Buffer    │                                 │
 │             └────────┬─────────┘                                 │
 │                      ▼                                          │
 │        Writer thread ─ batch write ─▶ server_audit.log           │
 │                        └─ rotate (size / rotate_now)             │
 └─────────────────────────────────────────────────────────────────┘
```

- MariaDB 원본은 세션 스레드에서 잠금을 잡고 바로 파일에 쓴다. 이 플러그인은 **출력 결과는 같게, 쓰기 경로만 비동기로** 바꿔 성능을 높인다.

### 6.1 소스 구성

```
plugin/server_audit/
├── CMakeLists.txt
├── server_audit.cc          # 플러그인 선언, init/deinit, event_notify 진입점
├── sysvars.{h,cc}           # 시스템/상태 변수 (RDS 호환 + 확장)
├── event_extractor.{h,cc}   # MySQL 이벤트 → 내부 레코드 변환
├── command_class.{h,cc}     # sql_command → DDL/DML/DCL 분류표
├── user_filter.{h,cc}       # incl/excl users, 설정 스냅샷
├── masking.{h,cc}           # 비밀번호 마스킹
├── formatter_rds.{h,cc}     # RDS 포맷 직렬화, 이스케이프
├── ring_buffer.{h,cc}       # 다중 생산자/단일 소비자 버퍼
└── log_writer.{h,cc}        # writer 스레드, 파일 I/O, 로테이션

mysql-test/suite/server_audit/   # MTR 테스트 + RDS 골든 파일
```

---

## 7. 개발 환경

| 항목 | 내용 |
|---|---|
| 대상 OS | **Amazon Linux 2023** x86_64 |
| 개발 PC | Windows 11 → **Docker**(amazonlinux:2023 이미지)에서 빌드 |
| 컴파일러 | AL2023 기본 GCC 11, CMake 3.22 |
| 소스 | `mysql-server` GitHub **`mysql-8.4.7`** 태그 |
| 빌드 방식 | MySQL 소스 트리 `plugin/server_audit/` 추가 → `MYSQL_ADD_PLUGIN(server_audit ... MODULE_ONLY)` 로 `.so`만 빌드 |
| 동작 테스트 서버 | Docker의 MySQL 8.4.7 서버 |
| 비교 기준 환경 | Docker의 **MariaDB + `server_audit` 플러그인** (RDS 인스턴스 대체) |
| 참조 소스 | MariaDB `plugin/server_audit/server_audit.c` |
| 테스트 | MTR, sysbench, 골든 파일 비교 스크립트 |

---

## 8. 단계별 개발 계획

### Phase 0. 기준 수립 및 PoC (1.5주)
- [ ] MySQL 8.4.x 소스 빌드 (Release + Debug)
- [ ] `audit_null` 빌드·설치로 이벤트 필드 값 덤프
- [ ] **RDS for MySQL 8.4 인스턴스에서 테스트 시나리오 실행 → 골든 로그 수집** (2.3절 확인 사항 전체)
- [ ] MariaDB `server_audit.c`의 포맷·이스케이프·마스킹·분류 로직 분석
- [ ] `queryid`, 재작성 쿼리(마스킹), 접속 실패 시 사용자 정보 확보 경로 검증
- 산출물: RDS 포맷 명세서, 골든 파일 세트, 이벤트 매핑표

### Phase 1. MVP — RDS 포맷 출력 (2주)
- [ ] 플러그인 골격, `server_audit_logging`, `server_audit_events`, `server_audit_file_path`
- [ ] `CONNECT`/`DISCONNECT`/`FAILED_CONNECT`/`CHANGEUSER`/`QUERY` 기록
- [ ] RDS 포맷 직렬화 + 이스케이프
- [ ] 동기식 파일 쓰기 (단순 mutex 버전)
- [ ] 골든 파일 비교 테스트 통과
- 산출물: `server_audit.so` v0.1

### Phase 2. RDS 기능 동등성 (2주)
- [ ] `QUERY_DDL`/`QUERY_DML`/`QUERY_DML_NO_SELECT`/`QUERY_DCL` 분류
- [ ] `incl_users`/`excl_users` 필터, 런타임 변경
- [ ] `query_log_limit`, 비밀번호 마스킹
- [ ] `file_rotate_size`, `file_rotations`, `file_rotate_now`
- [ ] MariaDB 호환 상태 변수
- [ ] **RDS 옵션 조합별 비교 테스트** (events × users 필터 × limit)
- 산출물: v0.2 (RDS 기능 동등)

### Phase 3. 성능 구조 (2주)
- [x] 버퍼 + writer 스레드 비동기화, `write_strategy`, `buffer_size`
- [x] thread-local 직렬화 버퍼로 메모리 할당 최소화
- [x] sysbench 측정: 미설치 / `CONNECT` / `CONNECT,QUERY_DCL,QUERY_DDL` / `CONNECT,QUERY`
- [x] 참고: MariaDB 원본 방식(동기 쓰기)과 성능 비교
- 산출물: 성능 보고서 [docs/PERFORMANCE.md](docs/PERFORMANCE.md)

### Phase 4. 운영 기능·안정화 (2주)
- [x] 쓰기 실패/디스크 풀 처리, 서버 종료·언인스톨 시 버퍼 비우기 보장
- [ ] 장시간 부하(24h+) (ASAN/TSAN은 완료)
- [ ] Replication(완료) / Group Replication 환경 확인
- [ ] 문서: 설치 가이드, **RDS 설정 → 이 플러그인 설정 대응표**, 포맷 명세, 운영 가이드
- 산출물: v1.0 후보

### Phase 5. 패키징·연동 (1주)
- [ ] Docker 기반 재현 가능한 빌드, 8.4.x 새 버전 출시 시 CI 자동 빌드 + 회귀 테스트
- [ ] RPM/DEB 또는 tarball
- [ ] 수집기 연동 예시: CloudWatch Agent(→ RDS와 같은 CloudWatch Logs 그룹 구조), Fluent Bit, Filebeat
- [ ] RDS 감사 로그용 기존 파서/쿼리(CloudWatch Logs Insights 등)가 그대로 동작하는지 검증

**총 예상 기간: 약 10~11주 (1인 기준)**

### 2차 후보 기능 (MariaDB 원본에는 있으나 RDS엔 없는 기능)
- `TABLE` 이벤트 (`READ`/`WRITE`/`CREATE`/`DROP`/`ALTER`/`RENAME`)
- `server_audit_output_type = syslog` 및 syslog 관련 변수
- `server_audit_incl_users`의 `user@host` 형식 확장
- `server_audit_query_log_limit` 외 쿼리 기록 제외 옵션

---

## 9. 테스트 계획

| 구분 | 내용 | 도구 |
|---|---|---|
| **포맷 호환성** | 같은 시나리오를 RDS와 이 플러그인에서 실행 → 가변 필드(시간, ID, 호스트명) 제외 후 줄 단위 비교 | 비교 스크립트 + 골든 파일 |
| 단위 | 이스케이프(따옴표, 백슬래시, 줄바꿈, 한글), 명령 분류표, 사용자 필터, 마스킹 | GoogleTest |
| 기능 | 이벤트별 기록, 변수 런타임 변경, 로테이션 | MTR |
| 보안 | 비밀번호 노출 없음, 파일 권한, 권한 없는 사용자의 변수 변경 차단 | MTR |
| 성능 | TPS/지연시간, connect-heavy 부하 | sysbench |
| 안정성 | 장시간 부하, 디스크 풀, 로테이션 중 부하, 강제 종료 | 스크립트, ASAN/TSAN |
| 연동 | RDS용 파서·대시보드·Logs Insights 쿼리 재사용 | CloudWatch Agent, Fluent Bit |

**호환성 테스트 시나리오 예시**
- 로그인 성공 / 비밀번호 오류 / 존재하지 않는 사용자 / 권한 없는 DB 접속
- DDL·DML·DCL 각 유형, 주석으로 시작하는 쿼리, 여러 줄 쿼리, 따옴표·한글 포함 쿼리
- 1024자 초과 쿼리, 에러가 나는 쿼리
- Prepared statement, 저장 프로시저 호출, multi-statement
- `CHANGE USER`, 세션 종료, 강제 `KILL`

---

## 10. 리스크 및 대응

| 리스크 | 영향 | 대응 |
|---|---|---|
| RDS 포맷의 세부 규칙이 문서화되어 있지 않음 | 파서 호환성 깨짐 | Phase 0에서 실제 RDS 출력으로 골든 파일 구축, MariaDB 소스로 규칙 확인 |
| RDS 버전 업데이트로 포맷 변경 | 호환성 차이 발생 | 기준 RDS 버전을 명시, 정기적으로 골든 파일 재검증 |
| MySQL Audit API로 얻을 수 없는 필드 (예: queryid, 실패 접속의 사용자명) | 일부 필드 불일치 | Phase 0에서 확인, 불가 시 대체값 정의 후 문서화 |
| 서버 마이너 업그레이드 시 ABI 불일치 | 로드 실패/크래시 | 서버 버전과 1:1 빌드, CI 자동 재빌드·회귀 테스트 |
| 플러그인 버그로 mysqld 크래시 | 서비스 장애 | 콜백 내 최소 로직, ASAN/TSAN, 단계적 배포 |
| 감사 로깅 성능 저하 | 응답 지연 | 비동기 쓰기, 필터 조기 적용, 성능 기준 측정 |
| 비밀번호 마스킹 누락 | 보안 사고 | 대상 SQL 전수 목록화, 테스트 케이스화 |
| 플러그인 이름 `server_audit`가 MariaDB와 같음 | 혼동 | 버전 문자열·문서에 "MySQL 8.4용 독립 구현"임을 명시 |

---

## 11. 결정 사항

1. 운영 대상 MySQL 8.4 **정확한 마이너 버전**과 OS => 8.4.7, al2023
2. 비교 기준용 **RDS for MySQL 테스트 인스턴스** 준비 가능 여부와 기준 RDS 엔진 버전 => NO
3. 플러그인 이름을 `server_audit`(RDS/MariaDB 변수명과 완전히 같음)로 확정할지, 다른 이름을 쓸지 => 확정
4. 기본 `server_audit_events` 값 (RDS 권장 운영값 기준, 예: `CONNECT,QUERY_DCL,QUERY_DDL`) => CONNECT
5. 이벤트 유실 허용 여부 (`ASYNC` vs `PERFORMANCE` 기본값) => 버퍼가 가득 찼을 때 DML 기록은 버림. 이벤트 중요도별 차등 처리
6. 로그 수집 경로 (CloudWatch Logs / ELK / Splunk 등) 및 보관 기간 => CloudWatch Logs
7. 규정 준수 요건 (개인정보보호법, ISMS-P, 전자금융감독규정 등) => 없음
8. 배포 형태 (사내 전용 vs 오픈소스 공개 — GPLv2 의무 검토) => 사내 전용 → 2026-11-30 GitHub 공개 저장소로 변경 (bylee5/mysql-server-audit, v0.2.0부터)
9. (2026-11-30 추가) MySQL 9.7 지원 => 진행. 같은 소스로 버전별 빌드. 9.x 전용 명령 분류: `LIBRARY` = DDL, `MASKING POLICY` = DCL
10. (2026-11-30 추가) MySQL 26.10.0 지원 => 진행. v0.4.0으로 릴리스

---

## 12. 진행 상황 (2026-11-30 기준)

### 완료
- **Phase 0**: AL2023 + MySQL 8.4.7 소스 빌드 환경(Docker), MySQL 8.4.7 Audit API 분석, MariaDB `server_audit.c` 규칙 분석, MariaDB 11.4 기준 출력 수집
  - 확인 결과: MySQL 8.4는 감사 플러그인에 **서버가 비밀번호를 가린 쿼리**(`<secret>`)를 넘겨 줌 → `*****`로 바꿔 MariaDB 표기와 일치시킴
  - 현재 DB는 `mysql_thd_attributes` 컴포넌트 서비스로 조회 (서버 내부 구조체 직접 접근 없음)
  - `queryid`는 MariaDB가 MySQL에서 동작할 때와 같이 플러그인 자체 카운터 사용 → 내부 필드 접근 불필요
- **Phase 1 (MVP)**: 전체 완료
- **Phase 2 (RDS 기능 동등)**: DDL/DML/DCL 분류, incl/excl users, query_log_limit, 마스킹, 로테이션(크기/즉시/개수), MariaDB 호환 상태 변수 완료
- **Phase 3 (2026-11-30)**: 버퍼 + writer 스레드 비동기 쓰기, `write_strategy`(중요도별 처리 포함), `buffer_size`
  - sysbench 측정: `CONNECT` -0.6~-1.1%, `CONNECT,QUERY` -5.9~-11.3% → 목표(3%/15%) 달성. SYNC(MariaDB 방식)는 -24~-29%
  - 측정 중 개선: 사용자 필터 조회의 전역 락 제거, writer 묶음 쓰기(최대 10ms 지연)
  - 버퍼 포화 검증: ASYNC는 DML만 버리고 접속·DDL은 모두 기록 (12/12 통과)
  - 보고서: [docs/PERFORMANCE.md](docs/PERFORMANCE.md)
- **MySQL 9.7.4 지원 (2026-11-30, v0.3.0)**
  - 감사 플러그인 API(`plugin_audit.h`), `mysql_thd_attributes` 서비스는 8.4.7과 동일 → 코드 변경 없이 빌드됨
  - 9.x 전용 명령 분류 추가: `CREATE/ALTER/DROP LIBRARY` = `QUERY_DDL`, `CREATE/DROP MASKING POLICY` = `QUERY_DCL` (빌드 시 `my_sqlcommand.h`로 자동 감지)
  - 빌드 환경: 9.7은 curl, WebAuthn(libudev) 개발 라이브러리를 요구 → 플러그인과 무관하므로 `-DWITH_CURL=none -DWITH_AUTHENTICATION_WEBAUTHN=OFF`
  - 빌드·테스트 스크립트에 `MYSQL_VERSION` 인자 추가, 결과물은 `out/mysql-<버전>/`
- **MySQL 26.10.0 지원 (2026-11-30, v0.4.0)**
  - 감사 플러그인 API, `plugin.h`, 이벤트 전달 코드, `my_sqlcommand.h`가 9.7.4와 동일 → 코드·빌드 환경 변경 없이 빌드됨
- **바이너리 프로토콜·`CHANGEUSER` 검증 (2026-12-03, v0.4.1)**
  - 테스트 클라이언트 추가: `tests/client/audit_client.c` (libmysqlclient, 이미지 `sa-client`). `COM_STMT_PREPARE/EXECUTE/SEND_LONG_DATA`, `COM_CHANGE_USER` 전송
  - `COM_STMT_EXECUTE`: 값이 채워진 문장으로 실행마다 1건 기록, 오류 코드·비밀번호 마스킹·이벤트 필터 정상
  - 버그 수정: 실패한 `COM_STMT_PREPARE`(구문 오류, 권한 오류)가 기록되지 않았음. 서버가 STATUS 이벤트에 빈 쿼리를 넘기기 때문 → `GENERAL_ERROR` 이벤트의 문장 텍스트·명령 종류를 스레드별로 보관했다가 사용
  - `CHANGEUSER`: 새 사용자·DB, 실패 시 오류 코드(1045), 연결 ID 유지, `excl_users` 적용 확인
- **평문 비밀번호 마스킹 (2026-12-03)**
  - 평문이 남던 경우: 구문 오류 문장(`CREATE USERR ... IDENTIFIED BY '...'`), **저장 프로그램 본문**(`CREATE PROCEDURE/EVENT ... IDENTIFIED BY '...'`, 성공해도 서버가 다시 쓰지 않음), 실패한 `IDENTIFIED WITH ... AS '<hash>'`. `START REPLICA ... PASSWORD`는 `<secret>`이 정규화되지 않았음
  - 키워드 기반 마스킹(`append_escaped_mask_credentials`)으로 대체: `PASSWORD`로 끝나는 단어, `IDENTIFIED [WITH x] BY/AS`, `REPLACE` 뒤 문자열. 따옴표 안 키워드 무시, `''`·`\'` 이스케이프 처리(MariaDB 방식은 `'it''s'`의 뒷부분이 남았음)
  - 적용 대상: 서버가 다시 쓰는 명령(`<secret>` 없을 때), 저장 프로그램 생성 명령, 실패한 모든 문장
- **디스크 풀 (2026-12-03)**: `tests/integration/diskfull.sh` (tmpfs, 전략 4개 × 11개 검사)
  - 수정 전: 오류 로그 폭주(SYNC에서 쿼리 3000건 → 3024줄), 잘린 줄이 파일에 남음, 유실이 `events_lost`에 집계되지 않음, 회복 후에도 `last_error` 유지
  - 수정: 실패한 쓰기는 `ftruncate`로 되돌림(실제 파일 크기 기준이라 logrotate `copytruncate` 뒤에도 NUL로 늘어나지 않음), 유실 집계, 실패 메시지 최대 60초에 1번 + 회복 메시지 1번(성공/실패가 오가도 분당 최대 2줄), 회복 시 `last_error` 비움
  - 서버는 모든 전략에서 쿼리를 계속 처리(3000건 1~3초), 공간이 생기면 자동 재개
- **복제 (2026-12-03)**: `tests/integration/replication.sh` (GTID, 멀티스레드 applier, replica 재시작) 3개 버전 모두 15/15
  - 복제로 적용된 변경은 replica에 기록되지 않음(applier는 감사 이벤트를 만들지 않음). source에는 복제 사용자의 접속·초기화 문장이 기록됨
- **ASAN/TSAN (2026-12-03)**: `scripts/sanitize.sh`, `tests/integration/sanitize.sh`
  - 단위 테스트 ASAN+UBSAN, TSAN 모두 경고 없음
  - 플러그인만 계측하고 공식 mysqld에 런타임을 LD_PRELOAD(mysqld의 파일 capability 때문에 복사본으로 실행). ASAN·TSAN 각각: 기능 검증 57/57, sysbench 동시 부하(read_write 8스레드 + 접속 반복 8스레드, 60초) + 로그 회전·파일 전환·필터 변경 반복, 정상 종료(ASAN 누수 검사) → 플러그인 관련 보고 0건
  - TSAN은 계측되지 않은 mysqld 내부(InnoDB `os_event`, `memcpy` 등)에서 오탐을 수백 건 보고함 → 플러그인 프레임이 있는 보고만 실패로 셈. TSAN mysqld는 매우 느려 타임존 적재를 건너뛰고(`MYSQL_INITDB_SKIP_TZINFO`), 경고가 있으면 종료 코드 66을 돌려주므로 `exitcode=0`
  - GCC 11 TSAN은 `pthread_cond_clockwait`를 가로채지 못해 `wait_for`에서 가짜 이중 잠금·경합을 보고함 → TSAN 빌드에서만 libstdc++가 `pthread_cond_timedwait`를 쓰게 함
- 테스트
  - 8.4.7: 단위 149개, 기능 검증 57개, 디스크 풀 44개, 복제 15개 통과
  - 9.7.4: 단위 156개, 기능 검증 64개(9.x 명령 7개 포함), 디스크 풀 44개, 복제 15개 통과. MariaDB 비교에서 8.4.7과 출력 차이는 클라이언트 동작 1줄뿐
  - 26.10.0: 단위 156개, 기능 검증 64개, 디스크 풀 44개, 복제 15개 통과. MariaDB 비교 출력이 9.7.4와 동일
- 문서: [README.md](README.md), [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) (MariaDB/RDS와의 차이)

### 남은 작업
- [ ] EC2(AL2023)에서 성능 재측정 (이번 측정은 Docker Desktop, InnoDB 데이터는 tmpfs)
- [x] `server_audit_buffer_size` 기본값 1MB → 8MB (2026-11-30 결정. 정상 디스크에서도 초당 9만 이벤트일 때 드물게 DML 기록이 버려졌음)
- [x] 바이너리 프로토콜 prepared statement(`COM_STMT_EXECUTE`) 기록 검증 (2026-12-03, 실패한 `COM_STMT_PREPARE` 미기록 버그 수정)
- [x] `CHANGEUSER` 검증 (2026-12-03, 테스트 클라이언트 `tests/client`)
- [x] 서버가 비밀번호를 가리지 못한 문장의 평문 기록 (2026-12-03, 키워드 기반 마스킹)
- [x] Phase 4 일부: ASAN/TSAN, 디스크 풀, Replication (2026-12-03)
- [ ] Phase 4 나머지: 24시간 이상 부하, Group Replication
- [ ] Phase 5: AL2023 실제 서버(MySQL 공식 el9 RPM)에 설치 검증, RPM 패키징, CloudWatch Agent 실연동
- [ ] 2차: TABLE 이벤트, syslog 출력, PROXY_CONNECT

---

## 13. 참고 자료
- AWS RDS 사용자 가이드 — *MariaDB Audit Plugin support for MySQL* (옵션 설정, 로그 포맷)
- AWS RDS 사용자 가이드 — MySQL 데이터베이스 로그 파일 / CloudWatch Logs 게시
- MariaDB Knowledge Base — *MariaDB Audit Plugin* (Log Format, System Variables, Status Variables)
- MariaDB 소스: `plugin/server_audit/server_audit.c`
- MySQL 8.4 Reference Manual — *Writing Audit Plugins*
- MySQL 소스: `include/mysql/plugin_audit.h`, `plugin/audit_null/audit_null.cc`, `sql/sql_audit.cc`
