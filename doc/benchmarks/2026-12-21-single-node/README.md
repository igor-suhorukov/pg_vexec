# Single-node experiments

Baseline `46c96ec`, PostgreSQL 19 REL_19_STABLE `29552d60514`, assertions and JIT off. Builds used GCC 14.2, cloned databases with the same statistics, local sockets and no distributed components. Times are milliseconds.

For ordinary single-node SQL, the largest measured gain was reducing the rows entering a many-to-many join. The benchmark changes have distinct scopes.

| Priority | Change | Activation |
|---|---|---|
| P0 | Reduce a filtered bridge to matching keys and avoid duplicate probes on indexed leaves | Automatic for eligible queries in AUTO |
| P1 | Adapt to severe cardinality errors | Set `vexec.join_feedback = on` |
| P1 | Prune manifest entries using exact partition values | Automatic with Iceberg pruning |
| P1 | Reuse heap projections within a stable snapshot | Set `vexec.heap_cache_kb` in a read-only repeatable snapshot |
| P2 | Maintain grouped counts and sums on writes | Install the optional rollup and query it explicitly |
| P2 | Fill parallel aggregate exchange frames directly | Automatic on eligible frame plans |

## Reduce a filtered bridge to matching keys

The 113 IMDb queries, data and indexes follow the [JOB study](../2026-12-18-job-optimizations/02-indexed-runtime-filter-credit.md). The locally reloaded heaps have fresh ANALYZE samples. For example, 26a is already much faster here than in the earlier study. Use the paired baseline below. With 128 MB work_mem, 2 GB shared_buffers and three workers allowed per Gather, all 113 AUTO answers matched the saved OFF answers. Compare estimated JSON plan trees, ignoring costs, then run each changed query with EXPLAIN (ANALYZE, BUFFERS, SETTINGS, TIMING OFF, VERBOSE, FORMAT JSON) in alternating order. [Samples](bridge.csv) include a warmup at round −1 and three measured pairs.

| Query | Original AUTO median | Matching keys median |
|---|---:|---:|
| 20a | 1001.402 | 615.275 |
| 20b | 841.409 | 460.996 |
| 20c | 435.899 | 254.277 |
| 26a | 414.125 | 134.612 |
| 26b | 97.910 | 43.591 |
| 26c | 25991.273 | 301.531 |

In the initial SQL screen on 26c, an IN subquery took 1449 ms, a DISTINCT subquery 531 ms, and OFFSET 0 on the filtered join 233 ms. The last variant kept duplicate keys and needed more downstream work. On 26a and 26b DISTINCT took 100 and 33 ms, comparable with OFFSET 0 at 103 and 34 ms. A broader DISTINCT rule worsened 11c from 61 to 224 ms. Requiring at least eight estimated rows per key on both sides excludes that case (about five on the company side, versus 39 on the cast side). Single equality lookups in 16b and 17a did not benefit consistently. The rule targets a selective constant list on a dimension joined to a bridge by integer equality. The other bridge key is its only contribution to the remaining inner joins. The query must observe only built-in extrema or distinct counts. The original equalities, ACL checks and NULL semantics remain. Disable with `vexec.enable_join_filter = off` to investigate a plan.

## Avoid transferring a predicate back to a unique index

Reproduce with the setup in [vexec_feedback.sql](../../../modules/vexec/sql/vexec_feedback.sql), replacing 120000 with 8000, leaving feedback off and running the first SELECT twice with EXPLAIN (ANALYZE, TIMING OFF). The old plan discarded 31,996,000 pairs at a semi join and took 613.526 and 605.923 ms. AUTO now keeps the unique index probe (3.890 and 3.254 ms). The original 120,000-key case was cancelled. FORCE retains the old rewrite for coverage.

## Learn from underestimated probes

Set `vexec.join_feedback = on` in AUTO to sample serial aggregate joins in the current backend. Repeatedly plan an unparameterized SELECT. At least 65,536 outer rows and a 32-fold underestimate make an indexed inner relation a candidate for a hashable join on the next fresh plan if it fits the estimated hash budget. The 32-entry history uses the analyzed tree (including literal values) and role. Each sample lasts eight plan lookups. Cached plans are left alone. No result data is cached. The setting defaults to off since a changed data distribution can make this advice stale.

