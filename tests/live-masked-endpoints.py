#!/usr/bin/env python3
"""Verify the largest masked opposite-endpoint request in a captured SQL trace.

Run against the same populated substrate before and after deployment. Supply
the reference paired row count and digest separately from the input trace.
Use normal libpq connection settings (PGHOST, PGUSER, PGPORT and PGPASSFILE).
No SQL, function name or database credentials are read from the trace.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess

TYPES = ('blake3[]', 'bigint', 'smallint[]', 'blake3[]', 'smallint', 'blake3[]',
         'bigint', 'blake3[]', 'blake3[]', 'smallint', 'smallint', 'smallint[]')


def operand(field, number, sql_type):
    """Accept only typed scalars or flat arrays in the PostgreSQL log format."""
    prefix = f'${number} = '
    if not field.startswith(prefix):
        raise ValueError(f'Out-of-order operand at position {number}')
    value = field[len(prefix):]
    if value == 'NULL':
        return None
    if len(value) < 2 or value[0] != "'" or value[-1] != "'":
        raise ValueError(f'Invalid quoting at position {number}')
    value = value[1:-1]
    if sql_type.endswith('[]'):
        if not value.startswith('{') or not value.endswith('}'):
            raise ValueError(f'Expected {sql_type} at position {number}')
        items = value[1:-1].split(',') if value != '{}' else []
    else:
        items = [value]
    for item in items:
        if sql_type == 'blake3[]':
            valid = re.fullmatch('[0-9A-Fa-f]{32}', item)
        else:
            limit = 2 ** (63 if sql_type == 'bigint' else 15)
            valid = re.fullmatch('-?[0-9]+', item) and -limit <= int(item) < limit
        if not valid:
            raise ValueError(f'Invalid {sql_type} at position {number}')
    return value


def read_arguments(source):
    trace = json.loads(source.read_text(encoding='utf-8-sig'))
    if not isinstance(trace, list) or not trace:
        raise ValueError('The trace must contain captured parameter lists')
    fields = max((row['args'] for row in trace), key=len).split(', ')
    values = [operand(field, i, sql_type)
              for i, (field, sql_type) in enumerate(zip(fields, TYPES, strict=True), 1)]
    if (values[0] in (None, '{}') or values[7] in (None, '{}') or values[2] in (None, '{}')
            or values[1] is not None or values[4] != '2' or any(v is not None for v in values[8:])):
        raise ValueError('Expected uncapped, masked last-endpoint lookup with both sets and no trailing filters')
    return values


def lineage_check(paired):
    """Recompute both standings for a direct witness lineage consolidation.

    The old digest still covers the current packed rows in their actual order.
    Require complete testimony and no rivalry slots, since laplace_series
    alone cannot reconstruct a coupled rivalry posterior.
    """
    return f"""
SELECT array_agg(DISTINCT entity) claims FROM {paired} \\gset
WITH w AS MATERIALIZED (SELECT witness,lineage,trust FROM laplace_witnesses_named()),
terms AS (
  SELECT a.claim,coalesce(a.trust,w.trust)::float8 trust,a.games::bigint games,
         a.score::float8/a.games score,coalesce(a.lineage,w.lineage,a.witness) root,
         coalesce(a.lineage,nullif(w.lineage,:'new_root'::blake3),a.witness) old_root
  FROM attestation a LEFT JOIN w ON w.witness=a.witness
  WHERE a.claim=ANY(:'claims'::blake3[]) AND a.games>0 AND a.claim<>a.witness
), inputs AS (
  SELECT claim,array_agg(root) roots,array_agg(old_root) prev,array_agg(games) games,
         array_agg(score) scores,array_agg(trust) trusts,
         count(DISTINCT old_root) FILTER(WHERE root=:'new_root'::blake3) sources
  FROM terms GROUP BY claim
), folds AS MATERIALIZED (
  SELECT claim,sources,laplace_series(roots,games,scores,trusts) cur,
         laplace_series(prev,games,scores,trusts) prior FROM inputs
), actual AS MATERIALIZED (SELECT * FROM {paired} WITH ORDINALITY),
audit AS MATERIALIZED (
  SELECT a.*,f.* FROM actual a JOIN folds f ON f.claim=a.entity
), old_order AS MATERIALIZED (
  SELECT i,entity,path,(prior).rating,(prior).deviation,(prior).volatility,(prior).matches,
         tier,mask,ordinality FROM audit
), previous AS (
  SELECT i,entity,path,rating,deviation,volatility,matches,tier,mask FROM old_order
)
SELECT json_build_object(
  'checked',count(*),'shared',count(*) FILTER (WHERE sources>1),
  'rivals',(SELECT count(*) FROM laplace_rivalry_slots(:'claims'::blake3[]) WHERE slot_key IS NOT NULL),
  'drift',count(*) FILTER (WHERE (rating,deviation,volatility,matches) IS DISTINCT FROM
      ((cur).rating,(cur).deviation,(cur).volatility,(cur).matches)),
  'changed',count(*) FILTER (WHERE cur IS DISTINCT FROM prior),
  'unexplained',count(*) FILTER (WHERE sources<=1 AND cur IS DISTINCT FROM prior),
  'prior_digest',(SELECT md5(string_agg(row_to_json(t)::text,'|' ORDER BY row_to_json(t)::text COLLATE "C"))
                    FROM previous t),
  'prior_ordered',(SELECT md5(string_agg(row_to_json(t)::text,'|' ORDER BY ordinality)) FROM old_order t))
