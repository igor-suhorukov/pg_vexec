SET threads=6;
SET memory_limit='5GB';
CREATE VIEW hits AS SELECT file_row_number AS pos,SearchPhrase,UserID FROM read_parquet('../spatialbench-followup/hits_10m.parquet',binary_as_string=true,file_row_number=true);
COPY (SELECT pid,UserID FROM hits JOIN (SELECT row_number() OVER (ORDER BY SearchPhrase)::int pid, SearchPhrase FROM (SELECT DISTINCT SearchPhrase FROM hits)) p USING(SearchPhrase) ORDER BY pos) TO 'pairs.parquet' (FORMAT PARQUET, COMPRESSION ZSTD, ROW_GROUP_SIZE 122880);
COPY (SELECT (CASE WHEN i%53=0 THEN NULL ELSE (i%19000-10000)::int END) k, (CASE WHEN i%23=0 OR i%19000=34 THEN NULL ELSE (i%73-30)::bigint END) v, (i%7)::int lo FROM range(1000000) a(i)) TO 'other.parquet' (FORMAT PARQUET, COMPRESSION ZSTD, ROW_GROUP_SIZE 122880);
select path_in_schema,max(stats_distinct_count) from parquet_metadata('pairs.parquet') group by 1;
select path_in_schema,max(stats_distinct_count) from parquet_metadata('other.parquet') group by 1;
