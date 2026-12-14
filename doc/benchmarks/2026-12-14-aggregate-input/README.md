# Direct heap batches for more pg_vexec aggregates

**The largest gain was for grouped sums of integer products.** The last change cut median execution time from 11.069 ms to 2.767 ms on 150,000 rows. The complete series also improved this query on a separate million-row input with one dominant group and many NULLs, from 81.132 ms to 36.013 ms.

In `vexec.mode=auto`, run the same SQL and look for a `VecScan` feeding a `VecAgg` in the plan. The planner can now consider that pair for more reductions on unfiltered heaps. A scan that returns individual rows pays for converting its batches back to rows. An aggregate that takes the batches directly avoids that conversion. The new paths use the existing aggregate cost model. They leave global cost settings and the executor unchanged.

## Each change against its parent

Times are median server execution milliseconds. The speedup column uses the median within-pair speedup for the serial PostgreSQL batch format. Arrow repeats reverse the initial order and use a different CPU. Each serial column uses 21 measured pairs at 150,000 rows. The parallel column uses 15 pairs at 500,000 rows with up to two workers.

| Commit | Query | Serial | Speedup | Arrow | Parallel |
|---|---|---:|---:|---:|---:|
| `eed52c8` | Four column counts | 5.398 → 1.675 | 3.22× | 5.645 → 1.758 | 9.250 → 4.885 |
| Same | Count, average, minimum, maximum and sum | 5.595 → 1.811 | 3.11× | 6.027 → 1.916 | 9.511 → 5.082 |
| Same | Nullable columns after text | 6.783 → 3.088 | 2.20× | 7.452 → 3.248 | 11.579 → 7.555 |
| `6806008` | Four sums, 128 groups | 7.182 → 2.916 | 2.46× | 7.482 → 3.066 | 12.467 → 7.792 |
| Same | Nullable grouping key | 7.682 → 4.061 | 1.90× | 8.009 → 4.214 | 13.424 → 9.468 |
| `21c72c9` | Mixed aggregate filters | 5.603 → 1.814 | 3.11× | 5.822 → 1.876 | 9.461 → 5.072 |
| Same | NULL tests in filters | 6.612 → 2.930 | 2.26× | 6.860 → 3.009 | 12.737 → 8.269 |
| `242bca8` | Two sums of products | 5.603 → 1.796 | 3.11× | 5.925 → 1.895 | 9.314 → 4.958 |
| Same | Two sums of products, 128 groups | 11.069 → 2.767 | 3.99× | 11.530 → 2.858 | 16.244 → 7.441 |

The first three changes typically replaced the sequential scan under an existing vector aggregate. In the last grouped case, PostgreSQL had selected its ordinary aggregate and sequential scan. The complete vector path won once the planner priced both nodes together.

## Combined result against 937c9fa

These comparisons use fresh sessions and run the same query on both builds. The 150,000-row repeat used CPU 6 and 17 pairs. The million-row repeat used CPU 5 and 16 pairs with about 90% of keys equal to zero and 30% of column `c` NULL. Other checks were running on separate CPUs. The separate comparisons show how the gain varies with machine load and input.

| Query | 150,000 rows, ms | 1,000,000 rows, ms |
|---|---:|---:|
| Four column counts | 6.309 → 2.259 | 45.520 → 20.410 |
| Four grouped sums | 7.919 → 3.150 | 63.955 → 38.035 |
| Mixed aggregate filters | 6.401 → 2.390 | 46.929 → 20.794 |
| Two grouped sums of products | 12.628 → 4.335 | 81.132 → 36.013 |

## Plan boundaries

