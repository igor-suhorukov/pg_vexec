-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
CREATE FUNCTION vexec_parquet.hive_paths(location text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'vexec_parquet_hive_paths' LANGUAGE C STRICT VOLATILE;

-- Register leaf directories once. PostgreSQL can subsequently prune by
-- constants or execution parameters without opening the other directories.
CREATE PROCEDURE vexec_parquet.refresh_hive(parent_table regclass, root text, keys name[])
LANGUAGE plpgsql SET search_path = pg_catalog AS $$
DECLARE
  dir text;
  parts text[];
  item text;
  val text;
  prefix text;
  schema_name name;
  node regclass;
  child regclass;
  child_name text;
  key_name name;
  levels int := cardinality(keys);
BEGIN
  root := rtrim(root, '/');
  IF root IS NULL OR root = '' OR root ~ '[?*\[]' OR levels IS NULL OR levels < 1 OR
     array_lower(keys, 1) <> 1 OR levels <> (SELECT count(DISTINCT k) FROM unnest(keys) k)
  THEN RAISE EXCEPTION 'expected a directory and distinct ordered Hive partition keys'; END IF;
  SELECT n.nspname INTO STRICT schema_name FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace
    WHERE c.oid=parent_table;
  EXECUTE format('LOCK TABLE ONLY %s IN SHARE UPDATE EXCLUSIVE MODE', parent_table);
  FOR dir IN SELECT DISTINCT regexp_replace(path, '/[^/]+$', '') FROM vexec_parquet.hive_paths(root) path ORDER BY 1
  LOOP
    IF NOT starts_with(dir, root || '/') THEN RAISE EXCEPTION 'unexpected Hive directory %', dir; END IF;
    parts := string_to_array(substr(dir, length(root)+2), '/');
    IF cardinality(parts) <> levels THEN RAISE EXCEPTION 'unexpected directory depth in %', dir; END IF;
    node := parent_table;
    prefix := root;
    FOR i IN 1..levels LOOP
      item := parts[i];
      key_name := keys[i];
      IF NOT starts_with(item, key_name || '=') THEN RAISE EXCEPTION 'expected % in %', key_name, dir; END IF;
      IF NOT EXISTS (SELECT FROM pg_partitioned_table p JOIN pg_attribute a
           ON a.attrelid=p.partrelid AND a.attnum=p.partattrs[0]
           WHERE p.partrelid=node AND p.partstrat='l' AND p.partnatts=1 AND a.attname=key_name)
      THEN RAISE EXCEPTION '% must be partitioned by LIST (%)', node, key_name; END IF;
      prefix := prefix || '/' || item;
      child_name := 'vpq_' || node::oid || '_' || md5(prefix);
      child := to_regclass(format('%I.%I',schema_name,child_name));
      IF child IS NULL THEN
        val := substr(item,length(key_name)+2);
        IF val = '__HIVE_DEFAULT_PARTITION__' THEN val := NULL;
        ELSIF strpos(val,'%') > 0 THEN
          IF regexp_replace(val,'%[0-9a-fA-F]{2}','','g') LIKE '%\%%' THEN RAISE EXCEPTION 'invalid escape in %', item; END IF;
          SELECT convert_from(decode(string_agg(CASE WHEN left(m[1],1)='%'
            THEN substr(m[1],2) ELSE encode(convert_to(m[1],'UTF8'),'hex') END,'' ORDER BY ord),'hex'),'UTF8')
            INTO val FROM regexp_matches(val,'(%[0-9a-fA-F]{2}|.)','g') WITH ORDINALITY AS t(m,ord);
        END IF;
        EXECUTE format('CREATE TABLE %I.%I PARTITION OF %s FOR VALUES IN (%L) %s',
          schema_name,child_name,node,val,
          CASE WHEN i<levels THEN format('PARTITION BY LIST (%I)',keys[i+1])
               ELSE format('USING vexec_parquet WITH (location=%L,hive_partitioning=true)',prefix) END);
        child := to_regclass(format('%I.%I',schema_name,child_name));
      ELSIF NOT EXISTS (SELECT FROM pg_inherits WHERE inhparent=node AND inhrelid=child)
      THEN RAISE EXCEPTION 'unexpected existing relation %', child; END IF;
      node := child;
    END LOOP;
  END LOOP;
END
$$;
