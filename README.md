# server_audit for MySQL Community 8.4 / 9.7 / 26.10

MySQL Community Server 8.4, 9.7, 26.10용 감사(audit) 로그 플러그인입니다.
로그 포맷과 시스템 변수는 **AWS RDS for MySQL의 감사 기능(`MARIADB_AUDIT_PLUGIN`)** 과 같습니다. 이 기능의 원본은 MariaDB `server_audit` 플러그인입니다.

- 대상: MySQL Community **8.4.7**, **9.7.4**, **26.10.0** / Amazon Linux 2023 (x86_64). 소스는 하나이고, 서버 버전마다 따로 빌드합니다
- 라이선스: GPLv2 ([LICENSE](LICENSE)). MySQL 플러그인은 서버와 링크되므로 GPLv2를 따른다
- 현재 버전: 0.7.0
- 진행 상황과 남은 작업: [PLAN.md](PLAN.md) 12장
- RDS/MariaDB와 다른 점: [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md)

## 로그 예시

```
20261127 05:12:19,db-prod-01,app,10.0.0.5,15,0,CONNECT,shop,,0
20261127 05:12:20,db-prod-01,app,10.0.0.5,16,23,QUERY,shop,'UPDATE orders SET status=\'PAID\' WHERE id=7',0
20261127 05:12:20,db-prod-01,app,10.0.0.5,18,29,QUERY,shop,'SELECT * FROM no_such_table',1146
20261127 05:12:18,db-prod-01,root,10.0.0.7,12,11,QUERY,,'CREATE USER \'app\'@\'%\' IDENTIFIED BY *****',0
20261127 05:12:20,db-prod-01,hacker,10.0.0.9,23,0,FAILED_CONNECT,,,1045
20261127 05:12:20,db-prod-01,app,10.0.0.5,16,0,DISCONNECT,shop,,0
```

각 줄의 필드: `timestamp,serverhost,username,host,connectionid,queryid,operation,database,object,retcode`

## 빌드

Windows, Linux, macOS 어디서든 Docker만 있으면 됩니다. Windows에서는 Git Bash에서 실행합니다.

```bash
bash scripts/build.sh                        # MySQL 8.4.7용 → out/mysql-8.4.7/server_audit.so
MYSQL_VERSION=9.7.4 bash scripts/build.sh    # MySQL 9.7.4용 → out/mysql-9.7.4/server_audit.so
MYSQL_VERSION=26.10.0 bash scripts/build.sh   # MySQL 26.10.0용 → out/mysql-26.10.0/server_audit.so
```

- 버전마다 처음 실행할 때는 Amazon Linux 2023 이미지에 해당 MySQL 소스를 받아 configure합니다(수십 분 소요). 그 뒤로는 플러그인만 다시 컴파일합니다.
- **플러그인은 서버와 같은 버전의 소스로 빌드해야 합니다.** 다른 버전의 `.so`를 서버에 넣지 마세요. 서버를 올리면 `MYSQL_VERSION`을 바꿔 다시 빌드하고 테스트하세요.
- 서버 버전에만 있는 SQL 명령(9.x의 `LIBRARY`, `MASKING POLICY`)은 빌드할 때 소스의 `my_sqlcommand.h`를 보고 자동으로 분류에 넣습니다.

## 테스트

아래 명령은 모두 `MYSQL_VERSION`(기본값 `8.4.7`)으로 대상 서버 버전을 고릅니다. 결과는 `out/<종류>/mysql-<버전>/`에 저장됩니다.

```bash
bash scripts/build.sh                 # 단위 테스트 (8.4.7: 149개, 9.7.4·26.10.0: 156개)
bash tests/integration/features.sh    # MySQL 컨테이너에서 기능 검증 (8.4.7: 57개, 9.7.4·26.10.0: 64개)
bash tests/integration/diskfull.sh    # 로그 디스크가 가득 찼을 때 전략별 동작 (44개)
bash tests/integration/replication.sh # source/replica 양쪽 설치, GTID 복제 (15개)
bash scripts/sanitize.sh              # ASAN+UBSAN, TSAN 빌드 + 단위 테스트
bash tests/integration/sanitize.sh    # sanitizer 플러그인을 mysqld에 올려 기능 검증·동시 부하·종료
bash tests/integration/run.sh         # MySQL vs MariaDB server_audit 출력 비교 → out/it/
bash tests/perf/run.sh                # sysbench 성능 측정 (약 1시간) → out/perf/
bash tests/perf/saturation.sh         # 버퍼 포화 시 전략별 동작 검증
```

