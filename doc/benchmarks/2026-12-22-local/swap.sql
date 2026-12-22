COPY (SELECT ((i%11)::varchar) AS segment FROM range(20000) a(i)) TO 'older.parquet' (FORMAT PARQUET);
COPY (SELECT ((i%7)::varchar) AS segment FROM range(23000) a(i)) TO 'newer.parquet' (FORMAT PARQUET);
