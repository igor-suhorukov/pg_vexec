COPY (SELECT
  CASE WHEN i%25=0 THEN 'kind-'||((i//25)%64)::varchar ELSE '' END AS category,
  CASE WHEN i%25<>0 THEN '' WHEN i%2500=0 THEN 'kind-'||((i//2500)%64)::varchar ELSE 'dominant' END AS skewed,
  CASE WHEN i%25=0 THEN 'kind-'||((i//25)%7)::varchar ELSE '' END AS narrow,
  i::bigint AS uid, (i//100)::bigint AS member, ((i//25)%384)::bigint AS repeated
 FROM range(2000000) a(i)) TO 'members.parquet' (FORMAT PARQUET, COMPRESSION ZSTD, ROW_GROUP_SIZE 122880);
SELECT path_in_schema, max(stats_distinct_count) FROM parquet_metadata('members.parquet') GROUP BY 1;