성능 측정 결과는 [docs/PERFORMANCE.md](docs/PERFORMANCE.md)를 참고하세요. 요약하면 `CONNECT`만 기록할 때 TPS 저하는 1% 안팎이고, `CONNECT,QUERY`를 기록할 때는 6~11%입니다.

## 설치

1. 플러그인 파일 복사

   서버 버전에 맞는 파일을 씁니다. 릴리스의 첨부 파일은 `server_audit-<플러그인 버전>-mysql<서버 버전>-al2023-x86_64.so` 형식이고, 설치할 때 `server_audit.so`로 이름을 바꿉니다.

   ```bash
   mysql -NBe 'select @@version'    # 서버 버전 확인 (예: 26.10.0)
   sudo cp server_audit-0.7.0-mysql26.10.0-al2023-x86_64.so $(mysql -NBe 'select @@plugin_dir')/server_audit.so
   sudo chmod 755 $(mysql -NBe 'select @@plugin_dir')/server_audit.so
   ```

2. `my.cnf` 설정

   ```ini
   [mysqld]
   plugin-load-add = server_audit.so
   # 'loose-' 접두어: 플러그인이 아직 적재되지 않은 상태(mysqld --initialize 등)에서도
   # 서버가 모르는 옵션 때문에 기동에 실패하지 않게 한다. 플러그인 옵션에는 모두 붙인다.
   # 오타가 난 옵션도 경고만 남기고 무시되므로, 기동 후 SHOW GLOBAL VARIABLES로 값을 확인한다.

   # 감사 플러그인이 실행 중에 제거되지 않게 막는다(UNINSTALL PLUGIN 불가)
   loose-server-audit = FORCE_PLUS_PERMANENT

   loose-server_audit_logging          = ON
   loose-server_audit_events           = CONNECT
   loose-server_audit_file_path        = /var/lib/mysql/audit/server_audit.log
   loose-server_audit_file_rotate_size = 100000000
   loose-server_audit_file_rotations   = 9
   loose-server_audit_excl_users       =
   ```

   감사 로그 디렉터리는 미리 만들어 둡니다. `mysql` 계정이 쓸 수 있어야 합니다.

3. 재기동하지 않고 설치하려면

   ```sql
   INSTALL PLUGIN server_audit SONAME 'server_audit.so';
   ```

4. 동작 확인

   ```sql
   SHOW GLOBAL STATUS LIKE 'Server_audit%';
   SHOW GLOBAL VARIABLES LIKE 'server_audit%';
   ```

## 시스템 변수

| 변수 | 기본값 | 동적 | 설명 |
|---|---|---|---|
| `server_audit_logging` | `ON` | O | 로깅을 켜고 끈다 |
| `server_audit_events` | `CONNECT` | O | `CONNECT`, `QUERY`, `QUERY_DDL`, `QUERY_DML`, `QUERY_DML_NO_SELECT`, `QUERY_DML_SELECT`(SELECT 만, 0.6.0 부터), `QUERY_DCL`, `QUERY_SYNTAX_ERROR`(구문 오류로 실패한 문장, 종류와 관계없이. 0.7.0 부터). 빈 값이면 모든 이벤트를 기록한다 |
| `server_audit_incl_users` | (빈 값) | O | 기록할 사용자(쉼표 구분). 지정하면 `excl_users`보다 우선한다 |
| `server_audit_excl_users` | (빈 값) | O | 제외할 사용자(쉼표 구분) |
| `server_audit_file_path` | `server_audit.log` | O | 로그 파일 경로. 상대 경로는 datadir 기준이고, 디렉터리를 지정하면 그 아래 `server_audit.log`에 쓴다 |
| `server_audit_file_rotate_size` | `1000000` | O | 파일이 이 크기(바이트)에 도달하면 로테이션한다 |
| `server_audit_file_rotations` | `9` | O | 보관할 파일 개수. 0이면 로테이션하지 않는다 |
| `server_audit_file_rotate_now` | `OFF` | O | `ON`으로 설정하면 즉시 로테이션한다 |
| `server_audit_query_log_limit` | `1024` | O | 쿼리 텍스트 최대 길이(바이트). 0이면 제한하지 않는다 |
| `server_audit_output_type` | `file` | O | 현재는 `file`만 지원한다 |
| `server_audit_write_strategy` | `ASYNC` | X | 버퍼가 가득 찼을 때의 처리. 아래 표 참고 |
| `server_audit_buffer_size` | `8388608` (8MB) | X | 메모리 버퍼 크기(바이트). 이중 버퍼라 최대 2배(16MB)까지 메모리를 쓴다. 최소 65536 |
| `server_audit_file_mode` | `0640` | X | 로그 파일 권한(8진수) |

