# Initial experiments at 146e9de

These measurements preceded the [implementation and its separate checks](README.md).

**For the Thailand import, use the bounded assignment query below on the existing build.** At 128 MB it saved 127.8 ms per assignment, including the extra scan to compute the extent. For four unfiltered sums, testing the complete aggregate path gave the largest relative gain, 4.85×. It affected only two of 382 queries in the general comparison.

The [measurements](measurements.zip) include plans, per-round timings for the focused experiments, control summaries, test logs and release output hashes. Run `python3 summarize.py --experiments` here to read them. The archive also contains both experimental patches. Each was tested separately on the original build.

## 1. Prune H3 cells before the exact join

The existing [extent path](../../../modules/vexec/exec/spatial.c#L616) requires statistics that the fresh staging table lacks. The following additional join condition supplies a single search box for the GiST index on `h.bounds`. Both geometry columns use EPSG 4326. A line that intersects a cell must have a bounding box overlapping that cell, and the batch extent includes every such line. Keep the exact test, UNION and ordering inside the array.

```sql
ON h.bounds && (
    SELECT ST_SetSRID(ST_Extent(linestring)::geometry, 4326) FROM staged
)
AND ST_Intersects(w.linestring, h.bounds)
```

In `main.json` the original parallel nested loop performed 12,710 index searches. The rewrite used one index search and fed 854 of 41,380 cells to SpatialBoxJoin. It considered 29,459 box candidates, performed 28,110 prepared and 1,349 other exact tests and returned 25,713 pairs. Shared buffer hits for the statement fell from 75,320 to 17,049. The optimizer estimated only four cells and 284 pairs for the new plan, so these estimates alone are poor grounds for a global cost change.

Median wall milliseconds for the assignment CTAS with pg_vexec in `auto`. The middle timing column uses the original SQL with nested loops discouraged. Both other columns leave them enabled.

| Scenario | Rounds | Original | Nested loops off | With extent |
|---|---:|---:|---:|---:|
| Fresh 12,710 ways, 128 MB | 24 | 186.175 | 78.720 | **58.390** |
| Fresh 12,710 ways, 4 MB | 12 | 180.473 | 199.142 | **59.300** |
| Duplicate existing cell IDs, 128 MB | 12 | 132.489 | 87.143 | **66.640** |
| First 4,096 ways by ID, 128 MB | 12 | 91.829 | 58.293 | **20.411** |
| One way, 128 MB | 12 | **0.730** | 9.698 | 0.794 |
| Two distant outliers, 128 MB | 12 | 179.994 | **80.454** | 87.720 |

At 4 MB the unpruned box join wrote 7,298 temporary blocks. The bounded join wrote zero. The extent won 24/24 rounds against the original in the main trial. A repeat using the supplied SQL file directly took 183.854 → 63.591 ms and won 12/12. It also won 12/12 at 4 MB. The checks matched the native ordered arrays, including the case where UNION had to remove seeded duplicates. Wall time includes EXPLAIN and fetching the JSON plan. COPY, validation, DROP and rollback are outside the timing.

**Scope the rewrite to regional batches where the plan shows one index search feeding SpatialBoxJoin.** Keep the original for individual lookups. Two synthetic outliers expanded the index result to 34,065 cells. In a separate 12-round comparison the extension improved from 187.296 to 57.023 ms, while native PostGIS kept 12,710 searches and went from 158.061 to 171.287 ms. Avoid deploying this rewrite unconditionally across servers.

## 2. Compare both inputs to a plain aggregate

The prototype in `plain-sum.patch` reuses [the retained scan](../../../modules/vexec/plan/sort.c#L643) if a plain heap Seq Scan won, the targets match, there are no scan filters and the sums use simple int2, int4, int8 or float8 columns with vector transitions. It submits an additional complete path for the planner to cost in auto. It uses [the existing conversion adjustment](../../../modules/vexec/plan/cost.c#L310) once. Index paths, partial aggregate paths and the minimum row gate stay in place.

In the four-column diagnostic (`costs.txt`), VecScan alone cost 2,686 versus 2,460 for Seq Scan. Direct batches changed the input conversion charge from +600 to −600 and the total VecAgg cost from 3,586.01 to 2,612.01.

Median server execution milliseconds on the [existing tables and queries](../2026-12-12-fixed-columns/bench.py), comparing automatic plans across builds.

| Input | Format | Rows | Baseline | Prototype | Wins |
|---|---|---:|---:|---:|---:|
| Four sums | postgres | 150,000 | 5.049 | 1.040 | 41/41 |
| Nullable, last column after text | postgres | 150,000 | 5.907 | 2.497 | 41/41 |
| Four sums | arrow | 150,000 | 5.124 | 1.046 | 41/41 |
| Nullable | arrow | 150,000 | 6.047 | 2.556 | 41/41 |
| Four sums | postgres | 1,000,000 | 34.698 | 11.022 | 17/17 |
| Nullable | postgres | 1,000,000 | 39.386 | 18.317 | 17/17 |

For the first two rows median planning increased by 0.002 ms. For 1–8 int4 sums, the prototype preserved all plans at 9,999 rows. At 10,000 and 150,000 rows the serial scan changed for 4–8 sums. It preserved the parallel plans at 500,000 rows. The 32 edge comparisons agreed with native, including cancellation, NaN, NULLs, empty input, added columns, large sums and overflow SQLSTATE 22003. Floating-point inputs in parallel still warrant care because summation order can change.

### A query-local option on stock pg_vexec

For a known four-sum statement, the following setting lowered the price of converting each column enough for VecScan to survive. Use a dedicated transaction so the setting expires immediately. Check the plan with EXPLAIN before using it on other data.

```sql
BEGIN;
SET LOCAL vexec.mode = auto;
SET LOCAL vexec.convert_cost = 0.0005;
SELECT sum(i), sum(b), sum(big), sum(f) FROM narrow_scan;
COMMIT;
```

On two baseline instances with 41 pairs each, serial execution fell from 4.914 to 1.013 ms and 5.122 to 1.040 ms. The nullable query fell from 5.695 to 2.409 and 5.897 to 2.493 ms. With two workers allowed and 500,000 rows, four int4 sums fell from 8.388 to 3.910 and 8.435 to 3.663 ms. The parallel improvement extended to five and six sums. Seven and eight kept the same plan. Settings and transaction round trips are outside these timings. Keep the default elsewhere. One lazy-filter control rose from 7.294 to 7.571 ms even with an unchanged plan.

## 3. Keep the current Bloom filter

The second prototype in `bloom-experiment.patch` tests the catalog's mixed four-bit, single-word design at the same 512 KiB. [The join driver](join.py) times the full query including construction, checks the filter actually ran, rejects spills and compares counts to native. All three arms used VecHashJoin. Each time is the median of 15 rounds after three warmups. A disabled filter is a control.

| Build / probe keys, stride 1,024, zero matches | Seed | Current ms | Blocked ms | Disabled ms |
|---|---:|---:|---:|---:|
| 100k / 1M | 13 | **17.676** | 19.114 | 36.065 |
| 100k / 1M | 17 | **14.661** | 16.694 | 33.318 |
| 500k / 1M | 13 | 41.080 | **39.307** | 56.342 |
| 500k / 1M | 17 | 37.751 | **35.975** | 53.901 |

At 100k, seed 13, the number of probe rows reaching the join fell from 28,507 to 4,521 yet elapsed time increased. These counts include any rows that bypassed filtering. The 500k gains do not justify replacing the filter across workloads. This test covers one fixed-size variant. The other proposals for hash storage, adaptive partial grouping and ASOF lack comparable SQL evidence here and are unranked.

## Controls for the scan prototype

Three warmup pairs preceded alternating measurements on one pinned CPU for serial queries. The two 382-query sweeps used 17 pairs per query on CPUs 4 and 7 with opposite starting orders. Only `scan_four` and `nullable_all` changed node names. Results matched between builds. The median across queries of the paired execution ratios was 1.0107 and 0.9980. Eighteen controls were over 1.5% slower in both sweeps. None exceeded that threshold in both 81-pair repeats on fresh server pairs. I used this threshold to select follow-up queries.

An initial 17-pair parallel run showed a 20.5% increase for five sums with unchanged plans. Two 41-pair repeats on new servers confined to CPUs 4–7 had paired changes of −0.3% and −3.3%. The nine spatial controls kept their plans. Their median ratios were 1.0027 and 0.9993 over 41 pairs per query. Some runs shared the machine with other tests.

The prototype passed 50 pg_vexec tests, 12 metamorphic cases and 14 PostGIS pack tests. In the release suites, the comparison is against the unmodified extension at the same settings. Both builds had the same differences from upstream expectations in enabled modes. PostgreSQL had 31 in auto and 86 in force. PostGIS had 3 in auto and 9 in force. Normalizing only vector sequential and bitmap heap scan names made the PostGIS outputs match off. Off passed both suites. The PostGIS run covered 137 configured core SQL files and two uninstall checks. It excludes optional modules, slow tests, upgrades, interrupts and loader/dumper tests.

The two passes reversed the initial server order. All paired outputs matched byte for byte across builds, including warmups. Each timed sample below is a full run. Round zero is excluded. Changes are medians of within-pair wall time ratios, so they can differ from the ratio of the two median times. Positive values mean slower.

| Release suite | Mode | Pairs | Baseline s | Prototype s | Change | Middle half of changes |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE, 243 tests | auto | 14 | 5.164 | 5.126 | −0.56% | −1.66% to +1.27% |
| PostgreSQL | force | 14 | 5.370 | 5.392 | +0.37% | −1.05% to +1.75% |
| PostgreSQL | off | 14 | 5.146 | 5.206 | +0.66% | −0.52% to +1.59% |
| PostGIS 3.7.0 core | auto | 12 | 8.183 | 8.096 | −0.65% | −4.11% to +1.14% |
| PostGIS | force | 12 | 8.253 | 8.347 | +0.04% | −2.11% to +2.55% |
| PostGIS | off | 5 | 8.329 | 8.424 | +1.13% | +0.81% to +1.15% |

### Limits of the prototype results

The two auto medians improved slightly. Other modes recorded small increases, including a consistent increase on the PostGIS off control, where the additional planner branch cannot run. The comparison cannot establish zero regression or isolate a cause for that difference. The release tests compared stock and the scan prototype at default cost settings. The spatial query and the local setting were tested separately on stock. The Bloom experiment was excluded from release tests.

See [reproduction instructions and catalog references](reproduce.md) for the exact builds, workloads and scope.