Three consecutive EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, FORMAT JSON) executions per query in a new session gave the following times. These are sequential observations including warm-cache effects. The separate [regression](../../../modules/vexec/sql/vexec_feedback.sql) verifies a changed join after a regular SELECT and checks isolation from another literal.

| JOB | First | Second | Third |
|---|---:|---:|---:|
| 6d | 2727.767 | 688.202 | 646.377 |
| 16b | 6386.354 | 2005.780 | 2170.813 |
| 17a | 4090.726 | 1479.974 | 1498.755 |
| 17b | 3103.828 | 1172.376 | 893.056 |
| 17e | 4237.505 | 3672.739 | 3797.869 |

## Iceberg partitions without column statistics

The v2 reader uses each manifest's spec and partition field IDs. Integer and date identity values and day(date) supply missing bounds. Nulls and other transforms have no additional pruning. Explicit zero added and existing file counts allow skipping a deleted-only manifest body. Other manifests still have to be read to preserve file numbering and delete semantics.

Run make_iceberg.py with count 128, then the day predicate in [iceberg.sql](../../../modules/vexec_parquet/test/sql/iceberg.sql) in serial FORCE, six times on a fresh server. The timed fixture had 32 live manifests before the regression added an unavailable retired manifest. Both builds returned 4,096 rows and sum 8,386,560, also with pruning disabled. First execution opened 128 versus 1 Parquet footers and took 26.628 versus 29.639 ms. The next five psql times had medians of 1.069 versus 0.299 ms. The single cold observation does not establish a startup improvement.

## Heap projection reuse

Set `vexec.heap_cache_kb = '32MB'` inside a REPEATABLE READ READ ONLY transaction. One complete serial heap projection of fixed-width by-value columns can be reused under the same role. The first reader copies build-layout columns and NULL masks. EXPLAIN ANALYZE reports a hit when subsequent scans read them. The payload is capped by work_mem and the setting (default zero). Even a partial or oversized scan can occupy that space until transaction end. Normal READ COMMITTED traffic, temporary tables, RLS, parallel plans, page filters and TIDs are excluded.

For a million rows produced by `SELECT i AS id, CASE WHEN i%13<>0 THEN i%9000 END AS v FROM generate_series(1,1000000)i`, run `SELECT sum(v),max(id) FROM hc` three times in each transaction with AUTO, parallel workers disabled and work_mem 64 MB. Alternate the setting between 0 and 32 MB for a warmup pair and seven timed pairs, checking the sum 4149691462 and maximum 1000000 each time. Median EXPLAIN ANALYZE (TIMING OFF) times by position were 8.285, 10.620, 8.896 ms disabled and 10.074, 1.456, 1.407 ms enabled. The [median three-query total](heap.csv) fell from 27.940 to 13.373 ms. The population cost makes this a poor choice for a single scan.

## Local parallel aggregation

When a partial aggregation sends fixed-width states through local Arrow frames it now fills each partition's columns directly. This removes the intermediate virtual tuple and two array copies per group. Ordered-set direct arguments and variable-width results keep the general path. The default packed-group transport remains available.

Using the hc table above, FORCE, 3 workers, 128 MB work_mem, zero parallel setup cost and min_parallel_table_scan_size, parallel_tuple_cost 0.01, cpu_operator_cost 0.25 and enable_packed_groups off, time `SELECT id%250000 k, count(*),sum(v),min(id),max(v) FROM hc GROUP BY 1` with EXPLAIN (ANALYZE, VERBOSE, TIMING OFF). These settings deliberately exercise frame exchange. Both arms launched three workers. Leader frame preparation fell to zero slot rows. After one warmup pair the candidate won 15 of 20 alternating pairs, median 51.233 to 47.496 ms. Both arms matched OFF for the group count and four column totals. [Raw samples](exchange.csv) report the leader counter.

