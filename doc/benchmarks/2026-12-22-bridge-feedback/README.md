# Choosing key reduction for repeated joins on PostgreSQL 19

Use AUTO on a persistent connection for a report that takes a minimum or maximum from one table reached through many repeated join keys. For instance, many movies can lead to the same actor. In that case each actor's name needs to be tested only once. The [previous opt-in experiment](../2026-12-22-local/README.md#min-and-max-across-a-many-to-many-bridge) showed why the two DISTINCT operations can pay off. The new decision uses searches seen in the application session. It leaves the broader robust transfer option off.

## What changes on each execution

1. The first ordinary SELECT keeps its original plan. The extension counts searches by a serial nested loop's inner index scan on the table supplying the extrema. Searches on unrelated indexes do not trigger reduction.
2. At 65,536 or more searches, the next fresh plan tries the existing two-stage reduction. It deduplicates input keys, joins to the bridge and deduplicates the keys used to reach the output table. All original equalities still have to hold.
3. If the second plan has a comparable leaf counter and saves less than about 20% of searches, subsequent plans go back to the original join. This is a heuristic. A scan without a comparable counter cannot validate the savings. Even a large reduction in lookups can cost more wall time if DISTINCT spills.
4. Decisions expire after eight fresh plans. A session has 32 slots. A collision can evict an earlier decision. Relation cache invalidations, including ANALYZE or index changes, invalidate advice. Different roles, literals, constant custom-plan bindings, work_mem and hash memory budgets use separate keys. The extension keeps hashes and counters only. It never runs an extra copy of the query or invalidates a cached plan to get another observation.

The rule covers local inner joins with at least four regular heap tables, same-type integer join keys, sufficient estimated repetition on two different bridge columns, a selective text equality, and supported MIN or MAX expressions from one large leaf. It accepts explicit INNER JOIN with ON as well as comma joins. It excludes unresolved parameters, row security, outer joins, grouped queries and ordinary COUNT and SUM. Parallel plans supply no samples. The independent opt-in rules for list filters and robust transfer retain their own eligibility checks.

