# Integer LIKE and narrow heap scans on PostgreSQL 19

**Use auto mode.** The largest time saving among the catalog's 382 queries came from `lazy`, which filters decimal integers. In a separate 151-pair repeat on 150,000 rows, the final build won all 151 pairs on each of two CPUs. The median execution times fell from **7.212 to 2.036 ms** and **7.532 to 2.150 ms**. The largest gain on an additional workload came from using a unique integer index for a canonical exact literal. Neither requires a SQL change.

```sql
SELECT sum(id) FROM vexec_bench_input WHERE id::text LIKE '%7%';
```

The [catalog evidence and reproduction guide](reproduce.md) explain how to run the comparisons. [Raw data and plans](measurements.zip) accompany the [driver](compare.py) and [verifier](verify.py). Times below are server execution times unless otherwise specified. PostgreSQL was built from `REL_19_STABLE` at `29552d6051` with PostGIS 3.7.0. The comparison runs from pg_vexec `ea9b08d` to `a93b076`.

## What justified each change

The catalog recorded `lazy` as its slowest auto query. Forcing a vector scan had made it slower. On the current baseline a screen on positive IDs replaced the suffix test with a remainder, the substring with digit tests, and the exact comparison with integer equality. Median times over 15 pairs fell from 7.137 to 1.200 ms, 7.583 to 1.610 ms and 5.981 to 0.005 ms respectively. Those SQL alternatives established the opportunity. Every result below uses the same SQL on both builds.

Each row compares a commit with its immediate parent. The two time columns are separate medians. The speedup is the median paired ratio. The first four rows use CPU 4 and the PostgreSQL layout, the fifth CPU 5 and the last two CPU 4.

| Commit | Experiment | Pairs | Parent ms | New ms | Speedup |
|---|---|---:|---:|---:|---:|
| `047469b` | Suffix `id::text LIKE '%7'` | 21 | 7.111 | 1.692 | 4.21× |
| `827af4a` | Substring `id::text LIKE '%7%'` | 21 | 7.591 | 2.457 | 3.11× |
| `d00e1ed` | Unindexed nullable `integer` matching `'-17'` | 21 | 6.531 | 1.633 | 4.00× |
| `6dccc41` | Unique indexed ID matching `'77123'` | 21 | 1.533 | 0.011 | 138.55× |
| `5dfd328` | Sums of two fixed-width columns | 81 | 0.623 | 0.415 | 1.49× |
| `ff19b5f` | Integer minimum and maximum | 151 | 0.553 | 0.471 | 1.16× |
| `a93b076` | Prefix `id::text LIKE '12%'` | 101 | 1.766 | 1.686 | 1.05× |

The index probe is highly selective. Two 301-pair repeats measured 0.012 and 0.007 ms after the change. Including server planning time, the medians fell from 1.766 to 0.039 ms and 1.744 to 0.024 ms. Client latency and timer precision matter at this scale. The ratio applies only to execution of a warm point lookup. At one million rows the final build reduced substring matching from 66.967 to 29.175 ms and suffix matching from 66.588 to 24.341 ms in a separate 17-pair test.

### Scope and experiments that changed the design