* The original scan must be an unparameterized sequential heap scan. The retained vector scan must have matching output columns, row estimates, parallel properties and worker count. The planner excludes scan restrictions, row security, row marks, table sampling and HAVING. The existing minimum row gate stays in place. All 23 threshold queries kept their plan nodes at 9,999 rows. At 10,000 rows four counts fell from 0.395 ms to 0.135 ms.
* The aggregate transitions must support vector execution for the requested split. The added choices cover counts, integer averages and numeric extrema alongside the existing sums, with supported fixed-width column types. Ordered and distinct aggregates use existing paths.
* For hashing, the grouping key must be one integer column. Estimated input must average at least two rows per group and PostgreSQL's hash table estimate must fit its hash memory limit. At 4 MiB work memory, 10,000 groups improved from 7.514 to 3.564 ms and 50,000 from 11.150 to 7.168 ms. At 100,000 groups the plan stayed the same. At 64 KiB, 128 groups still improved and 10,000 groups kept the sorted aggregate. These estimates guide plan choice and can be inaccurate.
* A simple numeric NULL test or eligible numeric column comparison with a constant can be an aggregate `FILTER`. A scan-level WHERE restriction has different semantics. A filter containing a remainder expression retained its old plan.
* Integer arithmetic is limited to an unfiltered `sum` over a single built-in int4 addition, subtraction or multiplication of two columns. The original checked operator stays in the aggregate. The [regression test](../../../modules/vexec/sql/vexec_agg_input.sql) checks intermediate overflow, a filtered-out overflowing row, NULLs, both batch formats, a missing attribute and parallel input.

**Keep auto mode for indexed lookups.** In the initial experiment, forcing vector execution for an indexed unique grouping key took 18.920 ms versus 16.543 ms. Forced indexed min/max took 1.184 ms versus 0.011 ms. The implementation kept the ordered index scan for the first query and both index-only scans for the second.

## Regression checks

All 52 pg_vexec tests, 12 metamorphic cases and 16 PostGIS pack tests passed. The six [additional boundary cases](edges.sql) used a batch scan in both layouts and matched native SQL. Two 382-query general sweeps and two nine-query PostGIS sweeps returned identical answers and plan node lists across the baseline and final builds.

Of the general controls, 22 exceeded a 1.5% slowdown on both CPUs in the initial 13-pair screen. None did so on both CPUs in the 81-pair repeats with reversed starting order. The two indexed min/max controls had very short execution times and high order sensitivity. In 400-pair repeats on each of two additional CPUs, both builds recorded 0.012 ms medians with 200 wins each for the candidate. The 1.5% screen selects queries to repeat. It does not guarantee performance on other queries or machines.

## Release suites

The paired comparisons use `937c9fa` and `242bca8`. Each series excludes one warmup pair per mode from timings and includes it in the output comparison. Changes are median within-pair percentages. Positive means slower. Separate elapsed medians can move in a different direction from the paired change.

| Suite | Mode | Pairs | Before s | After s | Paired change | Differences from upstream per build |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE | auto | 10 | 5.0765 | 5.0945 | +0.17% | 31 |
| PostgreSQL | force | 10 | 5.3337 | 5.3179 | −0.42% | 86 |
| PostgreSQL | off | 10 | 5.1049 | 5.1205 | +0.37% | 0 |
| PostGIS 3.7.0 | auto, original clusters | 10 | 8.0447 | 8.1127 | +0.92% | 3 |
| PostGIS | auto, fresh clusters | 6 | 7.0002 | 7.0038 | +0.00% | 3 |
| PostGIS | force | 10 | 8.1669 | 8.1942 | −0.05% | 9 |
| PostGIS | off | 3 | 8.2825 | 8.3444 | +0.95% | 0 |

The first PostGIS auto series and the reversed series both showed small increases. A repeat on fresh clusters using a different CPU showed an essentially flat paired median. The combined PostGIS auto median across 16 pairs was +0.17% wall time and +0.08% database active time. The different CPUs and concurrent work changed absolute times, so the table separates the two environments. The runs show no clear sustained suite slowdown. They cannot exclude a small regression.

Every pair matched byte for byte across all 243 PostgreSQL schedule outputs or 137 PostGIS core outputs. The comparison covered 72 pairs including warmups. PostGIS also ran two uninstall checks. Both builds matched upstream in off mode. The existing enabled-mode differences remained identical. PostGIS enabled outputs matched off after normalizing the two vector scan names.

See the [reproduction guide and catalog sources](reproduce.md), [measurement driver](compare.py) and [archive of raw rounds, plans and output comparisons](measurements.zip). Run `python3 verify.py` here to verify the archive and recompute the measurements.
