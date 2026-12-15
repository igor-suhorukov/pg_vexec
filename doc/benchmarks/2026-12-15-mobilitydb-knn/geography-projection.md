# Reuse geography trajectories across nearest-neighbor probes

The algorithm catalog's MobilityDB entry for `nearest_approach_distance` identifies the static-geography projection, and QuestDB's `memo` entry describes reusing a derived value across later probes. The MobilityDB regression fixture supplies 10,100 3D temporal points. For each of 30 geography probes, the benchmark finds the five smallest `tgeogpoint |=| geography` distances. Explicitly materializing trajectories in the initial SQL screen made the exact query about 41% faster.

The executor change keeps MobilityDB's trajectory projection for each repeated temporal point and computes each distance using MobilityDB's own geography kernel. The shared-expression setting controls the optimization. The wrappers handle correlated scalar subqueries and eligible native nested loops. The original operator handles the first evaluation, incompatible SRIDs or dimensions, and inputs for which the executor cannot use the public MobilityDB functions.

| Query | `work_mem` | Before median | With projection cache | Median paired change |
|---|---:|---:|---:|---:|
| Scalar, `auto` | 4 MB | 3,200.18 ms | 3,174.72 ms | −0.91% |
| Scalar, `auto` | 32 MB | 3,202.55 ms | 2,020.32 ms | −37.28% |
| Scalar, `force` | 4 MB | 3,198.83 ms | 3,177.85 ms | −0.99% |
| Reverse-operand lateral join, `auto` | 4 MB | 3,199.59 ms | 3,172.12 ms | −0.81% |

Each row covers five timed pairs after two warmup pairs. Both servers used the same pinned CPU. Execution order alternated within each pair. JIT and parallel gather were disabled. All 30 arrays matched at full float precision in every case. At 32 MB, `EXPLAIN ANALYZE` reported 282,800 reuses.

The baseline was pg_vexec `54c21e4` on PostgreSQL `REL_19_STABLE` at `29552d60514c85a069245110f3754f21ea8be32e`, PostGIS 3.7.0, and MobilityDB at `1fa34b3f24a0d6d52810a436426196e7b9b49dfb`. Run the scalar experiment against the upstream `tbl_tgeogpoint3d_big` and `tbl_geog_point3d` fixtures.

```sql
SELECT q.k,
       (SELECT array_agg(p.d ORDER BY p.d)
        FROM (SELECT t.temp |=| q.g AS d
              FROM tbl_tgeogpoint3d_big t
              ORDER BY 1 LIMIT 5) p)
FROM tbl_geog_point3d q
WHERE q.k <= 30
ORDER BY q.k;
```

[Raw paired timings](projection-times.csv) · [Compatibility checks](geography-cache-edges.sql)
