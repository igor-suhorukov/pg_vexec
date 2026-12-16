# H2O.ai heap JOIN follow-up

The baseline is pg_vexec `a49fb14` on assertion-free PostgreSQL `REL_19_STABLE`
at `29552d60514c85a069245110f3754f21ea8be32e`. All four JOIN CSVs generated
from the pinned [upstream generator](README.md#reproduction) matched the
[recorded SHA-256 hashes](data.sha256). The comparisons used identical
analyzed heap clusters, C collation, GCC 14.2, and logical CPU 8 of a Ryzen 9
9955HX3D. PostgreSQL ran with JIT and parallel query workers disabled, 256 MiB
of `work_mem`, a hash memory multiplier of 2, and 512 MiB of shared buffers.

The original SELECTs run under `EXPLAIN (ANALYZE, BUFFERS, TIMING OFF)`.
Each case warms up each build once and reverses build order every round.
Times are server execution medians. A separate execution materializes each
answer and compares its row count and two order-independent hashes across
all projected columns.

## Small integer build and wide row output

The baseline `auto` used PostgreSQL Hash Join. On J1, forcing a vector join
over two VecScans took 1,006 ms shuffled and 938 ms sorted, versus 710 ms
and 690 ms in `auto`. Forcing the same vector join over row scans took
1,226 ms and 1,206 ms. Those plans materialized joined columns and converted
them back to rows.

The candidate builds the existing integer directory and caches the build
payload in PostgreSQL's slot representation. With a complete dense build
and no duplicate keys, each probe uses a direct lookup and projects from
the heap slot and cached payload. Duplicate or sparse builds can use the
general join. The planner considers this path for row output over two
unfiltered heap scans with one key and a small estimated build.

| Case | Layout | Baseline auto, ms | Candidate auto, ms |
| --- | --- | ---: | ---: |
| J1 | shuffled | 772.81 | 491.51 |
| J1 | sorted | 727.23 | 451.06 |
| J2 | shuffled | 914.48 | 499.17 |
| J2 | sorted | 724.11 | 447.26 |
| J3 | shuffled | 913.25 | 501.12 |
| J3 | sorted | 740.05 | 463.86 |

Seven measured pairs per layout selected the direct slot probe in all six
cases. Median paired reductions ranged from 36.9% to 45.8%. Exact
multiset comparisons covered NULL keys and payloads, probe keys at both
int4 limits, reordered output columns, empty builds, and duplicate and
sparse fallback builds. All six result fingerprints matched `off`, including the full
10-million-row J3 left join.

The regression screen matched all 243 PostgreSQL outputs and 137 PostGIS
3.7.0 core outputs in `off`, `auto`, and `force`. Three measured pairs gave
PostgreSQL wall-time changes of +0.59% in `auto` and −0.67% in `force`, and
PostGIS active-time changes of +0.20% and +0.29%. Across four measured
ClickBench pairs per server assignment, the sum of the 43 query medians
changed by −0.14% and +0.23%, respectively. Both assignments used clones of
the same analyzed 10M-row Parquet table. Plan signatures and the
tie-broken answer checks matched.

[Integer join measurements, checks, and drivers](join-integer-measurements.zip)

## Small text build

J4 uses the same slot output with deterministic text equality. The build
checks uniqueness with a bounded walk through the existing hash directory.
The lookup compares the complete key after a hash hit. With seven measured
pairs, shuffled J4 fell from 965.22 to 708.43 ms (−26.45% paired) and sorted
J4 from 758.47 to 503.12 ms (−34.33% paired). The integer-only build used
PostgreSQL Hash Join in both layouts. Both 8,998,412-row answers matched
`off`. Exact multiset checks also covered empty strings, compressed
text keys, NULLs, left joins, and duplicate-key fallback.

Caching the preceding short text key sped up sorted J4 by 10.72% in five
paired runs and increased shuffled time by 6.71%. The retained lookup
hashes each non-NULL probe key.

[Text join measurements and checks](join-text-measurements.zip)

## Compact variable-width spill records

J5 projects an int4 join key on each side. The variable-width spill tuple
already contains that key in the payload. The candidate stores the
payload and hash, then recovers the normalized key from its payload column
when it reads each partition. In both layouts, temporary writes fell from
184,296 to 159,878 blocks (1,440 to 1,249 MiB). The experiment placing the
hash outside the tuple reached the same write volume with a separate disk
record layout. The retained change uses the existing minimal-tuple
framing.

In the first four measured pairs, the compact format reduced median paired
J5 execution time by 3.68% shuffled and 4.25% sorted in `force`. At 64 KiB
of `work_mem`, exact multiset checks covered multi-level spill with NULLs,
variable and oversized payloads, outer joins, computed keys, mixed
integer widths, and multiple keys.

PostgreSQL Hash Join remains the `auto` plan for both J5 layouts.

On the final build, five paired runs measured −1.48% shuffled and −1.45%
sorted for J5 in `force`. The medians were 7,512.53 → 7,370.95 ms and
6,198.49 → 6,081.47 ms, respectively.

## Combined JOIN matrix

Five measured pairs per case gave the following `auto` medians. The totals
sum the ten query medians.

| Query | Shuffled baseline → final, ms | Sorted baseline → final, ms |
| --- | ---: | ---: |
| J1 | 742.08 → 466.30 | 717.54 → 446.88 |
| J2 | 931.53 → 516.43 | 754.54 → 466.95 |
| J3 | 960.85 → 541.05 | 779.51 → 481.92 |
| J4 | 1,002.19 → 745.17 | 836.90 → 529.96 |
| J5 | 8,078.62 → 7,823.32 | 5,636.99 → 5,687.12 |

The total fell from **20.441 s to 17.705 s (13.38%)**. The eight direct
slot cases improved by 26–45% on median paired execution time.

J5 used the same native plan and wrote 79,919 temporary blocks on both
builds in `auto`. Reversing the server assignments gave paired changes of
+0.23% shuffled and +3.01% sorted. An identical-binary control measured
+4.66% and +1.04%, respectively. All 30 result checks across `off`, `auto`,
and `force` matched.

## Combined regression checks

Five measured pairs of the 243-test PostgreSQL schedule and three pairs of
the PostGIS 3.7.0 core suite compared the final build with `a49fb14`. The
PostGIS suite compared 137 output files and included two uninstall checks.
Both builds produced identical outputs, including the existing differences
from upstream expected files in the enabled modes. The 43 ClickBench
queries used the cloned 10M-row Parquet fixture, Arrow batches, and 16
workers requested. The original query plans and deterministic answers
matched across builds. Each ClickBench mode used four measured pairs per
binary assignment, with the server assignments reversed for the second
series.

| Mode | PostgreSQL wall time | PostGIS active time | ClickBench sum of query medians |
| --- | ---: | ---: | ---: |
| off | −0.03% | +0.17% | |
| auto | +0.29% | +0.00% | +0.37% |
| force | +0.20% | −0.27% | −0.39% |

The combined build also passed 52 pg_vexec regressions, 12 metamorphic
cases, and 16 PostGIS integration tests. Run `python3 verify-final.py .`
after extracting the archive to verify the recorded checks.

[Combined measurements, plans, and regression checks](join-combined-measurements.zip)
