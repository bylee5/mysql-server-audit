#!/usr/bin/env bash
# Summarize out/perf/results.csv: mean TPS / p99 per (strategy, workload,
# config) and TPS change against "none" (plugin uninstalled) of the same
# strategy run.
CSV=${1:-out/perf/results.csv}
awk -F, 'NR > 1 && $5 != "" {
  k = $1 SUBSEP $2 SUBSEP $3
  n[k]++; tps[k] += $5; p99[k] += $7; lost[k] += $9; wr[k] += $8
  if (!(($1 SUBSEP $2) in seen)) { seen[$1 SUBSEP $2]; order[++no] = $1 SUBSEP $2 }
}
END {
  split("none connect ddl_dcl query", cfgs, " ")
  printf "%-6s %-18s %-8s %5s %10s %8s %9s %12s %8s\n", "strat", "workload", "config", "runs", "tps", "vs none", "p99(ms)", "events/run", "lost"
  for (i = 1; i <= no; i++) {
    split(order[i], sw, SUBSEP)
    base = sw[1] SUBSEP sw[2] SUBSEP "none"
    b = (base in n) ? tps[base] / n[base] : 0
    for (c = 1; c <= 4; c++) {
      k = order[i] SUBSEP cfgs[c]
      if (!(k in n)) continue
      t = tps[k] / n[k]
      d = (b > 0 && cfgs[c] != "none") ? sprintf("%+.1f%%", (t - b) / b * 100) : "-"
      printf "%-6s %-18s %-8s %5d %10.1f %8s %9.2f %12d %8d\n", sw[1], sw[2], cfgs[c], n[k], t, d, p99[k] / n[k], wr[k] / n[k], lost[k]
    }
  }
}' "$CSV"
