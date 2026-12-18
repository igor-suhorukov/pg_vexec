# Direct Parquet Q3 and Q4 performance

On the same 41,169,720 taxi rows and 16 physical cores used in the
[original benchmark](README.md), two query rewrites improve the current
pg_vexec build. Two source prototypes also accelerate the original SQL.

All tests use PostgreSQL 19.0 and pg_vexec at `9c1bdf8` with the same
`vexec_parquet` table, Parquet inputs and worker limit as the original
benchmark. Each screening arm used one warmup and three measured
executions. The query-layout experiment used one warmup and five
measurements. The source experiments used one warmup and seven
measurements per build, with baseline builds before and after the
candidate. The timings in each table are median client-reported query
milliseconds for that experiment.

## SQL changes on the existing build

| Q3, screening | Time (ms) | Speedup |
| --- | ---: | ---: |
| Original | 156.751 | 1.00× |
| Integer year | 96.931 | 1.62× |

```sql
SELECT passenger_count,
       date_part('year', tpep_pickup_datetime)::int AS year,
       count(*) AS n
FROM trips_parquet
GROUP BY passenger_count, year;
```

| Q4, query-layout experiment | Time (ms) | Speedup |
| --- | ---: | ---: |
| Original | 358.356 | 1.00× |
| Aggregate in materialized CTE, sort outside | 329.990 | 1.09× |
| Integer year and distance | 186.029 | 1.93× |
| Integer year and distance, sort outside materialized CTE | 153.067 | 2.34× |

```sql
WITH grouped AS MATERIALIZED (
    SELECT passenger_count,
           date_part('year', tpep_pickup_datetime)::int AS year,
           trip_distance::bigint AS distance,
           count(*) AS n
    FROM trips_parquet
    GROUP BY passenger_count, year, distance
)
SELECT *
FROM grouped
ORDER BY year, n DESC;
```

The integer rewrites matched every original result by key and count.
On this dataset, pickup years range from 2002 to 2026 and rounded
distances from 0 to 398,609. PostgreSQL's float8-to-integer casts use
the same `rint` rounding as `round(float8)` within the integer range.
These rewrites change SQL output types and would raise errors on NaN,
infinity or out-of-range input.

The original Q4 repartition exchanges tuples, with up to 4,096
8-KiB temporary blocks written and 1,024 read. Putting the aggregation
in a materialized CTE and sorting the 2,048 final groups uses packed
groups, with zero temporary blocks. Putting the year first in the
SELECT and GROUP BY lists also enables packed groups and eliminates
the temporary I/O. The CTE preserves the original column order.

## Source prototypes for unchanged SQL

| Build | Q3 (ms) | Q4 (ms) |
| --- | ---: | ---: |
| Original before prototypes | 156.598 | 340.880 |
| Float8 round kernel | 158.633 | 239.918 |
| Round kernel and float8 grouping fast path | **133.934** | **192.761** |
| Restored original | 161.111 | 349.366 |

Compared with the first baseline, the combined prototypes improved
Q3 by 1.17× and Q4 by 1.77×. Q4 with the prototypes and the
materialized CTE, keeping the original expression types, measured
167.274 ms against 195.624 ms for the original query shape on the
same candidate build. ClickHouse Local measured 159.592 ms and
DuckDB (matching rounding) 147.690 ms in the earlier benchmark.

The changes were built in a disposable container and are provided as
experimental patches in the [tuning archive](tuning.zip).

### 1. Vectorize PostgreSQL's SQL round(float8) function

In [k_arith.c](../../../modules/vexec/expr/k_arith.c), add an
`rint` unary arithmetic operation for both `F_ROUND_FLOAT8` (SQL
`round`) and `F_DROUND` (the other PostgreSQL function with the same
implementation). The first prototype registered only the latter
alias, so it did not accelerate the benchmark's SQL function. The
corrected prototype registered both.

