# Recover selective outer joins after bounding the hash cost discount

The correction in `03dbb65` prevented an inflated multiway inner join estimate from subtracting tuple costs that PostgreSQL had never charged. The regression investigation identified two selective left joins with an index-only probe and a small forced partitioned join with a contradictory predicate. All returned the same answers as the original library.

On the same one-million-row wide fact fixture used in the blame investigation, a left join to a 10,000-key dimension followed by `count(d.category)` changed from a vector hash left join over an index-only scan to a native merge right join. The null-extended output rows were excluded from the discount. The new correction allows the discount for preserved index-only probe rows, bounded by their cardinality. The empty-probe right orientation is skipped, allowing its left orientation to return preserved rows without building a hash table over them.

Paired execution measurements on PostgreSQL REL_19_STABLE at `29552d60514c85a069245110f3754f21ea8be32e`, 128 MiB work_mem and JIT disabled, with 13 measured pairs after warmup. The input is cloned from an analyzed fixture. Times are execution medians from `EXPLAIN (ANALYZE, TIMING OFF)`; the percentage is the median paired change.

| Query | Before (ms) | Corrected (ms) | Paired change |
| --- | ---: | ---: | ---: |
| Indexed outer count, 1% matches | 44.423 | 42.562 | −4.2% |
| Indexed outer count, 50% matches | 52.646 | 49.574 | −6.0% |
| Forced partitioned join with empty probe | 0.299 | 0.315 | −2.7% |
| Scaled partitioned empty-side AUTO join | 27.243 | 27.840 | +4.5% (identical plan) |
| One-million-row empty-side AUTO join | 80.181 | 81.806 | +2.5% (identical plan) |

The two indexed count queries recovered the original plan and estimated cost. The empty-probe plan recovered the original left orientation, and a direct comparison against `00c6a55` gave 0.282 → 0.262 ms (median paired −9.2%). The low absolute duration of the small partitioned query makes individual measurements sensitive to scheduling and process startup.

A broader trial crediting the preserved input for every left and right join was rejected. It changed the one-million-row parallel aggregate with 1% dimension matches from 20.534 to 53.859 ms (+158.7% paired), and the scaled partitioned empty-side join from 27.540 to 39.302 ms (+40.4% paired). The narrower indexed-probe correction keeps their corrected parallel and native join plan shapes. This targeted approach preserves the bounded discount for multiway inner joins.

The `vexec_costs` regression test exercises a compact 100,000-row index-only probe, requires the vector hash join and verifies its result. The existing negative-cost multiway join test passes as well.

[Raw measurements and plans](03-measurements.tar.gz)
