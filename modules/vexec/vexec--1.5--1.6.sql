-- SPDX-License-Identifier: Apache-2.0
-- SPDX-FileCopyrightText: 2026 Igor Suhorukov (pg_vexec)
-- Maintain one integer grouping and nullable integer measure per local
-- heap. Both tables belong to the writer. No privilege elevation.
CREATE FUNCTION maintain_rollup() RETURNS trigger
LANGUAGE plpgsql SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    target text := format('%I.%I', TG_TABLE_SCHEMA, TG_ARGV[0]);
    delta text;
BEGIN
    IF TG_LEVEL <> 'STATEMENT' OR TG_WHEN <> 'AFTER' OR TG_NARGS <> 4 OR
       NOT EXISTS (SELECT FROM pg_class s, pg_class t
                   WHERE s.oid = TG_RELID AND t.oid = target::regclass AND t.oid = TG_ARGV[3]::oid
                     AND s.relowner = current_user::regrole AND t.relowner = s.relowner
                     AND t.relkind = 'r' AND s.oid <> t.oid AND NOT s.relrowsecurity
                     AND NOT t.relrowsecurity AND NOT s.relispartition) THEN
        RAISE EXCEPTION 'rollup maintenance requires the original summary and the owner of both tables';
    END IF;
    IF TG_OP = 'TRUNCATE' THEN
        EXECUTE format('TRUNCATE ONLY %s', target);
        RETURN NULL;
    END IF;

    -- Fold old and new transition rows together before locking any keys.
    -- One upsert per affected key, in a consistent lock order.
    IF TG_OP <> 'DELETE' THEN
        delta := format('SELECT %I AS k, %I AS v, 1 AS sign FROM vexec_new',
                        TG_ARGV[1], TG_ARGV[2]);
    END IF;
    IF TG_OP <> 'INSERT' THEN
        delta := concat_ws(' UNION ALL ', delta,
                    format('SELECT %I AS k, %I AS v, -1 AS sign FROM vexec_old',
                           TG_ARGV[1], TG_ARGV[2]));
    END IF;
    EXECUTE format($sql$
        INSERT INTO %s AS a (key, rows, nonnull, total)
        SELECT k, sum(sign), coalesce(sum(sign) FILTER (WHERE v IS NOT NULL), 0),
               sum(sign::bigint * v)::bigint
        FROM (%s) d GROUP BY k ORDER BY k
        ON CONFLICT (key) DO UPDATE
        SET rows = a.rows + excluded.rows,
            nonnull = a.nonnull + excluded.nonnull,
            total = CASE WHEN a.nonnull + excluded.nonnull > 0
                         THEN coalesce(a.total, 0) + coalesce(excluded.total, 0) END
    $sql$, target, delta);
    IF TG_OP <> 'INSERT' THEN
        EXECUTE format('DELETE FROM ONLY %s a WHERE a.rows=0
                        AND a.key IN (SELECT %I FROM vexec_old)', target, TG_ARGV[1]);
    END IF;
    RETURN NULL;
END
$$;

CREATE FUNCTION create_rollup(source regclass, group_column name, measure name, summary name)
RETURNS regclass LANGUAGE plpgsql STRICT SET search_path = pg_catalog, pg_temp AS $$
DECLARE
    target text;
    event text;
    refs text;
BEGIN
    -- After waiting for writers the initial scan needs a fresh snapshot.
    IF current_setting('transaction_isolation') <> 'read committed' THEN
        RAISE EXCEPTION 'create the rollup in READ COMMITTED';
    END IF;
    EXECUTE format('LOCK TABLE ONLY %s IN SHARE ROW EXCLUSIVE MODE', source);
    SELECT format('%I.%I', n.nspname, summary) INTO target
      FROM pg_class s JOIN pg_namespace n ON n.oid = s.relnamespace
      JOIN pg_attribute k ON k.attrelid = s.oid AND k.attname = group_column
      JOIN pg_attribute v ON v.attrelid = s.oid AND v.attname = measure
      WHERE s.oid = source AND s.relkind = 'r' AND s.relpersistence = 'p'
        AND s.relam = (SELECT oid FROM pg_am WHERE amname='heap')
        AND s.relowner = current_user::regrole AND NOT s.relrowsecurity
        AND NOT EXISTS (SELECT FROM pg_inherits WHERE source IN (inhrelid, inhparent))
        AND k.attnum > 0 AND NOT k.attisdropped AND k.attnotnull AND k.attgenerated = ''
        AND v.attnum > 0 AND NOT v.attisdropped AND v.attgenerated = ''
        AND k.atttypid = 'int4'::regtype AND v.atttypid = 'int4'::regtype;
    IF target IS NULL THEN
        RAISE EXCEPTION 'expected an owned, permanent, standalone heap without RLS, an int NOT NULL key and an int measure';
    END IF;
    EXECUTE format('CREATE TABLE %s (key int PRIMARY KEY, rows bigint NOT NULL,
                    nonnull bigint NOT NULL, total bigint) USING heap', target);
    EXECUTE format('INSERT INTO %s SELECT %I, count(*), count(%I), sum(%I)
                    FROM ONLY %s GROUP BY 1', target, group_column, measure, measure, source);

    FOR event, refs IN VALUES
        ('INSERT', 'REFERENCING NEW TABLE AS vexec_new'),
        ('DELETE', 'REFERENCING OLD TABLE AS vexec_old'),
        ('UPDATE', 'REFERENCING OLD TABLE AS vexec_old NEW TABLE AS vexec_new'),
        ('TRUNCATE', '')
    LOOP
        EXECUTE format('CREATE TRIGGER %I AFTER %s ON %s %s FOR EACH STATEMENT
                        EXECUTE FUNCTION vexec.maintain_rollup(%L,%L,%L,%L)',
                       'vexec_rollup_' || lower(event), event, source, refs,
                       summary, group_column, measure, target::regclass::oid);
    END LOOP;
    RETURN target::regclass;
END
$$;
