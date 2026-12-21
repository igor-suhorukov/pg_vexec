# Single-node experiments

Baseline `46c96ec`, PostgreSQL 19 REL_19_STABLE `29552d60514`, assertions and JIT off. Builds used GCC 14.2, cloned databases with the same statistics, local sockets and no distributed components. Times are milliseconds.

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
