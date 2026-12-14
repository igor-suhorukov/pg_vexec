# Scan, aggregate and spatial join measurements on REL_19_STABLE

The comparison starts at `146e9de` and ends at `0ae4018`. PostgreSQL 19.0
was built from `origin/REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`.
The PostGIS version was 3.7.0. All runs used disposable databases. See
[reproduction instructions](reproduce.md), the [initial catalog experiments](experiments.md)
and the [final timings, plans, checksums and test log](implementation.zip).
Run `python3 summarize.py` here for the numerical comparisons.

## Aggregation

In auto mode a plain heap scan can win on the cost of handing out rows
even when a following aggregate can consume batches directly. The planner
can now price the extra full path. It requires matching input columns,
row estimates and parallel properties, unfiltered heap input and simple
vectorizable sums of smallint, integer, bigint or double precision.
The existing minimum row check still applies. These changes leave global
costs, index paths and worker limits intact.

| Change | Comparison with parent | Median execution in ms | Pairs |
|---|---|---:|---:|
| `6386456` serial batch input | Four sums over 150k rows | 4.723 → 0.973 | 31 |
| Same change | Nullable sums with a column after text | 5.432 → 2.345 | 31 |
| `93904f5` partial batch input | Four integer sums over 500k rows with two workers allowed | 7.896 → 3.509 | 31 |
| `5104b8d` three-column heap reader | Three integer sums over 500k rows with two workers allowed | 3.804 → 3.669 | 81 |
| Same reader with Arrow batches | Same query | 3.880 → 3.615 | 81 |
| `0ae4018` cache fixed lengths | Filtered smallint sum over 150k rows | 0.673 → 0.628 | 81 |
| Same change with Arrow batches | Same query | 0.674 → 0.627 | 81 |

The parallel planner change first showed a 5–7% slowdown for three sums
with an unchanged plan. Giving the cached heap loop a constant width of
three inside the existing function cost 4.0% on the nullable two-column
control. Moving the dispatch into the main page loop slowed two filtered
queries by 4.7–8.5%. The final reader dispatches from the cached path
and keeps the unrolled function separate. The `trials` directory in the
archive records the alternatives. The isolated serial comparison against
the parent was close to flat for three sums.

On the first three-column build two filtered smallint sums repeatedly
took longer despite unchanged plans. Caching fixed lengths for every
width helped those cases but cost up to 3.1% for three mixed-width
columns. Caching lengths for one or two columns only retained the
smallint gain in both layouts. Compared with the original build,
`i2_filter1` won 159 of 162 pairs and `scan_pair` won 161 of 162.

The two final 81-pair comparisons against the original build used opposite
starting orders. Each run excluded three warmup pairs.
The measurements below are median server execution times in milliseconds.

| Query | First server pair | Second server pair | Wins |
|---|---:|---:|---:|
| Four sums, 150k | 5.218 → 1.071 | 5.180 → 1.116 | 162/162 |
| Nullable, 150k | 5.982 → 2.643 | 5.905 → 2.561 | 162/162 |
| Four sums, 500k, two workers allowed | 8.772 → 4.250 | 8.547 → 3.935 | 162/162 |
| Eight sums, 500k, two workers allowed | 9.177 → 5.216 | 10.005 → 5.780 | 162/162 |

## Generic indexed extent for compact batches