## Incremental reports for local heaps

Upgrade the extension to 1.6. For a trusted single writer that owns both tables, in READ COMMITTED, run the following once.

```sql
SELECT vexec.create_rollup('public.sales', 'store_id', 'amount', 'sales_summary');
SELECT key, rows, nonnull, total FROM public.sales_summary;
```

The columns are the group key, count(*), count(amount) and sum(amount). The key is a non-null integer and the measure is a nullable integer. SQL clients query the summary explicitly. Installation takes a SHARE ROW EXCLUSIVE lock to coordinate the initial scan with writes. Four AFTER STATEMENT triggers maintain a single summary in the same schema. Transition tables combine all deltas per key in a statement, with row locks taken in key order. This adds write work and can create contention. The [regression](../../../modules/vexec/sql/vexec_rollup.sql) exercises NULLs, the minimum integer, key moves, rollback, deletion and truncation.

Use only on permanent standalone heaps without RLS, with origin triggers enabled. Readers can be granted SELECT on the summary. Leave its data to the triggers. Writers must operate as the owner. Before changing these columns, partitioning, moving or replacing the tables, or doing a logical restore, plan to recreate the rollup. The trigger checks the summary OID to prevent a replacement table receiving changes. A logical restore changes OIDs. To detach, lock the source against writes and drop the four triggers named vexec_rollup_insert, vexec_rollup_update, vexec_rollup_delete and vexec_rollup_truncate on the source in one transaction. Retire the old summary before reusing its name.

### Read and write costs

Start with one million rows `(i%1000, nullif(i%13,0))`, with i from one. Compare the GROUP BY against the summary, then insert a batch of 10,000 rows `(i%1000, nullif(i%17,0))` on both the plain copy and the maintained table. Alternate the order, serial AUTO, 64 MB work_mem. Verify both EXCEPT ALL directions after every batch, then again after a multi-key UPDATE and DELETE. The test exercised an upgrade from 1.5. [Samples](rollup.csv) include the warmup as round 0.

| Median of 11 executions | Plain | Maintained |
|---|---:|---:|
| Report over 1,000 groups | 10.270 | 0.038 |
| INSERT including trigger | 1.292 | 5.685 |

The extra 4.39 ms per batch cost less than one full report saved on this workload. EXPLAIN (ANALYZE, TIMING OFF) excludes client result transfer. Single-row writes and other cardinalities can have very different economics.

## Iceberg test isolation

The first partition fixture reused the ordinary Iceberg snapshot's physical files. Running both tests in the same session changed a subsequent cold-footer count from 1 to 0. The partition fixture now writes separate files. The original cold-footer assertion is unchanged.

## Parallel worker lifetime

In the Parquet governance test a parallel worker intermittently exited with SIGSEGV. The same repeated two-worker restricted Iceberg aggregate crashed the original and modified builds. Both worker traces ended in Arrow 26.0.0's thread pool. Explicitly shutting down the private fetch pool at backend exit waits for the last tasks before static destructors run. The reproducer completed 301 parallel reads with a diagnostic signal handler and 501 with the ordinary executable. The standalone [worker.sql](worker.sql) then completed 300 more, each returning 23, 253, 0 and XXXXXXXX. Run it with psql in a fresh test database with vexec and vexec_parquet preloaded, vexec_parquet installed, and the Parquet harness's REST fixture active.

## Performance and result checks

The comparison used independent installations on the same machine. Both used PostgreSQL REL_19_STABLE at `29552d60514c85a069245110f3754f21ea8be32e`, matching the local tracking branch and the archive embedded commit ID. The test binaries isolate these changes from concurrent ASOF development. Run [summarize.py](summarize.py) to recalculate the percentages. Positive values mean more time. The timings describe these runs, with no assumed tolerance for a slowdown.

### PostgreSQL and PostGIS