`server_audit_write_strategy` 값:

| 값 | 동작 |
|---|---|
| `ASYNC` (기본) | 버퍼에 쌓아 두고 별도 스레드가 파일에 쓴다(기록이 파일에 나타나기까지 최대 10ms). 버퍼가 가득 차면 **DML 기록은 버리고**, 그 밖의 기록(접속, DDL, DCL 등)은 빈자리가 날 때까지 기다린다 |
| `ASYNC_NOLOSS` | 버퍼가 가득 차면 모든 기록이 기다린다. 유실은 없다 |
| `PERFORMANCE` | 버퍼가 가득 차면 모든 기록을 버린다 |
| `SYNC` | 버퍼 없이 세션 스레드가 직접 파일에 쓴다. MariaDB와 같은 방식이다 |

## 상태 변수

| 변수 | 설명 |
|---|---|
| `Server_audit_active` | 로그를 정상적으로 쓰고 있는지 |
| `Server_audit_current_log` | 현재 로그 파일 경로 |
| `Server_audit_last_error` | 마지막 오류 메시지 |
| `Server_audit_writes_failed` | 쓰기 실패 횟수 |
| `Server_audit_events_written` | 파일에 기록된 이벤트 수 |
| `Server_audit_events_lost` | 버퍼가 가득 차서 버린 이벤트 수 |

## CloudWatch Logs 연동

CloudWatch Agent 설정 예시입니다(`/opt/aws/amazon-cloudwatch-agent/etc/amazon-cloudwatch-agent.json`).
로그 그룹 이름을 RDS(`/aws/rds/instance/<id>/audit`)와 비슷한 규칙으로 맞추면 Logs Insights 쿼리를 함께 쓰기 쉽습니다.

```json
{
  "logs": {
    "logs_collected": {
      "files": {
        "collect_list": [
          {
            "file_path": "/var/lib/mysql/audit/server_audit.log",
            "log_group_name": "/mysql/<cluster-name>/audit",
            "log_stream_name": "{instance_id}",
            "timestamp_format": "%Y%m%d %H:%M:%S",
            "timezone": "UTC"
          }
        ]
      }
    }
  }
}
```

- CloudWatch Agent가 로그를 읽을 수 있도록 에이전트 실행 계정을 `mysql` 그룹에 추가합니다. 파일 권한은 기본값 `0640`입니다.
- 에이전트가 파일을 다 읽기 전에 지워지지 않도록 `server_audit_file_rotations`는 1 이상으로 둡니다.
- Logs Insights에서 필드로 나누는 예:

  ```
  parse @message /^(?<ts>[^,]*),(?<serverhost>[^,]*),(?<user>[^,]*),(?<host>[^,]*),(?<connid>\d+),(?<queryid>\d+),(?<operation>[^,]*),(?<db>[^,]*),(?<object>.*),(?<retcode>-?\d+)$/
  | filter operation = "FAILED_CONNECT"
  ```

## 소스 구성

```
src/server_audit/
  server_audit.cc        플러그인 선언, 시스템/상태 변수, 이벤트 처리
  audit_format.{h,cc}    로그 포맷, 이스케이프, 비밀번호 마스킹, 명령 분류, 사용자 필터 (서버 의존성 없음)
  audit_log_writer.{h,cc} 버퍼, writer 스레드, 파일 로테이션 (서버 의존성 없음)
  CMakeLists.txt
docker/build.Dockerfile  빌드 환경 (Amazon Linux 2023 + MySQL 소스, MYSQL_VERSION 인자)
scripts/build.sh         빌드 + 단위 테스트
tests/unit/              단위 테스트
tests/integration/       MySQL 컨테이너 기능 검증, MariaDB 기준 비교
tests/perf/              sysbench 성능 측정, 버퍼 포화 검증
docker/sysbench.Dockerfile  성능 측정용 sysbench 클라이언트 이미지
```