FROM audit;
"""


def sql(values, check_lineage=False):
    # psql's quoted variable form adds the SQL literal delimiters. Keeping the
    # arrays on stdin avoids host argument-length limits on large traces.
    bind = []
    args = []
    for i, (value, sql_type) in enumerate(zip(values, TYPES, strict=True), 1):
        if value is None:
            args.append('NULL::' + sql_type)
        else:
            bind.append(f"\\set arg{i} '{value}'")
            args.append(f":'arg{i}'::{sql_type}")

    def call(opposite, omitted=False):
        supplied = args[:7] if omitted else [*args[:7], opposite, *args[8:]]
        return 'public.laplace_claims_each(' + ','.join(supplied) + ')'

    projection = ('i,entity,ST_AsEWKB(path) AS ewkb,float8send(rating) AS r,'
                  'float8send(deviation) AS d,float8send(volatility) AS v,matches')
    full = projection + ',tier,mask::text'
    paired = call(args[7])
    primary = call('NULL::blake3[]')
    empty = call("'{}'::blake3[]")
    omitted = call(None, omitted=True)
    return '\n'.join(bind) + f"""
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SET LOCAL search_path=pg_catalog,public;
SELECT current_database(),inet_server_addr(),current_setting('server_version'),extversion,
       pg_database_size(current_database()) FROM pg_extension WHERE extname='laplace';
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF, TIMING OFF) SELECT * FROM {paired};
SELECT * FROM laplace_scan_counters(false);
{lineage_check(paired) if check_lineage else ''}
WITH unpaired AS MATERIALIZED (SELECT * FROM {primary}),
     actual AS MATERIALIZED (SELECT * FROM {paired}),
     expected AS (SELECT {full} FROM unpaired t WHERE (laplace_parts(t.path))[1]=ANY({args[7]})),
     qualified AS (SELECT {full} FROM actual),
     differences AS ((TABLE expected EXCEPT ALL TABLE qualified)
                     UNION ALL (TABLE qualified EXCEPT ALL TABLE expected)),
     unconstrained AS (SELECT {projection} FROM unpaired),
     omitted AS (SELECT {projection} FROM {omitted}),
     missing_differences AS ((TABLE omitted EXCEPT ALL TABLE unconstrained)
                             UNION ALL (TABLE unconstrained EXCEPT ALL TABLE omitted))
SELECT json_build_object(
  'origins',cardinality({args[0]}),'opposite',cardinality({args[7]}),
  'primary',(SELECT count(*) FROM unpaired),'paired',(SELECT count(*) FROM actual),
  'reference',(SELECT count(*) FROM expected),'differences',(SELECT count(*) FROM differences),
  'empty',(SELECT count(*) FROM {empty}),'omitted_differences',(SELECT count(*) FROM missing_differences),
  'digest',(SELECT md5(string_agg(row_to_json(t)::text,'|' ORDER BY row_to_json(t)::text COLLATE "C")) FROM actual t),
  'ordered',(SELECT md5(string_agg(row_to_json(t)::text,'|' ORDER BY ordinality))
             FROM {paired} WITH ORDINALITY t));
ROLLBACK;
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('calls', type=Path)
    parser.add_argument('--database', required=True)
    parser.add_argument('--psql', default='psql')
    parser.add_argument('--rows', type=int, required=True)
    parser.add_argument('--digest', required=True)
    parser.add_argument('--ordered', help='Ordered digest from the pre-deployment invocation')
    parser.add_argument('--lineage-transition', nargs=3, metavar=('ROOT', 'PRIOR_DIGEST', 'PRIOR_ORDERED'),
                        help='Additionally prove the pre-refold digests from the same testimony')
    args = parser.parse_args()
    if args.rows < 1 or not re.fullmatch('[0-9a-f]{32}', args.digest):
        parser.error('Supply the positive paired row count and original digest')
    options = [args.psql, '-XwAtq', '-v', 'ON_ERROR_STOP=1', '-d', args.database]
    if args.lineage_transition:
        if not all(re.fullmatch('[0-9a-f]{32}', s) for s in args.lineage_transition):
            parser.error('Expected a root ID and two hexadecimal digests')
        options.extend(['-v', 'new_root=' + args.lineage_transition[0]])
    query = sql(read_arguments(args.calls), bool(args.lineage_transition))
    result = subprocess.run(options,
                            input=query, text=True, stdout=subprocess.PIPE, timeout=45)
    print(result.stdout, end='')
    result.check_returncode()
    if args.lineage_transition:
        _, prior_digest, prior_ordered = args.lineage_transition
        audit = json.loads(result.stdout.splitlines()[-2])
        if (audit['checked'] != args.rows or not audit['shared'] or not audit['changed']
                or audit['rivals'] or audit['drift'] or audit['unexplained']
                or audit['prior_digest'] != prior_digest or audit['prior_ordered'] != prior_ordered):
            raise SystemExit('The witness lineage change does not account for the prior endpoint digests')
    receipt = json.loads(result.stdout.splitlines()[-1])
    if (receipt['paired'] != args.rows or receipt['reference'] != args.rows
            or receipt['primary'] <= args.rows or receipt['digest'] != args.digest
            or receipt['differences'] or receipt['empty'] or receipt['omitted_differences']
            or (args.ordered is not None and receipt['ordered'] != args.ordered)):
        raise SystemExit('Endpoint rows, masks, packed paths, standings, or opposite-set semantics differ')


if __name__ == '__main__':
    main()