The [paired samples](suites.csv) use warmup round zero and alternate execution order. For each suite and mode, take the median of candidate/baseline time ratios for measured pairs. The [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py) runs parallel_schedule in a fresh instance. The [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py) runs PostGIS 3.7.0 core, including installation and removal, with query parallelism off. It samples database active time before database removal. Raster, topology, SFCGAL and interrupt tests were disabled in the PostGIS build.

| Suite | Metric | OFF | AUTO | FORCE |
|---|---|---:|---:|---:|
| PostgreSQL, 3 pairs | wall | −0.61% | −0.77% | −0.52% |
| PostGIS, first 3 pairs | wall | −0.28% | +8.25% | −14.27% |
| PostGIS, first 3 pairs | active | −0.13% | +6.57% | −12.15% |
| PostGIS, 4 pairs run separately | wall | — | +0.29% | +0.54% |
| PostGIS, 4 pairs run separately | active | — | +0.05% | +0.66% |

During the initial PostGIS AUTO and FORCE runs, a second ClickBench series overlapped on separate CPU sets. The much smaller variation in a follow-up with no other benchmark scheduled makes that the more useful comparison. In that follow-up two of four FORCE active-time ratios were within 0.02% or negative. The data cannot rule out small slowdowns.

All 243 PostgreSQL result files were byte-identical between builds in all 12 comparisons. Each PostGIS run reported 139 tests, with the same 137 core output files between arms. Upstream expected-output differences on both builds were 0/31/86 for PostgreSQL and 0/3/9 for PostGIS in OFF/AUTO/FORCE. They remain open. A baseline match only establishes that the changes introduced no new differences in those suites.

### ClickBench

Both clusters used the same analyzed 10,000,000-row hits Parquet file, Arrow batches, 16 workers allowed, 2 GB shared buffers and 64 MB work_mem. For each of 43 queries, compare answers first, using stable secondary ordering for tied LIMIT results, then time the original SQL with EXPLAIN (ANALYZE, VERBOSE, TIMING OFF, SUMMARY, FORMAT JSON). Alternate server order. Sum the 43 per-query execution medians after excluding round −1. [Paired samples](clickbench.csv) include worker counts. [Answer checks](answers.csv) record a common digest of the sorted CSV results after equality testing. All signatures matched on node type, provider, strategy, partial mode and planned workers.

| Series | Pairs | AUTO before | AUTO after | Change | FORCE before | FORCE after | Change |
|---|---:|---:|---:|---:|---:|---:|---:|
| First (final) | 5 | 3041.050 | 2987.231 | −1.77% | 2951.558 | 2969.106 | +0.59% |
| Overlapping PostGIS (repeat) | 10 | 3274.276 | 3275.308 | +0.03% | 3156.861 | 3179.308 | +0.71% |
| Separate run after the Arrow fix (quiet) | 8 | 2912.944 | 2917.007 | +0.14% | 2939.715 | 2938.354 | −0.05% |

There is no material suite-wide gain on this Parquet workload. The new join rules target multi-table queries, the heap cache is disabled, the feedback setting is off, and the new exchange path applies only to eligible non-packed partial states. For example, Q33 runs with packed groups.

Ten mode/query pairs had positive median paired changes in each full series. Retest those cases for [20 more pairs](followup.csv), reversing the server order. Six of those paired medians changed sign, including Q33 FORCE at −3.17%. Q12 AUTO and Q36 FORCE had the largest remaining increases across their 43 pairs at +2.49% and +4.11%. Both used packed groups. In [100 additional pairs](long.csv) Q12 AUTO measured −0.28% with 51 wins and Q36 FORCE measured −1.56% with 54 wins. The earlier apparent slowdowns did not persist. Keep these selected retests separate from the full-suite totals.

### Final verification

Rechecked the complete set of 113 IMDb AUTO answers after the remaining changes. Every value matched the saved OFF reference. The same six queries in the bridge experiment changed estimated plan structure. Both the isolated build and a fresh build including the separately committed ASOF work at `f30c0b5` passed all 59 vexec tests. The final Parquet build passed 22 regression and 5 isolation tests twice. Later working-tree changes to ASOF are outside these comparisons.
