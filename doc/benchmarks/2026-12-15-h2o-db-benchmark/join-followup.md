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
general join. The planner considers this path for wide row output over two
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
