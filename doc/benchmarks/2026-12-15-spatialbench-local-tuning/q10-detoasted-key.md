# Prepare GiST rechecks from the detoasted runtime key

Q10 probes the pickup GiST index once per zone, then checks exact point
containment on the candidates. PostgreSQL has already detoasted the
zone polygon while evaluating the runtime key. The prepared recheck
now starts on the first candidate and copies that value directly. The
point-in-polygon walk skips edge ranges to the left of the point using
their outward-rounded xmax. Cases the prepared predicate cannot decide
still use the PostGIS function.

| Input | Baseline median | Candidate median | Median paired change |
| --- | ---: | ---: | ---: |
| Heap | 2.408 s | 2.241 s | −6.95% |
| GeoParquet | 2.392 s | 2.260 s | −5.92% |

The original Q10 SQL ran in `auto` under the same inherited settings.
Three timed pairs followed a warmup. The medians are from
`EXPLAIN ANALYZE` with per-node timing disabled. All 100 ordered rows
matched byte for byte on both layouts.

## Regression checks

| Guard | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL 19 schedule wall time | +0.56% | +1.23% | −2.96% |
| PostGIS 3.7.0 wall time | +1.50% | +0.56% | +0.49% |
| PostGIS 3.7.0 database active time | +1.25% | +0.48% | +0.15% |
| ClickBench 10M, sum of query medians | | −0.08% | +1.44% |

The initial PostGIS series varied by +4.38% wall time in `off` and
+9.37% in `force`. The table uses four independent repeat pairs on a
different CPU set for those modes. The `auto` and PostgreSQL figures
use the initial series of three timed pairs. All 243 PostgreSQL and
137 PostGIS core outputs matched. The PostGIS uninstall checks, 52 pg_vexec
tests, 12 metamorphic cases, and 16 PostGIS pack tests passed. All 43
ClickBench plans and deterministic answers matched in both modes.

The baseline is `05d13e9`. The
[raw measurements](q10-detoasted-key-measurements.zip) contain the Q10
plans and answer checks, the release guards, and the PostGIS repeats.
