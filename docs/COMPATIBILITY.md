# RDS / MariaDB server_audit와의 호환성

기준 모델: AWS RDS for MySQL `MARIADB_AUDIT_PLUGIN`. 이 기능의 원본은 MariaDB `server_audit`입니다.
RDS 인스턴스를 직접 쓸 수 없어서, **MariaDB 11.4 + `server_audit`** 출력을 기준으로 비교했습니다(`tests/integration/run.sh`).

## 동일한 부분

- 필드 구성과 순서: `timestamp,serverhost,username,host,connectionid,queryid,operation,database,object,retcode`
- 타임스탬프 형식 `YYYYMMDD HH:MM:SS`(mysqld 프로세스의 로컬 시간대)
- operation 값: `CONNECT`, `FAILED_CONNECT`, `DISCONNECT`, `CHANGEUSER`, `QUERY`. 쿼리는 DDL·DML·DCL 분류와 관계없이 항상 `QUERY`로 기록
- 쿼리 이스케이프: `\b \t \n \f \r ' \`를 백슬래시로 이스케이프하고, 멀티바이트 문자는 그대로 둠
- 비밀번호는 `*****`로 표시. 예: `IDENTIFIED BY *****`
- `server_audit_query_log_limit`: 입력을 먼저 자르고, 이스케이프 후 출력도 제한 길이를 넘지 않게 함
- host가 비어 있으면 IP를 대신 기록
- 로테이션 파일 이름(`server_audit.log.1`, …, 보관 개수가 10 이상이면 `.01`처럼 자릿수 맞춤)과 로테이션 시점(파일이 제한 크기에 도달한 뒤 다음 줄을 쓰기 전)
- 시스템 변수 이름과 의미: `logging`, `events`, `incl_users`, `excl_users`, `file_path`, `file_rotate_size`, `file_rotations`, `file_rotate_now`, `query_log_limit`, `output_type`
- 상태 변수: `Server_audit_active`, `Server_audit_current_log`, `Server_audit_last_error`, `Server_audit_writes_failed`

## 다른 부분

### MySQL 서버 동작에서 오는 차이
RDS도 MySQL 위에서 동작하므로 RDS에서도 같을 가능성이 높지만, RDS에서 직접 확인하지는 못했습니다.

| 항목 | 이 플러그인 (MySQL 8.4) | MariaDB |
|---|---|---|
| 쿼리 텍스트 | MySQL 서버가 감사 플러그인에 넘겨 주는 텍스트를 그대로 사용한다. 비밀번호가 들어간 문장과 GRANT는 서버가 다시 작성한 형태로 기록된다. 예: ``GRANT ... ON `shop`.* ...`` | 클라이언트가 보낸 원문 |
| `PREPARE s FROM '...'` | `PREPARE s FROM ...` (서버가 원문을 가림) | 원문 |
| `EXECUTE s USING @a` | 실제로 실행된 문장(값이 채워진 형태). 예: `SELECT v FROM t WHERE id=1` | `EXECUTE` 문 |
| 바이너리 프로토콜 (`COM_STMT_EXECUTE`, JDBC `useServerPrepStmts` 등) | 실행마다 값이 채워진 문장을 1건씩 기록. 서버가 값을 문자열 리터럴로 채움. 예: `SELECT v FROM t WHERE id = '1'`, NULL은 `NULL`, `COM_STMT_SEND_LONG_DATA` 값도 포함. 성공한 `COM_STMT_PREPARE`는 기록하지 않고, 실패한 것만 오류 코드와 함께 기록 | MariaDB와 직접 비교하지 않음 |
| `COM_CHANGE_USER` | `CHANGEUSER` 레코드에 새 사용자와 새 DB를 기록하고, 연결 ID는 유지. 실패하면 오류 코드(예: 1045)를 기록하고, 연결이 끊긴 뒤의 `DISCONNECT`는 원래 사용자로 기록됨 | MariaDB와 직접 비교하지 않음 |
| 인증 실패 후 | `FAILED_CONNECT`만 기록 (MySQL 서버가 연결 종료 이벤트를 보내지 않음) | `FAILED_CONNECT` 다음에 `DISCONNECT` |
| `mysql` 8.4 클라이언트 접속 시 | 클라이언트가 자동으로 보내는 `select @@version_comment limit 1`, `select $$`(1064 오류)가 기록됨 | `mariadb` 클라이언트는 이런 문장을 보내지 않음 |

### MySQL 버전 간 차이 (8.4.7 / 9.7.4 / 26.10.0)

같은 시나리오(`tests/integration/run.sh`)에서 8.4.7과 9.7.4의 플러그인 출력은 아래 한 줄만 다릅니다. 이 차이는 플러그인이 아니라 서버나 클라이언트 쪽에서 생깁니다. 26.10.0의 출력은 9.7.4와 완전히 같습니다. 26.10.0의 감사 플러그인 API와 SQL 명령 목록도 9.7.4와 같으므로, 아래 표의 9.7.4 항목은 26.10.0에도 그대로 해당합니다.

| 항목 | 8.4.7 | 9.7.4 |
|---|---|---|
| `mysql -e "USE shop; ..."` | 클라이언트가 `USE`를 자체 처리하고 `SELECT DATABASE()`를 보냄 → `'SELECT DATABASE()'` 기록 | 9.7 클라이언트는 `USE shop` 문장을 서버로 보냄 → `'USE shop'` 기록 |
| `CREATE/DROP MASKING POLICY` | 명령 없음 | Community에는 마스킹 컴포넌트가 없어 오류 6561로 실패하지만, 구문 분석은 통과하므로 `QUERY_DCL`로 분류되어 오류 코드와 함께 기록됨 |
| `CREATE/ALTER/DROP LIBRARY` | 명령 없음 | Community에서도 실행됨. `QUERY_DDL`로 기록 |

### 구현상 차이

| 항목 | 이 플러그인 | MariaDB |
|---|---|---|
| `queryid` | 기록되는 쿼리마다 1씩 증가하는 플러그인 자체 카운터 (서버 재시작 시 다시 시작) | MySQL에서 동작할 때도 플러그인 자체 카운터를 쓰지만, 기록하지 않는 이벤트에서도 증가함 |
| DCL 문장의 `database` 필드 | 세션의 현재 DB | `mysql`로 기록되는 경우가 있음 |
| 비밀번호 마스킹 | 서버가 `<secret>`으로 바꿔 준 것은 `*****`로 바꿈. 서버가 바꾸지 못한 문장(구문 오류, 저장 프로그램 본문, 실패한 계정 문장)은 키워드 기반으로 가림: `PASSWORD`로 끝나는 단어 뒤(`=`/`(` 허용, `PASSWORD FOR <user> =` 포함), `IDENTIFIED [WITH <plugin>] BY/AS`, `REPLACE` 뒤의 따옴표 문자열을 `*****`로. 따옴표 문자열과 식별자 안의 키워드는 무시하고, `''`·`\'`로 이스케이프한 비밀번호도 끝까지 가림. 실패한 문장은 명령 종류와 관계없이 적용(예: `UPDATE t SET password='x'`가 실패하면 `password = *****`) | 정해진 명령에서만 키워드로 가림. `'it''s'`처럼 따옴표를 두 번 쓴 비밀번호는 뒷부분이 남음. 저장 프로그램 본문은 가리지 않음 |
| 명령 분류 | MariaDB 분류에 더해, `CREATE/ALTER/DROP EVENT`는 `QUERY_DDL`, `ALTER USER`·`SET PASSWORD`·`SET DEFAULT ROLE`은 `QUERY_DCL`로 분류 | 위 문장들은 `QUERY`로만 기록됨 |
| MySQL 9.x 이상(9.7, 26.10) 전용 명령 | `CREATE/ALTER/DROP LIBRARY`는 `QUERY_DDL`, `CREATE/DROP MASKING POLICY`는 `QUERY_DCL`. `SHOW CREATE ...`는 `QUERY`로만 기록 | 해당 명령 없음 |
| `server_audit_logging` 기본값 | `ON` (플러그인을 설치하면 바로 기록) | `OFF` |
| `QUERY_DML_SELECT` (0.6.0 부터) | SELECT 문장만 기록 (`QUERY_DML` 에서 `QUERY_DML_NO_SELECT` 를 뺀 것). `INSERT ... SELECT` 같은 쓰기 문장은 포함하지 않음 | 없는 값 |
| `QUERY_SYNTAX_ERROR` (0.7.0 부터) | 구문 오류(1064, 1149)로 실패한 문장을 종류와 관계없이 기록. 앞부분에서 구문 오류가 나면 서버가 문장 종류를 정하지 못해(예: `SELEC 1`, `CREAT TABLE ...`, `CREATE TABLE t (id INT`) `QUERY_DDL`·`QUERY_DCL`·`QUERY_DML*` 로는 기록되지 않고 `QUERY` 일 때만 기록되므로, 분류별로 기록하면서 구문 오류도 남기려면 함께 지정. 예: `CONNECT,QUERY_DDL,QUERY_DCL,QUERY_SYNTAX_ERROR`. 다른 오류(권한, 테이블 없음 등)는 문장 종류로 판단 | 없는 값 |
| `server_audit_events` 기본값 | `CONNECT` | 빈 값(모든 이벤트) |
| incl/excl 목록이 겹칠 때 | `incl_users`가 우선한다는 결과는 같음. 다만 겹치는 사용자를 다른 목록에서 자동으로 지우거나 경고를 띄우지는 않음 | 자동으로 정리하고 경고를 띄움 |
| 시작 옵션 | `mysqld --initialize`에서는 플러그인이 적재되지 않으므로 `loose-` 접두어가 필요함 | — |

### 운영 상황별 동작

#### 로그 디스크가 가득 찼을 때 (`tests/integration/diskfull.sh`)
- 서버는 쿼리를 계속 처리합니다. 모든 쓰기 전략(SYNC 포함)에서 쿼리가 멈추거나 실패하지 않습니다.
- 쓰지 못한 이벤트는 버리고 `Server_audit_events_lost`에 더합니다. `Server_audit_writes_failed`가 늘고, `Server_audit_last_error`에 오류가 표시되며, `Server_audit_active`는 `OFF`가 됩니다. `ASYNC_NOLOSS`도 이때는 이벤트를 버립니다. 기다리면 서버 전체가 멈추기 때문입니다.
- 쓰는 도중에 실패하면 이미 쓴 부분을 잘라 내므로, 파일에 잘린 줄이 남지 않습니다. 실제 파일 크기를 기준으로 자르므로 logrotate `copytruncate`로 파일이 비워진 뒤에도 안전합니다.
- 공간이 생기면 따로 조치하지 않아도 다음 기록부터 다시 씁니다. 이때 `Server_audit_last_error`가 비워지고 `Server_audit_active`는 `ON`으로 돌아옵니다.
- 오류 로그에는 실패 메시지를 최대 60초에 1번 남기고, 알린 실패가 회복되면 "works again" 메시지와 그동안 유실된 건수를 1번 남깁니다. 디스크가 거의 차서 쓰기가 성공과 실패를 오가도 분당 최대 2줄입니다.

#### 복제 환경 (`tests/integration/replication.sh`)
- source와 replica 모두에 설치해도 복제에 영향이 없습니다(GTID, 멀티스레드 applier, replica 재시작에서 확인).
- source: 복제 사용자의 `CONNECT`와, replica가 접속할 때 보내는 `SELECT UNIX_TIMESTAMP()`, `SET @source_heartbeat_period = ...` 같은 문장이 `QUERY`로 기록됩니다. binlog 전송(`Binlog Dump GTID`)은 기록하지 않습니다.
- replica: `CHANGE REPLICATION SOURCE TO ...`(비밀번호는 `*****`), `START/STOP REPLICA`와 replica에 직접 접속한 클라이언트의 문장이 기록됩니다. **복제로 적용된 변경은 replica에 기록되지 않습니다.** applier는 클라이언트 명령을 거치지 않아 감사 이벤트가 생기지 않기 때문입니다. 변경 기록은 변경을 실행한 source의 로그에서 확인하세요.
- 플러그인 설정(`SET GLOBAL server_audit_*`)은 복제되지 않으므로 서버마다 설정합니다.

### 미구현 (2차 후보)
- `TABLE` 이벤트(`READ`/`WRITE`/`CREATE`/`DROP`/`ALTER`/`RENAME`). 값은 받아들이지만 아무것도 기록하지 않음
- syslog 출력과 `server_audit_syslog_*` 변수
- `PROXY_CONNECT` 레코드
- `server_audit_mode`

### 추가 기능 (RDS/MariaDB에 없음)
- `server_audit_write_strategy`(`ASYNC`/`ASYNC_NOLOSS`/`PERFORMANCE`/`SYNC`), `server_audit_buffer_size`, `server_audit_file_mode`
- `Server_audit_events_written`, `Server_audit_events_lost`