The original Q4 scan reported one kernel step (the existing
`date_part` kernel) and one row-by-row target (round). The original
partial VecAgg consumed rows. The corrected scan reported two kernel
steps and the partial VecAgg consumed batches. This single change
improved median Q4 time from 340.880 ms to 239.918 ms.

### 2. Specialize hash aggregation of float8 keys

[vecagg.c](../../../modules/vexec/exec/vecagg.c) currently places
float8 grouping keys in its generic function-call path. The candidate
reads eligible flat float8 arrays directly, hashes with the same
normalized float value as PostgreSQL's hashfloat8, and compares
using `float8_eq` directly. The candidate preserves the original
group representative Datum and handles signed zero and NaN according
to PostgreSQL equality. It retains the generic path for other keys.

This improves both original queries, since Q3 groups on the float8
result of `date_part` and Q4 groups on two float8 expressions.
The integer-key SQL experiments show there is additional room for
improvement through typed batch grouping, including repeated-key
runs for float8 columns with normalized equality.

### 3. Permit packed exchange through reordered grouping projections

The original Q4 group keys are ordered as year, passenger count, and
distance. Its projection emits passenger count first, then year and
distance. The partial VecAgg's packing eligibility currently requires
no projection (`pack_ok` in
[vecagg.c](../../../modules/vexec/exec/vecagg.c)). As a result, Q4
switches to tuple-based VecRepartition.

A production optimization should recognize safe column permutations
across the partial/final aggregate, preserving the mapping of keys
and states across the exchange. Alternatively, the planner could
keep a packable internal projection and apply the final column
permutation above the aggregation. The CTE and reordered-column
experiments measured the benefit of this change without modifying the
packing implementation.

## Planner statistics and worker tuning

The original plan estimated 15.5 million final output rows for
both Q3 and Q4, compared with 23 and 2,048 actual groups. In the
fresh experiment, the same estimate was approximately 11.3 million.
Expression-level multivariate statistics improved the estimates
to 9 and 210 groups in the repartitioned final plans.

```sql
CREATE STATISTICS taxi_q3 (ndistinct)
ON passenger_count, (date_part('year', tpep_pickup_datetime))
FROM taxi_parquet;

CREATE STATISTICS taxi_q4 (ndistinct)
ON passenger_count, (date_part('year', tpep_pickup_datetime)),
   (round(trip_distance))
FROM taxi_parquet;

ANALYZE taxi_parquet;
```

| Original SQL | Q3 (ms) | Q4 (ms) |
| --- | ---: | ---: |
| Default, screening | 156.751 | 332.587 |
| Disable repartition, screening | 1,651.473 | 3,431.066 |
| 11 workers, screening | 187.444 | 405.154 |
| 7 workers, screening | 248.544 | 531.999 |
| Statistics, default | 157.172 | 318.899 |
| Statistics, disable repartition | 153.259 | 389.767 |

Reducing workers slowed both queries. Before the expression
statistics, disabling repartition caused pg_vexec to choose
a serial aggregation. The statistics enabled a parallel
Gather-and-finalize alternative, but the original default plan
remained competitive. Query tuning alone cannot resolve the float8
expression and grouping costs.

## Validation and scope

Every timed SQL variant was compared with the original Q3 or Q4
result groups and counts. The source prototype runs were compared
against the original benchmark's saved answers. A separate
100,000-row check evaluated float rounding through a vector scan
and float grouping through VecAgg, using ties, signed zeros,
NaN, infinities, maximum finite float8, subnormal values and NULL.
The rounding result bits and group counts matched the native executor.

The prototypes have only undergone these targeted checks. Full
extension regression testing, cross-platform builds and packed
projection implementation are subsequent engineering work. The
tracked extension sources were left as they were.

The [tuning archive](tuning.zip) contains all raw timings, verbose
plans, scripts, the two experimental patches, intermediate
experiments, and edge-case results. The [original measurements](measurements.zip)
contain the input hashes, engine versions, and reproduction setup.
