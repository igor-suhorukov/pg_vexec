# Single-node executor improvements from H2O.ai

Keep eligible heap scans in batches through the aggregate. This was the largest measured gain in the study. H2O.ai G4 averaged three columns over 100 integer groups on a 10-million-row heap. Passing the scan's batches directly to `VecAgg` cut median paired execution time by 40–42%. The integer array lookup and hash join spill changes addressed smaller costs in specific data shapes.

## Measurement

The baseline was pg_vexec `98ba86b` on assertion-free PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. All extension builds used GCC 14.2 and the same PostgreSQL installation. The rebuilt baseline matched the original study binary byte for byte. For H2O.ai, both servers ran on logical CPU 8 of an AMD Ryzen 9 9955HX3D with JIT off, 256 MiB `work_mem`, and no query workers. Each pair reused analyzed clones of the same heaps and alternated the order of the two builds after one warmup pair. Execution times come from server-side `EXPLAIN ANALYZE` with per-node timing disabled. Reported changes are the median of paired time ratios. The ratio of the displayed medians can differ.

The experiment design follows the local algorithm catalog's [paired measurements and release decisions](/home/iam/dev/projects/algorithm_catalog/OPTIMIZATION.md). The H2O.ai SQL, physical layout definitions, and dataset hashes are in the [baseline report](README.md).

## Keep heap batches for float8 averages

The retained heap scan rule already admitted averages over integer columns. PostgreSQL's float8 average uses the executor's existing float accumulation transition. Adding it to the rule lets the planner price a retained batch scan for eligible inputs. The aggregate reads the scan's batches directly. The planner checks the projection, aggregate support, and estimated group memory before considering that path. [Direct aggregate entries](/home/iam/dev/projects/algorithm_catalog/engines/pg_vexec.yaml:1934)

| G4 layout | Baseline median | Candidate median | Paired change |
| --- | ---: | ---: | ---: |
| Shuffled | 551.6 ms | 330.9 ms | −40.0% |
| Sorted | 499.3 ms | 288.1 ms | −41.9% |

Nine measured pairs per layout switched `VecAgg / Seq Scan` to `VecAgg / VecScan` in `auto`. All six H2O.ai answers matched across both layouts and three modes. An additional answer comparison covered NULLs, NaN, infinities, and an empty aggregate filter.

## Reuse storage for small variable spill records

J5's `VecHashJoin` wrote both inputs to partitions and reread 20 million spill records. Ordinary variable-length records now reuse one block-sized buffer per join input. The batch builder already copies the read slot's values before the next record. Oversized tuples continue to use the existing transient read context. Both builds had the same spill volume. [Grace join entry](/home/iam/dev/projects/algorithm_catalog/engines/pg_vexec.yaml:426)

| J5 layout, `force` | Previous median | Candidate median | Paired change |
| --- | ---: | ---: | ---: |
| Shuffled | 7,306.3 ms | 7,097.8 ms | −3.2% |
| Sorted | 6,200.3 ms | 6,192.9 ms | −0.1% |

Five measured pairs per layout compared with the retained-average build. Both 9-million-row answer fingerprints matched PostgreSQL. A 64 KiB `work_mem` control matched PostgreSQL on NULL keys and payloads, mixed record sizes, and two levels of spill partitioning. This gain applies when a vector hash join spills. H2O.ai's wide, high-output joins still use PostgreSQL's hash join in `auto`.

## Read single int4 group slots directly

The existing array-backed group table already maps bounded integer keys to slots. A batch with one int4 key column and no NULL keys can read its values directly and use one range check per row. Misses still use the existing path for inserting groups, growing the array, or falling back to hashing. H2O.ai G5 at `K=10` had 999,965 groups and about nine million direct group hits on shuffled input. [Array-backed groups](/home/iam/dev/projects/algorithm_catalog/engines/pg_vexec.yaml:455)

