# Single-node TPC planning follow-up

The baseline was pg_vexec `048b58f` on assertion-free PostgreSQL 19 `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`. The combined build applies `c8f1b39`, `7590301`, `5983949`, and `fe123b0` to that baseline. Native pg_vexec in `auto` mode ran the original TPC-H and TPC-DS queries on analyzed heap copies of DuckDB 1.5.5 scale factor 1 fixtures. The primary comparisons used 64 MB `work_mem`, JIT off, and a single backend. Target timings include the local psql connection, planning, execution, and result transfer. Both builds alternated on the same physical core after one warmup pair.

| Change | Query | Baseline median | Candidate median | Measured pairs |
| --- | --- | ---: | ---: | ---: |
| Hash a filtered dimension after a large Append | TPC-DS Q54 | 1,269 ms | 799 ms | 9 |
| Avoid repeated full scans of filtered inner inputs | TPC-DS Q54 | 1,290 ms | 877 ms | 7 |
| Both join changes | TPC-DS Q54 | 1,363 ms | 460 ms | 9 |
| Filter producers of shared aggregate CTEs | TPC-DS Q4 | 2,460 ms | 1,759 ms | 7 |
| Filter producers of shared aggregate CTEs | TPC-DS Q11 | 1,301 ms | 645 ms | 7 |
| Keep heap batches for grouped numeric reductions | TPC-H Q1 | 1,001 ms | 913 ms | 11 |

## Eliminate repeated join work

The catalog's native PostgreSQL nested-loop and hash-join entries describe the tradeoff between probing an inner input repeatedly and building it once. On Q54, underestimates made a filtered dimension of 417 items appear suitable for repeated comparisons against only 917 sales. The actual input was 73,828 rows and the loop discarded 30,784,639 pairs. The first planner rule keys on the large Append relation in the probe's relation set, so its preference applies even when the planner moves another dimension into the probe join. The second rule accounts for the cost of a full scan even when its filtered output is moderate. The combined plan scanned the date dimension once where the Append-only candidate scanned it 516 times. [Planner source](../../../modules/vexec/plan/paths.c)

Disabling nested loops for the whole query was a diagnostic. Q54 moved from 1,236 to 349 ms in that experiment. The same setting changed Q23 from 1,818 to 1,799 ms and Q75 from 946 to 964 ms. The committed rules apply to the two expensive shapes observed in Q54.

## Filter shared CTE producers early

The catalog's shared fact and grouped CTE entries describe reducing work before materializing shared inputs. In Q4 and Q11 every reference requires one of two years. A query-local test with the two-year filter moved the median from 2,467 to 1,773 ms for Q4 and from 1,344 to 700 ms for Q11. The planner now adds the union of the required integer keys before each eligible grouped UNION ALL branch. It validates all consumers and confirms that the selected output is a direct grouping key. It also checks producer expressions before discarding any rows. [Planner source](../../../modules/vexec/plan/ctefilter.c)

The edge checks compared duplicate required keys, an absent value, an unrestricted reference, and a disjunctive reference against the baseline. Explicit materialization kept its original plan. A test with a divisor that can be zero still raised SQLSTATE `22012` on both builds.

## Keep the aggregate's input in batches

The catalog's retained-heap-scan and scaled-Numeric entries explain why reducing rows to a handful of groups can justify a batch scan that loses on standalone row-delivery cost. Forcing vector execution in the first Q1 experiment gave a 7.5% improvement. The added path prices the retained scan with the cost of a consumer that has few groups, several scaled numeric reductions, and a simple date restriction. The measured Q1 change swapped a Seq Scan for a Vec Seq Scan below the same Vec HashAggregate. [Planner source](../../../modules/vexec/plan/agg.c)

## Combined validation

Both builds matched all 22 TPC-H and 99 TPC-DS DuckDB answers in a warmup and two measured sweeps. The total time fell by 4.58% and 3.20% on TPC-H and by 8.76% and 6.98% on TPC-DS. Five static plans changed. They were the four target queries and TPC-DS Q25, which moved from 399 to 355 ms in the sweeps.

Seven-pair retests of the three largest apparent slowdowns measured −0.16% for Q61, +2.40% for Q32, and +2.90% for Q75. All three used the same static plans. With the binaries swapped between the servers, the paired changes were −0.73% for Q32 and +0.39% for Q75.

With two local workers allowed, Q4, Q11, and Q54 improved by 32.77%, 36.52%, and 71.84% in five paired runs. TPC-H Q1 used the same parallel plan in both builds and measured +1.00%. All four parallel queries matched DuckDB.

All 243 PostgreSQL parallel-schedule outputs and 137 PostGIS 3.7.0 core outputs matched byte for byte in `off`, `auto`, and `force`. Both builds produced the same upstream expected-output differences. The PostGIS suite also ran two uninstall checks. The candidate passed 52 pg_vexec regression cases, 12 metamorphic cases, and 16 PostGIS integration tests.

| Median paired change | Off | Auto | Force |
| --- | ---: | ---: | ---: |
| PostgreSQL wall time | −5.76% | −0.97% | +7.91% |
| PostgreSQL wall time, reverse-order repeat | | | −1.18% |
| PostGIS wall time | −4.50% | −5.66% | +1.30% |
| PostGIS database active time | −3.31% | −6.47% | +1.07% |
| PostGIS wall time, reverse-order repeat | | | −1.18% |
| PostGIS database active time, reverse-order repeat | | | −0.75% |

The first release comparison used three measured pairs per mode after a warmup pair. The PostgreSQL and PostGIS force follow-ups reversed the starting build and used seven and five measured pairs respectively. The PostgreSQL follow-up ran on a separate CPU set after ClickBench finished.

ClickBench 10M matched all 43 operator signatures in both binary assignments. The sum of execution-time medians moved from 3,283.9 to 3,276.0 ms (−0.24%). After swapping the binaries between servers it moved from 3,872.3 to 3,826.0 ms (−1.20%). Each full run used nine measured pairs. Six small timing increases were checked in 31-pair runs with the binaries swapped and with two baseline binaries. For example, Q37's initial +4.69% paired change became −0.95% and −3.54% in the follow-ups, with a +1.31% same-binary change.

## Reproduction

Run `python3 verify.py` in this directory. The archive contains unrounded timings, TPC and ClickBench plans, release output manifests, driver scripts, the explicit year-filter experiment, and the catalog and fixture checksums. [Measurement archive](measurements.zip)

The TPC driver uses identical analyzed heap copies and the repository's DuckDB fixture generator and answer comparator. The ClickBench driver uses the 10-million-row Parquet fixture, Arrow batches, and 16 requested workers in `force` mode. The release drivers compare both builds in `off`, `auto`, and `force` modes. [TPC fixture generator](../../../test/tpc/tpc.py), [PostgreSQL driver](../2026-12-13-duckdb-in/postgres.py), [PostGIS driver](../2026-12-13-duckdb-comparisons/active.py)
