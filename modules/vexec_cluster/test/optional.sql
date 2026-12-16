-- SPDX-License-Identifier: Apache-2.0
-- Use a fresh PostgreSQL database with pgvector available. Pass -v lance=1
-- to include a real lance_tam table on a server configured for Lance.
\set ON_ERROR_STOP on
CREATE EXTENSION vexec;
CREATE EXTENSION vexec_cluster;
CREATE SCHEMA pv;
CREATE EXTENSION vector SCHEMA pv;
CREATE TABLE embeddings(id bigint, v pv.vector(2), h pv.halfvec(2), s pv.sparsevec(2));
INSERT INTO embeddings
SELECT i, a::pv.vector, a::pv.halfvec, a::pv.vector::pv.sparsevec
FROM (SELECT i, ARRAY[(i/5)*100,i%5] a FROM generate_series(0,9) i) t;
SET vexec.mode = force;

CREATE FUNCTION check_column(tab regclass, col name) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    n integer;
BEGIN
    EXECUTE format('SELECT cardinality(vexec_cluster.hdbscan_agg(id,%I,
        vexec_cluster.hdbscan_options(3,2))) FROM %s',col,tab) INTO n;
    IF n IS DISTINCT FROM 10 THEN
        RAISE EXCEPTION 'aggregate mismatch for %.%', tab, col;
    END IF;
    IF (SELECT count(*) FROM vexec_cluster.kmeans(tab,'id',col,2,backend=>'auto')
        WHERE cluster_id = id/5 AND distance = abs(id%5 - 2)) <> 10 THEN
        RAISE EXCEPTION 'K-means mismatch for %.%', tab, col;
    END IF;
    IF (SELECT count(*) FROM vexec_cluster.hdbscan(tab,'id',col,3,2)
        WHERE cluster_id = id/5 AND probability BETWEEN 0.5 AND 1) <> 10 THEN
        RAISE EXCEPTION 'HDBSCAN mismatch for %.%', tab, col;
    END IF;
    IF (SELECT array_agg(medoid_id ORDER BY medoid_id)
        FROM vexec_cluster.hdbscan_medoids(tab,'id',col,3,2))
        IS DISTINCT FROM ARRAY[2,7]::bigint[] THEN
        RAISE EXCEPTION 'medoid mismatch for %.%', tab, col;
    END IF;
END
$$;

SELECT check_column('embeddings', 'v'), check_column('embeddings', 'h'),
       check_column('embeddings', 's');

\if :{?lance}
CREATE EXTENSION lance_tam;
CREATE TABLE lance_embeddings(id bigint NOT NULL, v pv.vector(2), h pv.halfvec(2)) USING lance;
INSERT INTO lance_embeddings SELECT id, v, h FROM embeddings;
SELECT check_column('lance_embeddings','v'), check_column('lance_embeddings','h');
DROP TABLE lance_embeddings;
\endif

CREATE TABLE base AS SELECT id, v::real[] a FROM embeddings;
DROP TABLE embeddings;
DROP EXTENSION vector;
\if :{?lance}
CREATE TABLE lance_arrays(id bigint NOT NULL, a real[]) USING lance;
INSERT INTO lance_arrays SELECT * FROM base;
SELECT check_column('lance_arrays','a');
DROP TABLE lance_arrays;
DROP EXTENSION lance_tam;
\endif
SELECT check_column('base','a');
