# sysbench client for performance tests (tests/perf/run.sh)
FROM oraclelinux:9-slim
RUN microdnf -y install oracle-epel-release-el9 \
 && microdnf -y install sysbench \
 && microdnf clean all
ENTRYPOINT ["sysbench"]