| G5-K10 layout | Previous median | Candidate median | Paired change |
| --- | ---: | ---: | ---: |
| Shuffled, isolated lookup change | 852.9 ms | 758.7 ms | −10.4% |
| Shuffled, with spill improvement | 806.3 ms | 773.0 ms | −11.2% |
| Sorted, with spill improvement | 434.9 ms | 418.1 ms | −4.3% |

Each comparison used seven measured pairs. The sorted plans mainly group adjacent keys in runs. The repeatable shuffled improvement is the basis for the change. Twelve G5 answers matched across the two cardinalities, layouts, and three modes. Additional results matched for signed keys, NULLs, and late values at both int4 extremes.

## Experiments dropped

Disabling run detection saved 7.5% on shuffled G3 and 4.7% on shuffled G5-K2 in a four-pair configuration screen. It cost 7.0% on sorted G5-K2. An exact run-count cutoff and a 64-row sample both caused a regression on shuffled G3 in seven-pair binary comparisons, by 9.3% and 6.9% respectively. Both candidates were discarded.

## Regression guards

The guard suites compared each candidate with the build immediately before it. PostgreSQL and PostGIS ran three measured pairs per mode after a warmup. Their manifests compare results with the respective baseline, including the expected-output differences already present with pg_vexec enabled. The ClickBench fixture is the same 10-million-row Parquet file as in the SSB release checks. The guards use Arrow batches, allow 16 local workers per gather and 32 worker slots, and reverse which server hosts each binary. The separate answer check adds tie breakers to queries whose LIMIT can select among equal or unordered rows. The timing runs use the original queries.

For each change, all 243 PostgreSQL regression outputs and 137 PostGIS core outputs matched the baseline in `off`, `auto`, and `force`. The PostGIS runner also performed two uninstall checks per run. All 43 ClickBench answers matched in both enabled modes. The ClickBench plan signatures matched for each analyzed database after swapping binaries. The table gives median paired changes for the two regression suites and the change in the sum of ClickBench query medians averaged across server assignments.

| Change | PostgreSQL wall time, auto / force | PostGIS active time, auto / force | ClickBench execution, auto / force |
| --- | ---: | ---: | ---: |
| Batch scan for float8 AVG | +0.41% / −0.39% | +0.57% / +0.17% | +1.78% / +0.17% |
| Spill read buffer | −0.81% / −1.30% | +0.22% / +0.32% | +0.73% / +0.67% |
| Direct int4 group lookup | −2.23% / +1.13% | −0.50% / +0.00% | +0.83% / +0.42% |

The PostgreSQL `off` comparisons varied from −0.94% to −0.86% in wall time. PostGIS `off` varied from −1.13% to +2.56%. ClickBench timing outliers were checked again on cloned analyzed databases in eleven measured pairs per binary assignment and in a same-binary series. In the average comparison, Q42's `auto` changes were +5.6% and +0.6% with the binaries swapped, and +10.8% with identical binaries. In the spill comparison, Q41's `force` changes were −0.3% and +8.6% with the binaries swapped, and +7.5% with identical binaries. In the int4 comparison, the original +3.9–5.0% `auto` timing gap for Q33 became −1.0% and −0.8% on cloned data.

The combined build also ran the full ClickBench suite against the original baseline on cloned databases. Four measured pairs per assignment gave 2,018.1 → 2,025.5 ms in `auto` (+0.36%) and 2,002.4 → 1,999.4 ms in `force` (−0.15%). Identical-binary controls measured +1.47% and −0.16%, respectively. All plan signatures matched. The combined build also passed 52 pg_vexec regression cases, 12 metamorphic cases, and 16 PostGIS integration cases.

Extract the measurements archive and run `python3 verify_guards.py .` to check counts and result digests. The archive contains the mode and build comparisons, H2O.ai SQL edge checks, and benchmark drivers.

[Raw timings, checks, and drivers](optimization-measurements.zip)
