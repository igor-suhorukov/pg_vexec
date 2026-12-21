The unmodified Spark Iceberg v2 table in `test_types/` comes from
[pg_lake at bf8788b](https://github.com/Snowflake-Labs/pg_lake/tree/bf8788b6e6989485249c7d6ddd1c2cda736f55f3/test_common/sample/data/iceberg/test_types)
under the [Apache 2.0 license](LICENSE). Its original DDL and sample row
are in `pg_lake_table/tests/pytests/test_iceberg_read_only.py`. The tests
upload it under its original keys to the local Moto instance. The Avro
schemas also drive the generated local snapshot tests.
