# Selective point joins on pg_vexec and PostGIS 3.7.0

**The [implementation report](implemented.md) covers the two planner changes,
their tests and the release comparisons.** With these changes, both measured
queries can use the box join automatically. No SQL or session change is
needed for the selective cases in that report.

## Original experiments on 29d81b2

**On the baseline, use `ST_DWithin(a.g, b.g, r)` for selective, inclusive planar point joins.** This took 2.28 ms in place of 183.49 ms for `ST_Distance(a.g, b.g) <= r`. The median paired speedup was 80.5× on each of two CPUs. This recommendation uses the baseline binaries and leaves server defaults alone. The [experimental C change](#why-the-c-prototype-stays-out) failed the performance controls.

## Where it helps

The measured query used two analyzed tables with finite `geometry(Point,3857)` columns and a nonnegative constant radius in projection units. Both columns already held projected coordinates. The example measures a planar calculation, with no projection cost or conversion to ground distance.

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF)
SELECT count(*)
FROM sites a JOIN anchors b ON ST_DWithin(a.g, b.g, 5000);
COMMIT;
```

Look for `SpatialBoxJoin` and compare `Box Candidates` with the number of possible pairs. A selective GiST index scan can also give a fast plan. Preserve the inclusive comparison. A strict `<` excludes boundary points. The experiments do not cover geography, arbitrary geometries, varying radii or Boolean results projected outside the join.

The Thailand fixture uses 12,710 OSM way centres and the first 128 by ID as anchors. On the first CPU, the original nested loop checked 1,626,880 pairs at every radius. The box join at 5,000 sent 4,502 candidates to PostGIS and returned 4,186 matches. All 24 measured pairs favoured the rewrite at that radius. With the extension off, unindexed `ST_DWithin` took 233.46 ms. With GiST, both auto and off used 128 index searches and took about 2.5 ms.

Median server execution milliseconds on the unmodified extension, excluding planning. The repeat reversed the order on another CPU.

| Radius | GiST on sites | Matches | Distance ≤ r | DWithin | Repeat, before → after |
|---:|:---:|---:|---:|---:|---:|
| 0 | No | 128 | 183.910 | 1.518 | 196.128 → 1.627 |
| 5,000 | No | 4,186 | 183.488 | 2.277 | 200.486 → 2.493 |
| 50,000 | No | 25,845 | 185.342 | 6.170 | 197.428 → 6.731 |
| 300,000 | No | 449,190 | 192.370 | 78.888 | 208.250 → 84.873 |
| 2,000,000 | No | 1,626,862 | 203.528 | 241.815 | 217.988 → 259.700 |
| 5,000 | Yes | 4,186 | 184.062 | 2.538 | 200.643 → 2.730 |
| 300,000 | Yes | 449,190 | 192.788 | 130.699 | 212.216 → 143.784 |

**Keep the original comparison when almost everything matches.** At 2,000,000 the tree eliminated only 15 pairs. The rewrite lost all 24 rounds, by about 19%. The results give no single crossover radius for other data. With the last 128 anchors removed from the sites and used as a disjoint second input, radius 10,000 still improved from 182.202 to 2.376 ms without GiST. Every one of the 3,651 matching pairs agreed with native execution.

A [generated grid](radius.py) reproduced both outcomes without OSM data. At radius 5,000 the box join checked 14,853 of 2,097,152 possible pairs, returning 10,035. Execution fell from 232.061 to 4.272 ms. At radius 200,000 every pair matched and execution rose from 256.853 to 313.394 ms.

## Smaller batches

The baseline planner skipped this alternative in auto when both row estimates were below `vexec.min_rows`, normally 10,000. On 4,096 sites and 128 anchors, `ST_DWithin` alone was slower. For this particular batch the following transaction-local setting let the planner price the box join. It used the same 1,755 candidates as the diagnostic force run and returned 1,651 matches.

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
SET LOCAL vexec.min_rows = 4096;
SELECT count(*) FROM sites a JOIN anchors b ON ST_DWithin(a.g, b.g, 5000);
COMMIT;
```

