# Indexed ranking and spatial pair counts

| Single-node query | Baseline median | Candidate median | Measured pairs |
|---|---:|---:|---:|
| SpatialBench Q7, six million rows in the route snapshot | 471.818 ms | 0.064 ms | 11 |
| Jackpine area disjoint count, 6,251 Texas area landmarks | 6,060.077 ms | 62.004 ms | 9 |
| SpatialBench Q8, count matches in a lateral join | 302.055 ms | 308.787 ms | 11 |
| SpatialBench Q9, materialize each exact overlay result | 151.443 ms | 152.276 ms | 11 |

These are server execution times from alternating warm pairs after two warmups. Both arms used `vexec.mode=auto`, `work_mem=128MB`, JIT off and zero parallel gather workers. The Q8 and Q9 candidates returned identical results. Their measured times favor keeping the existing queries.

## SpatialBench Q7

Add the [B-tree on the detour ranking](q7-detour-index.sql) to the [route snapshot](q7-materialized.sql) when it serves repeated reads. The B-tree matches the ratio, null ordering and both tie breakers. PostgreSQL used to scan six million rows with VecScan and run a top-N sort. The indexed plan reads the first 100 index entries and preserves the ordered result. The fixture also checked zero distances, nulls, NaN and ties at the limit.

The index took 2.54 s to build and occupies 232 MiB. An ordinary snapshot refresh took 4.12 s without the index and 7.64 s with it in two alternating trials per arm. The measured refresh overhead is equivalent to about eight Q7 reads. This option assumes the route snapshot already exists and is refreshed with the source data.

## Jackpine area disjoint count

Use the [indexed complement query](jackpine-disjoint-count.sql) for valid area geometries in one SRID. The original query counts ordered pairs, including each row paired with itself. Every pair of non-null geometries either intersects or is disjoint. The replacement subtracts the exact intersection count from the square of the non-null row count. This also preserves the contribution of empty geometries and duplicate rows.

On the Texas area-landmark fixture, 6,981 of 39,075,001 ordered pairs intersected, leaving the same 39,068,020 disjoint pairs in both arms. The plan performs a GiST lookup for each landmark and uses VecAgg to count the exact matches. The GiST index took 16 ms to build and occupies 264 KiB. This rewrite applies to the count in `ReadSpatialAreaDisjointArea`. The fixtures also checked empty and NULL-only tables, duplicate and empty geometries, touching boundaries, and a polygon with a hole. [Jackpine PostgreSQL dialect](https://github.com/debjyoti385/jackpine/blob/3a616c3d82c07a270fd4974197b43bb9c672dbba/src/edu/toronto/cs/jackpine/benchmark/db/SpatialSqlDialectForPostgreSQL.java) · [2025 TIGER/Line area landmarks](https://www2.census.gov/geo/tiger/TIGER2025/AREALM/)

## Regression checks

Both changes are opt-in SQL. The compared arms loaded identical PostgreSQL, pg_vexec and PostGIS binaries from the existing release setup. PostgreSQL `REL_19_STABLE` matched all 243 parallel-schedule output files in `off`, `auto` and `force`. PostGIS 3.7.0 matched all 137 core output files and completed both uninstall checks. Expected-output differences already present in enabled modes were identical between arms. The build passed all 52 pg_vexec installchecks, 12 metamorphic cases and 16 PostGIS pack installchecks.

| Guard | Median paired wall-time change | Reversed repeat |
|---|---:|---:|
| PostgreSQL off | +20.81% | +0.28% |
| PostgreSQL auto | −5.25% | |
| PostgreSQL force | +2.86% | −5.85% |
| PostGIS off | −2.37% | |
| PostGIS auto | −0.05% | |
| PostGIS force | +4.53% | +2.21% |

The first comparison used two measured pairs per mode. The reversed repeat used three and matched the same outputs byte for byte. PostGIS force database active time moved by +3.75% initially and +1.16% in the reversed run.

On ClickBench 10M, all 43 plan signatures matched. The sum of query medians moved from 2,899 to 2,914 ms (+0.52%) in five paired trials with Arrow batches and 16 workers.

## Reproduction

The [measurements archive](indexed-query-measurements.zip) contains the raw pair timings, representative plans, result files, setup SQL, regression manifests and edge checks. Extract the archive and run `python3 summarize.py` to verify the saved comparisons.

Start from the [SpatialBench SF1 and release setup](README.md#reproduction) with the route snapshot created and loaded. Use the existing paired `measure.py` driver with the archive's `cases.json`. For the Q7 baseline, `setup-spatial.sql` creates a copy of the same route snapshot without the ranking index. Run the two setup scripts in their respective databases.

Load the Texas statewide `tl_2025_48_arealm.shp` as `arealm_merge` using `shp2pgsql -D -s 4269`. The SHA-256 of the Census ZIP is `b7f9593d12b119a4969e4a6a8e356990ce733d3636ddcf048a5974ed85b0eed4`.
