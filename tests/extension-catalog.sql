-- A portable snapshot of extension members and the four persistent relations.
-- Directory prefixes differ for an isolated install. Keep the module digest.
BEGIN READ ONLY;
SET LOCAL search_path=public,pg_catalog;
WITH RECURSIVE ext AS (
    SELECT oid,extnamespace FROM pg_extension WHERE extname='laplace'
), members AS (
    SELECT d.classid,d.objid FROM ext e JOIN pg_depend d ON d.refobjid=e.oid
    WHERE d.refclassid='pg_extension'::regclass AND d.deptype='e'
), relations(id) AS (
    SELECT c.oid FROM pg_class c JOIN ext e ON e.extnamespace=c.relnamespace
    WHERE c.relname IN ('entity','physicality','attestation','consensus')
    UNION SELECT i.inhrelid FROM relations r JOIN pg_inherits i ON i.inhparent=r.id
), inventory(kind,identity,definition) AS (
    SELECT 'routine', p.oid::regprocedure::text,
           CASE WHEN p.probin IS NOT NULL AND l.lanname='c'
                THEN replace(pg_get_functiondef(p.oid),p.probin,regexp_replace(p.probin,'^.*/',''))
                ELSE pg_get_functiondef(p.oid) END
    FROM members m JOIN pg_proc p ON m.classid='pg_proc'::regclass AND m.objid=p.oid
    JOIN pg_language l ON l.oid=p.prolang WHERE p.prokind IN ('f','p','w')
    UNION ALL
    SELECT 'index',i.indexrelid::regclass::text,
           concat_ws('|',pg_get_indexdef(i.indexrelid),i.indisvalid,i.indisready,i.indislive,
                     (SELECT string_agg(v,',' ORDER BY v) FROM unnest(c.reloptions) v))
    FROM relations r JOIN pg_index i ON i.indrelid=r.id JOIN pg_class c ON c.oid=i.indexrelid
    UNION ALL
    SELECT 'column', r.id::regclass::text||'.'||a.attname,
           concat_ws('|',a.attnum,format_type(a.atttypid,a.atttypmod),a.attnotnull,a.attidentity,
                     a.attgenerated,pg_get_expr(d.adbin,d.adrelid))
    FROM relations r JOIN pg_attribute a ON a.attrelid=r.id
    LEFT JOIN pg_attrdef d ON d.adrelid=a.attrelid AND d.adnum=a.attnum
    WHERE a.attnum>0 AND NOT a.attisdropped
    UNION ALL
    SELECT 'constraint',r.id::regclass::text||'.'||c.conname,
           concat_ws('|',pg_get_constraintdef(c.oid),c.convalidated)
    FROM relations r JOIN pg_constraint c ON c.conrelid=r.id
    UNION ALL
    SELECT 'partition',r.id::regclass::text,
           concat_ws('|',pg_get_partkeydef(r.id),pg_get_expr(c.relpartbound,r.id))
    FROM relations r JOIN pg_class c ON c.oid=r.id
    UNION ALL
    SELECT 'member',o.type||' '||o.identity,'present'
    FROM members m CROSS JOIN LATERAL pg_identify_object(m.classid,m.objid,0) o
    WHERE m.classid<>'pg_proc'::regclass
)
SELECT kind,identity,encode(sha256(convert_to(definition,'UTF8')),'hex') FROM inventory
ORDER BY kind COLLATE "C",identity COLLATE "C";
ROLLBACK;