[`d8e640f` supplies a psql helper](../../../modules/vexec_postgis/README.md#pruning-an-indexed-join-before-analyze).
It accepts a relation and a geometry column. It generates an uncorrelated
subquery over that column and obtains the SRID from the column declaration.
Use the expression in an additional overlapping-box condition and retain
the original exact predicate. No application schema is installed or
recognized by the planner. The caller chooses when to use the helper.

The [assignment driver](assignment.py) uses the existing Thailand fixture.
The measured wall time includes loading the helper, resolving metadata,
scanning for the extent, the exact join and the full assignment CTAS
under EXPLAIN ANALYZE. COPY, validation and cleanup are outside the
timing. Each case checks the first warmup and final result against native
ordered arrays. The comparison used default join switches.

| Scenario | Pairs | Original ms | With helper ms |
|---|---:|---:|---:|
| 12,710 fresh rows, 128 MB | 21 | 185.725 | 55.581 |
| Same input, 4 MB | 12 | 181.860 | 56.525 |
| Duplicate preassigned values | 12 | 122.117 | 61.853 |
| First 4,096 rows by ID | 12 | 86.348 | 16.084 |
| Two distant outliers | 12 | 172.401 | 89.262 |
| One row | 12 | 0.648 | 0.963 |
| Native PostGIS on the full input | 12 | 156.371 | 167.641 |

The main trial won 21/21 pairs. One index search retrieved 854 of 41,380
polygons, replacing 12,710 searches. Shared buffer hits fell from 75,329
to 17,049. The exact join returned 25,713 pairs. Use the original query
for individual lookups and verify the plan on widely dispersed data.
In the outlier case an unpruned box join took 81.960 ms. These results
do not justify enabling a rewrite for every spatial join.

## Controls and limitations

Only `scan_four` and `nullable_all` changed node names in the 382-query
sweeps. The medians across queries of the paired time ratios were 0.9927
and 0.9742. We repeated seven controls that were over 1.5% slower in both
sweeps. None stayed over that threshold in both 81-pair repeats.
The 9,999-row width tests kept their plans. The 32 edge cases agreed with native execution, including
missing attributes, NULL, NaN, cancellation and overflow SQLSTATE 22003.
Parallel floating-point sums may still differ in the last digits because
of addition order.

All nine spatial queries retained their plans, with median ratios of
0.9988 and 0.9938. The point-in-polygon `intersects` control merits
separate attention. With 101 pairs on two fresh servers per build it
took 5.3% and 6.6% longer in auto, and 7.6% and 3.2% longer with the
extension off. Both used the native sequential scan. A further 61-pair
pass on CPU 4 measured +0.4% in auto, +4.9% off and +0.9% in force.
On separate servers preloading PostGIS first, the changes were +1.2%,
−0.8% and −1.3% respectively. The variation also occurs with the new
planner paths inactive. The tests do not establish the cause or rule
out a slowdown on that query.

After all release and other timing jobs ended, two 121-pair repeats of
the same control measured +0.14% and +1.24% in auto and +0.38% and
+1.44% in off. See `standalone` in the archive. The PostGIS library
and the executable text of the pack matched across builds.

## Release suites

All 50 pg_vexec tests, 12 metamorphic cases and 15 pack tests passed.
Every saved release output file matched the original extension byte for
byte within each pair, including warmups. The checks covered the 243-test
PostgreSQL parallel schedule and 137 PostGIS core SQL scripts plus two
uninstall checks. The PostGIS build excludes optional components, slow
cases, upgrades, interrupts and loader/dumper tests.

In off mode both builds passed upstream expectations. Both builds differ
from those expectations in enabled modes. PostgreSQL had 31 differences
in auto and 86 in force, PostGIS had three and nine respectively. PostGIS
also matched off after normalizing the two vector scan names. These are
comparisons with the baseline extension in each mode.

Times are median seconds for a complete run. The change is the median of
**within-pair** changes in elapsed time, so its sign can differ from the
change between the two medians. Positive means slower. Warmups are
excluded. See the output manifests and raw rounds in the archive.

| Suite | Mode | Pairs | Original s | Final s | Change | Middle half of changes |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE | auto | 10 | 5.832 | 5.786 | +0.19% | −0.61% to +0.72% |
| PostgreSQL | force | 10 | 6.185 | 6.053 | −2.21% | −3.05% to −1.08% |
| PostgreSQL | off | 10 | 5.871 | 5.903 | +0.64% | −0.07% to +1.42% |
| PostGIS 3.7.0 | auto | 17 | 8.704 | 8.807 | +0.26% | −0.40% to +1.83% |
| PostGIS | force | 11 | 9.101 | 9.137 | +0.20% | −1.72% to +1.10% |
| PostGIS | off | 4 | 8.695 | 8.747 | +1.20% | −0.16% to +2.16% |

Both auto interquartile ranges cross zero. These measurements support the
focused gains but cannot guarantee zero regression. PostGIS database
active time changed by +0.66% in auto, +0.38% in force and +0.63% off.
The application-specific workload only appears in the separate benchmark.
The release suites use the unchanged SQL from upstream.
