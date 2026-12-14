-- SPDX-License-Identifier: Apache-2.0
-- psql input: extent_relation (regclass), extent_column (geometry column).
-- Use "indexed_geom && :batch_extent" alongside the exact inner join.
-- Generate a scalar subquery so both scans see the same statement snapshot.
-- Only identifiers and the declared SRID are resolved here. No data is read.
\unset batch_extent
SELECT format('(SELECT ST_SetSRID(ST_Extent(%I)::geometry, %s) FROM %I.%I)',
              a.attname, postgis_typmod_srid(a.atttypmod), n.nspname, c.relname)
       AS batch_extent
FROM pg_catalog.pg_attribute a
JOIN pg_catalog.pg_class c ON c.oid = a.attrelid
JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace
WHERE a.attrelid = :'extent_relation'::regclass
  AND a.attname = :'extent_column' AND a.attnum > 0 AND NOT a.attisdropped
  AND a.atttypid = 'geometry'::regtype AND a.atttypmod >= 0
  AND postgis_typmod_srid(a.atttypmod) > 0
\gset
