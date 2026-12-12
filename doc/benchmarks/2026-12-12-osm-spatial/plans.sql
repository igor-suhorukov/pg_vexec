SET vexec.mode=auto;
SET max_parallel_workers_per_gather=0;
SET jit=off;
SET work_mem='128MB';
EXPLAIN (ANALYZE,TIMING OFF,COSTS OFF,BUFFERS OFF,SUMMARY OFF) TABLE loader;
EXPLAIN (ANALYZE,TIMING OFF,COSTS OFF,BUFFERS OFF,SUMMARY OFF)
SELECT w.id,h.id FROM unanalysed w JOIN h3_3_bounds_complex h ON ST_Intersects(w.linestring,h.bounds);
SET work_mem='4MB';
EXPLAIN (ANALYZE,TIMING OFF,COSTS OFF,BUFFERS OFF,SUMMARY OFF) TABLE pairs;
SET vexec.mode=off;
SELECT count(*),avg(ST_NPoints(linestring)) FROM preimport_ways_32767;
SELECT count(*),avg(ST_NPoints(bounds)) FROM h3_3_bounds_complex;
SELECT count(*),count(*) FILTER(WHERE ST_Contains(h.bounds,ST_StartPoint(w.linestring)) OR ST_Contains(h.bounds,ST_EndPoint(w.linestring)))
FROM preimport_ways_32767 w JOIN h3_3_bounds_complex h ON ST_Intersects(w.linestring,h.bounds);
