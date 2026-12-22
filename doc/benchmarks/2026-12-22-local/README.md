# Local query experiments on REL_19_STABLE

The control is pg_vexec 9797ee7, PostgreSQL 29552d60514, GCC 14, no assertions, JIT off, C locale, UTF8. The two local clusters share the same external files. Both run on CPUs 0–15 with up to 16 workers, AUTO, Arrow and 64 MB work_mem unless indicated. Times are server execution milliseconds from EXPLAIN ANALYZE with TIMING OFF. The CSV includes a warmup (-1) excluded from medians. Each successive pair reverses order. The driver also checks sorted CSV results including duplicates in separate sessions.

## Choosing a local optimization

For recurring scans of one immutable local file, choose the preparation that matches the repeated report. Use the [SQL API](../../../modules/vexec_parquet/README.md#repeated-reports-on-one-local-file) on the connection that will run it. For a one-off scan, the full build usually costs more than the saving. The [final suite checks and reproduction guide](validation.md) separate ordinary execution from prepared sessions. The [sparse text grouping experiment](sparse.md) covers the second planner change to grouped distinct.

For heap joins with high fanout, the opt-in bridge rewrite is independent of Parquet. It is most useful when the query wants a minimum or maximum over one table and the other tables only decide which rows qualify.

## Grouped distinct on integer codes

Run pair.sql in DuckDB from a directory beside spatialbench-followup with the project's ClickBench 10M file. Mount the output as /study. Run init-pair.sql on both clusters. With sockets /tmp/s0 and /tmp/s1, run `python3 compare.py pair 11 pairs.q`. The encoded fixture is a separate diagnostic, outside the original 43 queries.

| Case | Before ms | After ms | Faster pairs / 11 |
|---|---:|---:|---:|
| Encoded Q14 | 45.386 | 25.068 | 11 |
| With a tie breaker | 50.406 | 43.326 | 10 |
| Nullable and negative keys | 27.866 | 24.869 | 9 |
| All groups | 27.556 | 23.969 | 9 |
| Seven groups | 3.016 | 3.023 | 5 |
| 1 MB work_mem | 39.296 | 35.695 | 10 |

The first four and last plans drop from two VecRepartition nodes to one. The seven-group case retains its original single exchange. At least one Parquet unit must supply sufficient evidence of cardinality for the new route. The direct path ranks pairs without the extra tie breaker. An ordered secondary key exercises the general aggregation path.

## MIN and MAX across a many-to-many bridge

The same candidate cluster ran the seven IMDb tables for JOB 17 from [JOB revision a396036](https://github.com/gregrahn/join-order-benchmark/tree/a39603662e023e449cb2121997a5034df9e02ebf) and the [CWI IMDb archive](https://event.cwi.nl/da/job/imdb.tgz), with primary and foreign key indexes and VACUUM FREEZE ANALYZE. Use `DB=job SOCKET=1 python3 compare.py job 3 job.q`. The statements explicitly switch robust transfer off and on. Both sessions use three workers per gather, PostgreSQL batches and 128 MB work_mem.

| JOB | Off ms | On ms |
|---|---:|---:|
| 17a | 3266 | 908 |
| 17b | 2730 | 2147 |
| 17c | 2601 | 2023 |
| 17d | 2653 | 2148 |
| 17e | 3675 | 1030 |
| 17f | 3519 | 2104 |
| 17a with a narrow key range | 13.44 | 13.51 |

Summed medians for the six original queries were 18.445 and 10.360 seconds. All 18 measured pairs improved. The range predicate prevents the rewrite. A selective dimension can still match few bridge rows, so the feature stays under the existing opt-in vexec.enable_robust_transfer flag. Look for two distinct sets in the plan. No result depends on a foreign key constraint.

## Exact text codes and late reads

Install vexec_parquet 1.5 or use `ALTER EXTENSION vexec_parquet UPDATE` after installing the libraries and restarting PostgreSQL. Use `SELECT vexec_parquet.prepare_codes('events','label')` with vexec.mode set to auto or force. The function returns the number of rows. Reuse that connection for reports, then use `SELECT vexec_parquet.clear_projection()` or close the session to release memory. A new projection replaces the previous one. Preparation requires explicit EXECUTE and table SELECT privileges. Grant it only to trusted users. Prepare before planning the report.

The supported source is a single immutable local file and a C-collated text column. The build checks exact bytes across all row groups. It temporarily uses maintenance_work_mem for a dictionary, checked every 8192 rows. The retained array uses four bytes per row and the counting scratch array uses another four per row. Each must fit work_mem. Unfiltered COUNT(DISTINCT column) scans first occurrences and excludes NULL. GROUP BY with descending COUNT(*) and LIMIT 1–64 reads the winning strings from the original file. Secondary sorts, joins and filters retain the original plan. Prepared plans recheck the projection generation, user, budget and file identity. Relcache invalidation disables the projection. File metadata checks are a safeguard for replacements between statements. Never modify files in place or during queries.

Run `python3 compare.py codes 11 code.q` on the same original ClickBench file. Every pair was faster and all answers matched. EXPLAIN ANALYZE reported 10 keys fetched for both Top-N queries.

| Query | Baseline ms | Prepared ms |
|---|---:|---:|
| Q34 | 145.545 | 76.860 |
| Q35 | 135.945 | 76.454 |
| Q06 | 42.142 | 3.434 |

One URL preparation took 2651 ms with maintenance_work_mem set to 1 GB. At the observed Q34 savings the cost is recovered after about 39 repeats. These timings exclude preparation and represent a repeated report experiment. The 43-query guard uses no projections. To test replacement, run swap.sql in DuckDB and replace.sql in psql in the same disposable /study directory. The cached plan reported active then inactive, and answered 11 then 7. The regression fixture uses different columns, repeated values, NULLs and multiple row groups.

## Repeated immutable expressions

Use `python3 compare.py expr 9 expr.q`. The projection keeps one truth bit for each row of a literal LIKE predicate or an int32 length with -1 representing NULL. It only matches the prepared relation, column, collation and exact pattern. The executor computes COUNT(*) over a matching LIKE predicate or an unfiltered scalar SUM or AVG of length(text) on each invocation. Additional filters, different patterns and DISTINCT lengths use their normal plans. The compact LIKE bitmap currently uses the same conservative row count guard as the code array.

| Case | Baseline ms | Prepared ms | Faster pairs / 9 |
|---|---:|---:|---:|
| Q21 | 62.387 | 0.112 | 9 |
| Other pattern, ordinary scan | 63.897 | 62.593 | 7 |
| SUM of URL lengths | 64.518 | 3.464 | 9 |
| AVG of URL lengths | 65.111 | 3.660 | 9 |

In one separate run of prepare.sql the LIKE, length and phrase code preparations took 2137, 2499 and 1426 ms respectively. At these rates Q21 pays off after about 35 identical reports, length after about 41 and Q06 after about 37. These are single observations on a warm file. The grouped Q28 and conjunctions in Q23 are outside this path.

## Verified unique grouping keys

`SELECT vexec_parquet.verify_unique('events','sequence_no')` checks an entire integer or bigint column, sorting an int64 array with a maintenance_work_mem bound. A NULL or duplicate raises an error. The session retains the proof for that column and file version. It occupies the same single slot as the text projections. This does not declare a table constraint.

For a GROUP BY including that column, each group has one surviving row. If the only sort key is COUNT(*) DESC, any K matching rows suffice. The extra plan limits the scan, then PostgreSQL computes the original aggregates on those rows. Additional sort keys, OFFSET, WITH TIES, HAVING, aggregate filters and complex predicates keep the ordinary plan. The tests cover COUNT(*), integer SUM and AVG, with and without a text inequality filter.

Use `python3 compare.py unique-test 11 unique.q`. In Q32 and Q33 every row ties, so the test checks ten different keys in each result and compares the complete groups for those keys to PostgreSQL with vexec off. The two ordered controls compare complete sorted answers directly.

| Query | Baseline ms | Verified ms | Faster pairs / 11 |
|---|---:|---:|---:|
| Q32 | 48.876 | 1.354 | 11 |
| Q33 | 123.123 | 0.856 | 11 |
| Q32 with tie breaker | 50.040 | 49.306 | 7 |
| Q33 with tie breaker | 132.219 | 140.703 | 3 |

One verification took 1890 ms for 10 million keys. At these savings that takes about 40 Q32 or 16 Q33 repetitions to recover. The ordered controls both kept their full scans. The slower ordered Q33 is included in the [follow-up measurements](validation.md#what-changed-during-testing).
