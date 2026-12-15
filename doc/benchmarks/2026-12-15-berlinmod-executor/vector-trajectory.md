# BerlinMOD Q15 with vector scans and sorts

BerlinMOD Q15 repeats `trajectory(trip, false)` for every probe point. In force mode the inner plan uses `VecSort` over `VecScan`. Extending the existing trajectory cache to the scan's PostgreSQL expression states lets the plan retain both vector nodes and reuse trajectory results across probes. The original distance calculation and tie ordering by trip ID still run for every probe.

The [BerlinMOD fixture](load-berlin.sql) contains 154 trips and 154 probe points. Both builds used the [original Q15 SQL](berlin-q15-baseline.sql), PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, and MobilityDB 1.4.0 at `1fa34b3f24a0d6d52810a436426196e7b9b49dfb`. The baseline was `cbb7bba`. Each test alternated order over nine timed pairs after two warmups on the same CPU. JIT and parallel gather were disabled for the BerlinMOD queries.

| Query and mode | `work_mem` | Baseline median | Candidate median | Median paired change |
|---|---:|---:|---:|---:|
| Q15 force | 4 MB | 1,588.1 ms | 584.2 ms | −63.25% |
| Q15 force | 128 MB | 1,589.1 ms | 118.9 ms | −92.53% |
| Q15 auto | 128 MB | 118.6 ms | 119.5 ms | +0.51% |
| Indexed BerlinMOD/r Q17 force | 128 MB | 42.2 ms | 42.4 ms | −0.19% |

Q15 returned the same 462 ordered rows with exact distances. The [Q17 control](berlin-rq17.sql) matched all per-point counts. At 128 MB, `EXPLAIN ANALYZE` reported 154 native trajectory evaluations and 23,562 cache hits. At 4 MB, the cache hit 13,005 times and used about 2 MiB. [Raw paired timings](vector-trajectory-times.csv)