For a literal statement use `EXPLAIN (VEXEC)` on the report in the same connection and inspect `Bridge`. For SQL EXECUTE inspect the plan nodes and `Index Searches` in `EXPLAIN (ANALYZE, TIMING OFF)`. The normal prepared-statement wrapper may omit the detailed Vexec reasons. Set `vexec.enable_bridge_feedback = off` before fresh planning to opt out. See the [module guide](../../../modules/vexec/README.md#repeated-min-and-max-reports-on-local-tables).

## Experiments behind the changes

The baseline was `def80da`. Measured extension code ends at `7368e93`. Each comparison alternated the order of the two arms. Times below are medians of five paired executions in milliseconds except for IMDb, which used three pairs. The final job and prefix checks are below. Run `python3 check.py` to recalculate the figures using [the sample archive](measurements.zip).

| Change | Observation before the change | Result after the change |
|---|---|---|
| `b605ed5` sample the output table | Repeated report issued 80,000 searches | 4,000 searches. The rare value retained its 20 searches. |
| `303ea7c` decline a locally unique key set | At 80,000 distinct keys the first implementation took 56.15 ms against 47.22 ms | After the trial the original path took 44.48 ms against 45.79 ms. |
| `3eb27d9` accept explicit inner joins | The explicit form still issued 80,000 searches. The candidate took 36.01 ms against 36.89 ms. | 4,000 searches and 18.29 ms against 36.08 ms. An explicit version of JOB 17a fell from 3,505 to 965 ms. |
| `6ff5fb9` separate bound text values | The hot custom plan still issued 80,000 searches. | In the final build the hot value took 21.19 ms against 40.28 ms. The rare value took 0.154 ms against 0.153 ms. A generic plan still issued 80,000 searches. |
| `7368e93` require enough savings | With 5%, 10% or 15% duplicates the reduced plan lost all 15 pairs. | The original path returned for all three. At 50% duplicates the reduced plan took 37.65 ms against 49.39 ms. |

The independent test correction `786c6b0` changes one expected API version. The baseline and candidate both reported 23. The fixture expected 22 after the [year projection](../../../include/vexec_source.h) changed the API minor. Both original diffs are archived. No implementation or upstream expected file changed in that commit.

### What the trial costs

The synthetic fixture joins labels, tags, edges and users. A hot label reaches 80,000 edges. The table as a whole has repeated references even when this particular label reaches mostly unique users. With the same query and 64 MB work_mem, these are the execution medians after the trial. Each cell gives baseline / candidate milliseconds from an independent paired run.

| Distinct keys | Before the 20% rule | Final rule |
|---:|---:|---:|
| 80,000 | 49.17 / 46.55 | 46.01 / 45.85 |
| 76,000 | 48.43 / 55.19 | 46.09 / 46.10 |
| 72,000 | 48.29 / 53.79 | 46.79 / 45.80 |
| 68,000 | 47.51 / 50.70 | 48.93 / 47.84 |
| 64,000 | 53.00 / 49.36 | 51.26 / 48.57 |
| 60,000 | 50.96 / 50.00 | 51.68 / 46.28 |
| 52,000 | 55.34 / 48.51 | 51.99 / 43.49 |
| 40,000 | 51.07 / 37.88 | 49.39 / 37.65 |

The threshold reflects this machine and fixture. A separate test timed eleven plain SELECT calls per session including planning and client round trips, with no intervening EXPLAIN. Each backend ran on CPU 12. A preceding OFF execution warmed the data and checked the answer. Medians of five sequences follow. Column totals use the median of the entire sequence.

| Case | First | Trial | Calls 3–9 combined | Expiry at 10 | Trial at 11 | Total |
|---|---:|---:|---:|---:|---:|---:|
| 4,000 keys | 37.4 / 35.7 | 37.3 / 20.2 | 260.3 / 135.0 | 35.8 / 36.3 | 37.2 / 18.8 | 408.0 / 249.0 |
| 76,000 keys | 47.2 / 46.0 | 45.7 / 52.6 | 320.1 / 319.8 | 44.7 / 45.4 | 46.0 / 51.4 | 503.0 / 516.5 |

The second case still paid for two losing trials over eleven calls, adding 2.68% overall. For mostly unique keys, short sessions or reports sensitive to individual latency spikes, compare with the option disabled. No wall-clock guarantee follows from search counts.

## IMDb reports

The two installations ran on clones of one loaded database. For the six JOB 17 statements the original plan ran first. Each subsequent timed pair used the same AUTO configuration on both sides. Every one of the 18 pairs improved. Summing the six execution medians gives 21.872 s before and 11.542 s after, down 47.23%. No whole-JOB speedup is inferred from this subset.

| Query | Baseline ms | Candidate ms | Change | Baseline name searches | Candidate name searches |
|---|---:|---:|---:|---:|---:|
| 17a | 4,243.84 | 1,215.94 | −71.3% | 2,832,555 | 322,169 |
| 17b | 3,196.20 | 2,265.98 | −29.1% | 1,038,393 | 428,349 |
| 17c | 3,161.59 | 2,319.84 | −26.6% | 1,038,393 | 428,349 |
| 17d | 3,171.91 | 2,309.76 | −27.2% | 1,038,393 | 428,349 |
| 17e | 4,198.18 | 1,177.07 | −72.0% | 2,832,555 | 322,169 |
| 17f | 3,899.84 | 2,253.31 | −42.2% | 1,038,393 | 428,349 |

An independent pilot with the first implementation saved 44.84% over this family and won 17 of 18 pairs. In one 17c execution it observed the original plan again. The pilot ran on a different CPU allocation and is excluded from the final figures. See [method and reproduction instructions](method.md) for the placement and driver details.

All 113 JOB statements matched the archived PostgreSQL OFF answers in both builds. The first plan signatures matched for every statement. Only 17a–f produced the new diagnostic. The driver checked those answers again on the next execution.

### Changing the indexed prefix

Adding an index on name(name) to both databases gave the planner a way to start at the output table. These variants of 17a differ only in the pattern. All five matched OFF. The narrow cases issued zero searches on name_pkey and retained the same signature. Their times still increased in the first three pairs, so the follow-up pinned both backends to CPU 12 and exchanged the two libraries between clusters.

| Prefix | Original ms | New ms | Original name_pkey searches | New name_pkey searches |
|---|---:|---:|---:|---:|
| Bachmann, A% | 667.33 | 685.18 | 0 | 0 |
| Bachmann% | 693.70 | 728.36 | 0 | 0 |
| Bach% | 697.98 | 725.56 | 0 | 0 |
| Ba% | 3,094.71 | 1,135.31 | 1,038,393 | 322,169 |
| B% | 3,859.32 | 1,161.14 | 2,832,555 | 322,169 |

Over ten additional pairs per narrow prefix, the medians changed from 641.17 to 622.21 ms for `Bachmann, A%`, 611.11 to 617.04 ms for `Bachmann%` and 645.09 to 644.21 ms for `Bach%`. The plans still made zero primary-key searches. Within-pair changes had medians of +0.13%, +2.35% and +4.99%, respectively. Placement and timing variation matter even on the same plan.

## Regression checks

All 61 extension cases and all 12 local Parquet cases passed on the final build. A separate replacement test checked fresh, cached and replaced files. Column grants, a revoked grant, switching roles and a row-security policy were tested in a rolled-back transaction. The row-security case returned only the allowed name and had no bridge decision.

Across two rounds of paired upstream tests, all 243 PostgreSQL outputs and all 137 captured PostGIS core outputs matched between builds, including plans. PostGIS ran 139 checks including uninstall. Against upstream expectations both builds still had 0, 31 and 86 PostgreSQL differences and 0, 3 and 9 PostGIS differences in OFF, AUTO and FORCE, respectively. These unchanged failures are distinct from a baseline comparison.

Each row below includes the initial three pairs and five more starting with the opposite binary. Warmups are excluded. The first two changes compare separate rounds. The last two columns compare the pooled medians and the median within-pair change. Positive means slower.

| Suite and mode | First 3 | Next 5 | Baseline | Candidate | Change | Paired |
|---|---:|---:|---:|---:|---:|---:|
| PostgreSQL OFF, s | +1.76% | +0.01% | 4.914 | 4.925 | +0.22% | +0.74% |
| PostgreSQL AUTO, s | +1.20% | −0.07% | 4.887 | 4.900 | +0.25% | +0.64% |
| PostgreSQL FORCE, s | +0.06% | +0.47% | 5.113 | 5.133 | +0.40% | +0.23% |
| PostGIS OFF, active ms | +0.25% | +0.85% | 7,323.9 | 7,407.4 | +1.14% | +0.71% |
| PostGIS AUTO, active ms | +0.15% | +0.12% | 6,973.5 | 6,987.7 | +0.20% | +0.07% |
| PostGIS FORCE, active ms | +1.78% | −0.07% | 6,855.7 | 6,859.3 | +0.05% | +0.17% |

The largest increase was PostGIS OFF. Five more pairs in isolation with the installations exchanged gave 7,192.11 vs 7,192.49 ms (+0.01%). Across all 13 OFF pairs the medians were 7,223.36 vs 7,229.36 ms (+0.08%) and the median paired change was +0.40%.

### ClickBench 10M

All 43 answers and plan signatures matched in AUTO and FORCE. The full-pass measurements cover seven pairs per placement. The sum of per-query medians uses a separate three pairs per query. Which statistic is used matters when interpreting small changes.

| Metric | Baseline ms | Candidate ms | Change | Median paired change | Candidate wins |
|---|---:|---:|---:|---:|---:|
| Sum of query medians, AUTO | 1,977.82 | 1,958.52 | −0.98% | — | — |
| Sum of query medians, FORCE | 1,971.03 | 1,969.31 | −0.09% | — | — |
| Full pass, AUTO | 2,040.50 | 2,048.48 | +0.39% | +1.25% | 6/14 |
| Full pass, FORCE | 2,032.05 | 2,053.91 | +1.08% | +0.07% | 7/14 |

The approximate 95% sign intervals for the median paired change were [−3.88%, +2.48%] for AUTO and [−1.11%, +2.94%] for FORCE. The comparisons cannot rule out a small regression. No ClickBench query is eligible for the new local join rewrite.

Six statements had an initial median increase of at least 5 ms. Over 22 additional pairs per statement, the changes in median time were +0.25% for AUTO Q13, −0.12% for Q29 and +1.03% for Q40. In FORCE the changes were +4.43% for Q11, −2.54% for Q13 and −1.33% for Q34. Q11 warranted a longer check.

In 101 further Q11 pairs on each placement, the change in median time was −0.04% on the exchanged directories and +2.50% on the original placement. The combined medians were 19.71 and 19.96 ms (+1.27%). The candidate won 99 of 202 pairs with a median paired change of +0.26% and an approximate sign interval of [−3.35%, +6.32%]. The large initial increase did not persist. The checked plan signatures stayed the same.
