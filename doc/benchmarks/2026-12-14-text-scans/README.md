# Text scans, grouping and fixed-width projections on PostgreSQL 19

**The largest measured gain came from matching `LIKE 'g_7'`.** On 150,000 rows, median paired execution time fell 41–43% across two CPUs. This path is automatic for supported constant patterns containing only literals and underscores. The final build was faster in 292 of 302 measured pairs. For workloads with many different text expressions, the heap changes have broader reach. Even `LIKE '%ab%cd%ef%'`, whose matcher did not change, took 12–16% less time.

These comparisons use pg_vexec `b1d825b` as the starting point and `12ba8b7` as the final build. PostgreSQL came from the local `REL_19_STABLE` at `29552d60514c`, with PostGIS 3.7.0. The [reproduction notes](reproduce.md) identify the catalog entries, exact inputs and commands. Run `python3 verify.py` here to check the [archived evidence](measurements.zip).

For a workload with variable-length fields, start with the page reader. It benefits projection, grouping and matching without a query rewrite. If the workload already uses a vector scan for underscore patterns, the matcher gave the largest additional reduction in a single change. For fixed-width data, the four-column case had the biggest measured relative gain among the additional dense copy tests.

## What to optimize

The catalog's projection and grouping entries suggested measuring the cost of locating heap values separately from matching and hashing them. The [preceding study](../2026-12-14-integer-like/) had already changed the cost of several catalog queries. Text grouping, multi-part searches and general LIKE remained among the slowest cases in its general sweep.

A baseline experiment on non-null generated data compared `count(g)` and `count(payload)` with `count(id)`. Counting the first and second variable-length columns took 1.862 and 2.199 ms respectively, compared with 1.067 and 1.072 ms for the fixed column. Reconstructing the group label after grouping by the source integer reduced execution time from 4.783 ms to 1.823 ms. That rewrite depends on how this fixture generates the keys. Expanding `g_7` into an equivalent list of nine strings here did not help (3.711 to 3.775 ms).

### Parent comparisons

Each row compares the same SQL on a commit and its immediate parent, in auto mode with the PostgreSQL layout on CPU 4. The first five comparisons use 21 alternating pairs apiece. The last three use 101. Times are medians in milliseconds. Percentages use the median of individual candidate/parent time ratios, so the two calculations can differ. The stages address overlapping costs and their percentages do not add.

| Commit | Change | Query | Parent | Candidate | Paired time change |
|---|---|---|---:|---:|---:|
| `bf4b142` | Read the first variable-length field directly on a pinned page | `count(g)` | 1.814 | 1.426 | −21.36% |
| `508bcc4` | Locate the next field using the first field's stored size | `count(payload)` | 2.170 | 1.708 | −22.03% |
| `a0a8479` | Copy a fixed field alongside the text value | `g, sum(id), count(*) GROUP BY g` | 4.759 | 4.363 | −8.43% |
| `7ca2ec8` | Match literals and single-character wildcards directly | `count(*) WHERE g LIKE 'g_7'` | 3.252 | 2.222 | −31.53% |
| `1908804` | Build each probe and hash together for a single flat text or bytea key | `g, sum(id), count(*) GROUP BY g` | 4.309 | 3.868 | −9.47% |
| `d229c13` | Bind the widths for a fixed pair containing a four-byte column | `sum(s) FILTER (WHERE k<48)` | 0.439 | 0.383 | −12.39% |
| `56587e7` | Use the dense loop for four through eight fixed fields | `sum(i), sum(b), sum(big), sum(f)` | 0.975 | 0.764 | −21.71% |
| `12ba8b7` | Bind the width for a single field | `sum(i)` | 0.360 | 0.326 | −9.12% |

* The heap reader keeps the general tuple walk for missing attributes, NULLs, and pages that must be copied. The first trial (`firstA`) slowed the fixed-column count by 2.66%. Moving dispatch inside the general projection path kept the cached-column loop separate.
* The matcher consumes one character per underscore in UTF-8 and single-byte encodings with supported deterministic collations. Escapes and mixed percent/underscore patterns keep their existing behavior. `NOT LIKE 'g__'` fell from 3.203 to 2.165 ms against the parent.
* A broader grouping experiment (`groupingA`) helped the PostgreSQL layout but measured +0.24% on Arrow for the grouped sum. Changing detoasting alone (`groupingB`) saved about 0.6% on the same PostgreSQL query. The retained loop keeps the existing detoasting, hash, collision handling and Arrow paths.

### How regression checks changed the implementation

1. After the five text changes, `i2_filter48` was 1.11% and 1.27% slower than baseline on two CPUs over 301 pairs. Other smallint filters lost 1–3%. Three sets of clusters confirmed the effect in another 201 pairs per query and CPU. Passing constant widths through arrays (`widths`) increased the loss. Using separate destinations (`direct`) reduced time for the filtered sum but increased it about 3% for the reverse column order. Supporting both orders (`both`) improved both queries. Missing attributes or NULLs still end the dense run.
2. With that fix, `scan_four` was 1.76% and 1.93% slower than baseline over 301 pairs. The existing dense loop could also handle four through eight columns. In a separate force-mode comparison against its parent, the new path saved 16–19% for four to eight integer sums on both CPUs. One to three sums stayed within 0.6% in that trial.
3. A follow-up on the wider reader measured the single bigint sum 1.59% and 1.38% slower than baseline over 201 pairs. Reusing the constant-width copy for one field reduced the bigint sum from 0.354 ms to 0.336 ms against its parent. Both CPUs then showed gains for all three single-column widths.

