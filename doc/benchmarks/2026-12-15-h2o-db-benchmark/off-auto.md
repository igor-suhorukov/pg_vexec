# H2O.ai on pg_vexec 3261247

The full serial heap matrix was rerun on PostgreSQL 19.0 (`REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`) with pg_vexec at `3261247`. The server ran on logical CPU 8 of an AMD Ryzen 9 9955HX3D, with JIT off, 256 MiB `work_mem`, a hash memory multiplier of 2, and 512 MiB of shared buffers. The input files matched the baseline's [SHA-256 manifest](data.sha256). The sorted and shuffled heaps use the [baseline layout definitions](README.md).

Each query and layout had a warmup pair followed by six pairs alternating `off` and `auto`. Times are median server execution times measured with `EXPLAIN ANALYZE` and per-node timing disabled. Totals sum the individual query medians. All 48 mode and layout answer checks matched the archived baseline checks.

| Workload | Layout | Off, s | Auto, s | Off / auto |
| --- | --- | ---: | ---: | ---: |
| GROUP BY | shuffled | 12.439 | 4.899 | 2.54× |
| GROUP BY | sorted | 7.368 | 2.978 | 2.47× |
| GROUP BY | both | 19.806 | 7.876 | 2.51× |
| JOIN | shuffled | 9.175 | 9.178 | 1.00× |
| JOIN | sorted | 7.135 | 7.158 | 1.00× |
| JOIN | both | 16.310 | 16.336 | 1.00× |
| All queries | shuffled | 21.614 | 14.076 | 1.54× |
| All queries | sorted | 14.503 | 10.136 | 1.43× |
| All queries | both | 36.116 | 24.212 | 1.49× |

| Query | Shuffled off → auto, ms | Speedup | Sorted off → auto, ms | Speedup |
| --- | ---: | ---: | ---: | ---: |
| G1 | 858.7 → 465.2 | 1.85× | 730.0 → 313.8 | 2.33× |
| G2 | 1,121.4 → 981.0 | 1.14× | 936.7 → 465.2 | 2.01× |
| G3 | 1,596.4 → 631.2 | 2.53× | 936.7 → 440.0 | 2.13× |
| G4 | 987.6 → 335.3 | 2.95× | 817.4 → 267.4 | 3.06× |
| G5-K100 | 1,400.5 → 393.9 | 3.56× | 778.4 → 313.7 | 2.48× |
| G5-K10 | 3,142.5 → 763.2 | 4.12× | 1,103.2 → 400.2 | 2.76× |
| G5-K2 | 3,331.5 → 1,328.8 | 2.51× | 2,065.4 → 777.7 | 2.66× |
| J1 | 682.9 → 685.0 | 1.00× | 645.7 → 645.5 | 1.00× |
| J2 | 862.2 → 861.4 | 1.00× | 667.9 → 665.7 | 1.00× |
| J3 | 885.4 → 880.8 | 1.01× | 692.1 → 691.6 | 1.00× |
| J4 | 921.9 → 932.0 | 0.99× | 721.5 → 733.3 | 0.98× |
| J5 | 5,822.7 → 5,818.7 | 1.00× | 4,407.7 → 4,421.7 | 1.00× |

[Raw timing samples, plans and answer checks](off-auto-measurements.zip)

To reproduce this comparison, use a disposable database configured as in the baseline report. Set `MODES = ("off", "auto")` in a copy of [bench.py](bench.py) and run the same command against pg_vexec `3261247`.