* The integer kernel and heap prefilter handle built-in `smallint`, `integer` and `bigint` text output under C-compatible collation. A leading wildcard can absorb a sign. Digits must actually be present for a suffix such as `%07`. Exact and prefix matches respect the printed sign, leading zeroes and overflow. Unsupported patterns retain ordinary evaluation. The first suffix implementation slowed the existing positive prefix by about 5% on both CPUs. Searching sorted upper bounds first removed most of that overhead. With the host otherwise quiet, negative prefixes on `ff19b5f` still cost 1.57% and 1.78% more than baseline. The final change indexes the possible interval by the highest set bit. Each prefix interval starts at least five times the previous interval's upper bound. A factor-of-two bucket can therefore reach at most one. The matcher checks both endpoints. The negative-prefix test went from 1.866 to 1.694 ms against its parent. Tests include both sides of powers of two through bit 62.
* Only a non-negated LIKE predicate with a canonical exact decimal literal can add a native B-tree probe. The key must have a single-column, immediate, nonpartial unique index of the built-in integer family. The planner retains the original filter, checks the new equality function's permissions and leaves row-security queries alone. [Permission tests](permissions.sql) cover both a denied equality and a denied LIKE. [Boundary tests](edges.sql) compare complete matching row IDs for 468 patterns on each layout. The extension tests cover negation, NULLs, both signed limits, generic parameters and ordered errors.
* The four LIKE changes alone repeatedly slowed several two- and three-column scans. Moving the matcher out of line failed to recover them. A dense copy loop improved them but regressed reads of missing attributes in early trials. Sharing the visible offsets with the fallback reduced missing-column times in the chosen trial. The reader copies 2-, 4- or 8-byte fixed-width values at matching stride until a NULL bitmap or missing attribute requires the usual tuple walk. It then hands off the remaining rows. A separate 251-pair check exposed 1–3% losses on single-column queries, prompting the one-column specialization.
* Against the original baseline a 151-pair repeat on `ff19b5f` showed 15% less time for one integer sum, 30% less for two sums and 18% less for three on both CPUs. Across the 382 general queries in the final build the median paired time ratio per query was 0.865 on CPU 4 and 0.843 on CPU 7. Each query has equal weight in these figures. The only change to the list of plan nodes in that sweep was `lazy`, from Seq Scan to VecScan under VecAgg.

## Final regression checks

All 52 pg_vexec installcheck tests, 12 metamorphic cases and 16 vexec_postgis tests passed. The general and spatial sweeps returned identical answers across builds. Of the 382 general and nine spatial queries, nine general queries and one spatial query exceeded +1.5% on both CPUs. None remained above that threshold on both CPUs in the 81-pair repeats. The median across spatial queries was +1.04% on CPU 4 and −0.27% on CPU 7. In an independent series of 81 more pairs, `lazy` again ran faster in every pair on both CPUs.

### PostgreSQL and PostGIS

All 243 PostgreSQL outputs and all 137 PostGIS core outputs matched the baseline byte for byte within every pair. The PostGIS run includes two uninstall checks for 139 tests, with zero skipped. The off-mode suites passed. With vectorization enabled, both builds differed from upstream expected output on 31 PostgreSQL cases in auto and 86 in force, and on 3 PostGIS cases in auto and 9 in force. The PostGIS outputs match off after normalizing two scan names. There were no new differences.

The table compares `ea9b08d` with `a93b076`. Positive changes mean more elapsed time. The last two columns use paired ratios, which can have a different sign from the difference between the two separate medians.

| Suite and mode | Pairs | Baseline median s | Final median s | Paired change | 95% interval |
|---|---:|---:|---:|---:|---:|
| REL_19_STABLE auto | 6 | 5.1625 | 5.1767 | +0.04% | −3.35% to +3.29% |
| REL_19_STABLE force | 6 | 5.3687 | 5.3500 | −0.64% | −1.73% to +2.42% |
| PostGIS 3.7.0 auto | 11 | 8.0899 | 8.0823 | +0.57% | −2.40% to +1.12% |
| PostGIS 3.7.0 force | 11 | 8.0062 | 7.9481 | +0.42% | −1.16% to +3.89% |

PostGIS database active time changed by +0.86% in auto and +0.10% in force. The off-mode wall-time controls were +1.00% for PostgreSQL and −0.75% for PostGIS, with only one measured PostGIS off pair. The intervals use a two-sided sign test for the median under independent pairs. Shared host load and small samples limit precision. The enabled-mode results show no clear suite-level slowdown and cannot rule out a small one.

### Intermediate results

On `ff19b5f` the spatial median time changes across nine queries were +0.84% and +0.13%. No spatial query exceeded +1.5% on both CPUs in that sweep. A longer 91-pair repeat measured +1.38% and +0.19% for area plus vertex count.

Nine of 382 general queries triggered follow-up. Two text patterns were still over 1.5% slower on both CPUs after 81 additional pairs. In another 151 pairs `parts_nohit` measured −2.66% and +1.79%, and `parts_long` measured −2.40% and +1.55%. An 11-pair million-row sum initially measured +9.96%. Two 31-pair repeats gave −5.87% and −6.46%. The archive retains these mixed results.
