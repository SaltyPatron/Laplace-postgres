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


def sql(values):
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
    args = parser.parse_args()
    if args.rows < 1 or not re.fullmatch('[0-9a-f]{32}', args.digest):
        parser.error('Supply the positive paired row count and original digest')
    query = sql(read_arguments(args.calls))
    result = subprocess.run([args.psql, '-XwAtq', '-v', 'ON_ERROR_STOP=1', '-d', args.database],
                            input=query, text=True, stdout=subprocess.PIPE, timeout=45)
    print(result.stdout, end='')
    result.check_returncode()
    receipt = json.loads(result.stdout.splitlines()[-1])
    if (receipt['paired'] != args.rows or receipt['reference'] != args.rows
            or receipt['primary'] <= args.rows or receipt['digest'] != args.digest
            or receipt['differences'] or receipt['empty'] or receipt['omitted_differences']
            or (args.ordered is not None and receipt['ordered'] != args.ordered)):
        raise SystemExit('Endpoint rows, masks, packed paths, standings, or opposite-set semantics differ')


if __name__ == '__main__':
    main()
