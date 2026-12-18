# Preserve the parallel index driver of selective joins

December 18, 2026. PostgreSQL 19 `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, baseline pg_vexec `acc60dd`. The JOB fixture uses all 74,190,187 rows of the May 2013 IMDb snapshot, the original 113 queries and 44 standard indexes. The comparison uses cloned analyzed heap databases on an AMD Ryzen 9 9955HX3D with 16 physical cores, 128 MiB work_mem, 2 GiB shared_buffers, up to three workers per Gather and JIT off.

## Measurements and mechanism

In 25a, the keyword predicate returns five keys. The native parallel index scan distributes those keys among two workers and the leader, driving indexed nested loops through movie_keyword, movie_info_idx and movie_info. The serial VecScan reduces the estimated total plan cost only from 8,103.10 to 8,102.69 but loses the Gather and parallel index probes.

The following settings were measured on the baseline library, in three timed repetitions following a warmup.

| 25a configuration | Execution (ms) |
| --- | ---: |
| OFF | 726.326 |
| AUTO | 1,131.677 |
| AUTO, vector scans disabled | 689.267 |
| AUTO, vector hash joins disabled | 1,131.296 |
| AUTO, min_parallel_table_scan_size = 1 MiB | 1,137.327 |
| AUTO, both parallel scan size thresholds zero | 1,182.577 |

The last two configurations produce parallel VecScan paths. Their five matches can arrive in a single small batch, so the indexed downstream work remains imbalanced. The native streaming partial index path is the effective alternative.

The first candidate preserved this index path in AUTO when an indexed heap join driver has at most 32 estimated matches, at most 1/1024 of its tuples, and no partial sequential scan under core's worker sizing. Seven paired runs improved 25a from 1,180.001 to 726.789 ms and 25b from 149.162 to 75.243 ms. Across the entire JOB plan screen this broad gate also changed the genetic join search for family 30. It increased 30c from 1,694.309 to 1,924.166 ms. The final gate is limited to join graphs below the GEQO threshold when GEQO is enabled.

A separate selectivity sweep on 25b used one, two, five, ten, twenty, thirty-two and sixty-four keyword literals. With one and two keys the native plan remained serial and the scan substitution increased execution time (845.265 to 890.864 ms and 118.158 to 133.976 ms). The five-key case recovered its parallel index path (144.265 to 84.142 ms). With ten or more literals the baseline already chose a native parallel plan. The final gate requires enough estimated matches for the workers and leader of an existing partial index path. These changes preserve the planner's ordinary alternatives on broad or single-key inputs.

## Independent final candidate

The final implementation checks the existence of a partial path first, so it adds minimal work to serial planning. It applies to vanilla PostgreSQL and the single-node port.

| Query | Original AUTO (ms) | Driver fix (ms) | Speedup | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| 25a | 1,118.469 | 722.376 | 1.55× | 7/7 |
| 25b | 131.458 | 87.325 | 1.51× | 7/7 |

The final first change modifies only these two plans in the full 113-query JOB plan screen. Both complete answers match OFF. The extension cost test independently exercises an index-only partial path on a small heap with five qualifying keys and checks the native answer. It also verifies that the single-key case retains its vector scan alternative.

## Compatibility and timing guard

The standalone candidate was compared with the original library, using the PostgreSQL 19 parallel schedule (243 tests), PostGIS 3.7.0 core schedule (137 tests and two uninstall checks), and all 43 ClickBench queries on the same 10M-row Parquet fixture. PostgreSQL and PostGIS used one measured pair following warmup, with three additional reverse-assignment pairs for PostGIS AUTO. ClickBench used five measured pairs per query. All PostgreSQL outputs matched byte for byte, including the existing OFF/AUTO/FORCE failure counts of 0/31/86. PostGIS outputs and its existing failure counts of 0/3/9 matched. All ClickBench answer checks and plan signatures matched.

| Suite and mode | Paired wall time change | Database active time change |
| --- | ---: | ---: |
| PostgreSQL OFF | −1.09% | — |
| PostgreSQL AUTO | +0.21% | — |
| PostgreSQL FORCE | −0.23% | — |
| PostGIS OFF | −1.55% | −1.56% |
| PostGIS AUTO | +1.47% | +1.38% |
| PostGIS AUTO, reverse assignment | −0.60% | −0.55% |
| PostGIS FORCE | −1.89% | −0.86% |

| ClickBench mode | Original (ms) | Driver fix (ms) | Change |
| --- | ---: | ---: | ---: |
| AUTO | 3,005.978 | 3,005.489 | −0.02% |
| FORCE | 2,993.087 | 2,999.229 | +0.21% |

The PostGIS AUTO change reverses direction in the three-pair crossover. The timing variations are small compared with the recovered query performance.

[Raw experiments, plans, answers, and regression manifests](01-measurements.tar.gz)