| 4,096 sites | Distance ≤ r | DWithin, default | DWithin, local | Repeat, default → local |
|---|---:|---:|---:|---:|
| Radius 5,000 | 66.495 | 77.626 | 0.923 | 80.678 → 0.956 |
| Radius 50,000 | 66.096 | 77.163 | 2.146 | 81.532 → 2.259 |
| Radius 2,000,000 | 72.606 | 85.108 | 81.187 | 89.733 → 84.581 |
| Radius 5,000 with GiST | 66.180 | 2.086 | 0.907 | 2.262 → 0.967 |
| One anchor with GiST, radius 5,000 | 0.551 | 0.028 | 0.028 | 0.029 → 0.030 |

Use a separate transaction for a known selective batch if the original plan scans every pair. Leave the threshold alone for single indexed lookups. The local change affects other plans in the transaction too.

## Why the C prototype stays out

The [archive](measurements.zip) includes an unapplied `experiment.patch`. It adds a pack callback to compare squared distances for finite inline XY points on PostGIS 3.7.0. It uses the original radius, reserving the outward-rounded value for box pruning. Near ties and unsupported inputs fall back to the original predicate. A new `Radius Decisions` counter shows exactly where this ran.

With identical `ST_DWithin` SQL and unchanged node lists, the [prototype driver](prototype.py) recorded these median execution times after the release runs ended. Each cell uses 41 pairs after three warmups.

| Unindexed case | CPU 4, ms | CPU 7, ms |
|---|---:|---:|
| Radius 5,000 | 2.296 → 1.707 | 2.389 → 1.762 |
| Radius 50,000 | 6.241 → 2.685 | 6.486 → 2.820 |
| Radius 300,000 | 80.090 → 19.819 | 84.081 → 20.721 |
| EXISTS, radius 50,000 | 5.622 → 4.426 | 5.817 → 4.563 |
| NOT EXISTS, radius 50,000 | 5.520 → 4.359 | 5.727 → 4.507 |

At radius 300,000 the callback decided all 522,805 candidates. The indexed control also ran 27–28% faster despite using the same native nested loop with zero callback decisions. That change remains unexplained and is excluded from the claimed benefit.

Two 382-query general sweeps and two nine-query spatial sweeps preserved results and node lists. Of 16 general queries over 1.5% slower on both CPUs, five crossed that threshold again in two 81-pair repeats. In separate 151-pair runs, `lazy` remained 2.51% and 2.52% slower, against same-build comparisons between −0.44% and +0.95%. The `series_sub` and `mul4_series` controls also slowed by 1.6–5.5%, a few microseconds. These queries never call the new predicate. The cause remains open. **Do not ship this build under a no-regression requirement.**

## Release checks

The baseline was pg_vexec `29d81b2`. The experiment changed only the copy used for the second installation. All 51 pg_vexec tests, 12 metamorphic cases and 15 PostGIS pack tests passed. [Additional checks](edges.sql) matched native execution in both batch formats for ties, rounding, near-zero radii, NULL, empty, duplicate, nonfinite and Z inputs, and multiblock inner, semi and anti joins at 64 KiB.

All 243 PostgreSQL and 137 PostGIS core output files matched byte for byte between builds in every paired run, including warmups. PostGIS also ran two uninstall checks. Both builds matched upstream in off. Differences from upstream in enabled modes stayed the same. PostGIS outputs matched off after normalizing the two vector scan names.

Elapsed seconds are medians. Change is the median of within-pair percentage changes, so its sign can differ from the difference of the two medians. Positive means slower. Each mode excluded one warmup pair.

| Suite | Mode | Pairs | Baseline s | Prototype s | Change | Upstream differences per build |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE | auto | 6 | 5.145 | 5.098 | −0.97% | 31 |
| PostgreSQL | force | 6 | 5.286 | 5.311 | +0.54% | 86 |
| PostgreSQL | off | 6 | 5.037 | 5.099 | +0.95% | 0 |
| PostGIS 3.7.0 | auto | 6 | 8.014 | 8.086 | −0.53% | 3 |
| PostGIS | force | 6 | 7.735 | 7.749 | −0.27% | 9 |
| PostGIS | off | 2 | 8.378 | 8.340 | −0.45% | 0 |

The suites ran concurrently on separate CPUs. Other jobs shared the host during the initial SQL runs and sweeps. Small regressions cannot be excluded. Neither the SQL rewrite nor the local threshold is applied to the upstream tests.

See [reproduction and catalog references](reproduce.md) for the experimental setup. Run `python3 summarize.py` here to check the saved data and recompute the tables.