## Baseline against the combined changes

The following catalog queries ran in auto mode on 150,000 rows using the PostgreSQL layout. Each cell shows baseline and candidate median execution times in milliseconds and the paired time change. The first five cases used 151 pairs per CPU and the last three used 301. Both builds returned the same answers with the same plan node names.

| Query | CPU 4 | CPU 7 |
|---|---:|---:|
| `like_general` | 3.990 → 2.430 (−40.72%) | 3.741 → 2.178 (−43.04%) |
| `group` | 5.284 → 4.244 (−20.61%) | 5.183 → 4.049 (−21.89%) |
| `like_many` | 4.368 → 3.787 (−16.10%) | 4.771 → 4.435 (−11.84%) |
| `length` | 5.830 → 4.925 (−17.59%) | 5.296 → 4.255 (−13.38%) |
| `lazy` | 2.000 → 2.003 (+1.42%) | 2.001 → 2.017 (−0.20%) |
| `i2_filter48` | 0.462 → 0.407 (−12.25%) | 0.473 → 0.414 (−12.84%) |
| `scan_pair` | 0.446 → 0.390 (−12.83%) | 0.451 → 0.391 (−13.00%) |
| `scan_four` | 1.039 → 0.827 (−20.23%) | 1.048 → 0.828 (−20.90%) |

At one million rows, 31 pairs on CPU 4 showed `g_7` falling from 39.740 to 29.287 ms (−25.91%), grouping from 55.836 to 50.774 ms (−10.24%) and the multi-part search from 50.554 to 44.362 ms (−8.76%). The fixed-width sum control rose from 19.652 to 20.404 ms (+1.63%). Two additional 51-pair runs of the same sum measured −1.17% and −2.28%.

## Regression checks

The 382 general and nine spatial queries matched between builds on both CPUs for results and plan node names. The median change across equally weighted general queries was −4.30% on CPU 4 and −7.12% on CPU 7. The spatial medians were −1.61% and −0.26%. These figures describe the typical query. Workload throughput depends on the mix.

* No spatial query exceeded +1.5% on both CPUs. The four general queries crossing that screening threshold were `series_div8_n1`, `series_mul`, `missing_three` and `sparse_lt`. None still exceeded it on both CPUs after 81 more pairs. Individual losses remain. For example, `sparse_lt` measured +3.58% on CPU 7 and −2.60% on CPU 4.
* An additional filtered sum of text lengths (`WHERE b=7`) was 1.10–3.48% slower over 151 pairs across two CPUs and two layouts. A repeat with the starting order reversed on separate clusters took −0.56% to +0.12% over 301 pairs. The archive includes both runs.
* All 52 pg_vexec regression tests, 12 metamorphic cases and 16 vexec_postgis tests passed. [Wildcard comparisons](edges.sql) checked both projections and selected IDs against native SQL for 743 rows and 306 patterns in UTF-8 and 227 rows and 132 patterns in LATIN1. [Projection checks](projections.sql) covered 30 projections of 5,401 rows each. Both scripts ran on PostgreSQL and Arrow layouts.

### PostgreSQL and PostGIS suites

All 243 PostgreSQL output files and 137 PostGIS core outputs matched the baseline byte for byte within each pair. The PostGIS run also included two uninstall checks, for 139 tests with zero skipped. The off-mode suites passed. Both builds had the same differences from upstream expected output when enabled, with 31 PostgreSQL cases in auto and 86 in force, and 3 PostGIS cases in auto and 9 in force. The PostGIS outputs matched off after normalizing two vector scan names. See the [scope and exclusions](reproduce.md#correctness-and-release-runs).

The table compares elapsed wall time on `b1d825b` and `12ba8b7`. Negative changes are faster. Paired change and interval use paired ratios. These can differ in sign from the ratio of the two separate medians.

| Suite | Mode | Pairs | Baseline s | Candidate s | Paired change | 95% interval |
|---|---|---:|---:|---:|---:|---:|
| REL_19_STABLE | auto | 14 | 5.0869 | 5.1264 | −0.06% | −1.30% to +2.07% |
| REL_19_STABLE | force | 8 | 5.4830 | 5.3885 | −1.50% | −5.73% to +1.01% |
| PostGIS 3.7.0 | auto | 17 | 7.9166 | 7.8952 | −0.13% | −1.28% to +0.28% |
| PostGIS 3.7.0 | force | 17 | 8.1907 | 8.2401 | −0.13% | −0.41% to +0.58% |

PostgreSQL auto measured +0.11% over the first eight pairs and −0.06% for six isolated pairs. PostGIS auto and force measured −0.54% and +0.41% over the first 11 pairs. The isolated repeats measured −0.07% and −0.14% over six pairs. Pooled PostGIS database active time changed by −0.34% in auto and −0.13% in force. The off-mode wall-time controls measured +0.96% for PostgreSQL and +1.48% for PostGIS, with only one measured PostGIS off pair.

The intermediate results matter when selecting commits. With just the first five changes, the 17-pair PostGIS wall-time changes were +0.34% in auto and +0.40% in force. The isolated repeat measured +0.26% and +0.21%. With six changes the 11-pair comparison measured +0.96% and −0.61%. These are separate comparisons with the same starting build, under different loads. The full set has the strongest evidence across the targeted workloads and controls. Small individual losses remain possible, and the intervals assume independent pairs.
