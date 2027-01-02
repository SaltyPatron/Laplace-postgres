"""Only invoked against isolated-install's private cluster."""
import os
from pathlib import Path
import subprocess
import xml.etree.ElementTree as ET


def check_content(test, schema, root, port, env, sql, psql):
    if sql("SHOW laplace_test.cluster;").strip() != 'isolated':
        raise RuntimeError('Expected an isolated test database')
    sql('CREATE DATABASE content_roundtrip')
    target = list(psql)
    target[target.index('-d') + 1] = 'content_roundtrip'
    subprocess.run(target, env=env, text=True, encoding='utf8', check=True,
                   input="SET client_min_messages=warning; CREATE EXTENSION laplace CASCADE;\n"
                         + schema.read_text(encoding='utf-8-sig'), timeout=120)
    connection = (f'Host=127.0.0.1;Port={port};Username=postgres;Database=content_roundtrip;'
                  'SSL Mode=Disable;Require Auth=ScramSHA256')
    private_temp = root / 'client-artifacts'
    private_temp.mkdir()
    child = dict(env, TEMP=str(private_temp), TMP=str(private_temp), TMPDIR=str(private_temp),
                 LAPLACE_DB=connection, LAPLACE_APP_DB=connection,
                 LAPLACE_AUTH_MODE='identity', LAPLACE_BILLING_STORE='memory',
                 LAPLACE_CONNINFO=f'host=127.0.0.1 port={port} user=postgres dbname=content_roundtrip',
                 LAPLACE_TEST_CONTENT='isolated', PGREQUIREAUTH='scram-sha-256', PGSSLMODE='disable',
                 LAPLACE_WORK=str(root / 'content-work'))
    ui = os.environ.get('LAPLACE_TEST_CONTENT_UI')
    if ui:
        child['LAPLACE_TEST_CONTENT_UI'] = str(Path(ui).resolve(strict=True))
    result = subprocess.run(['dotnet', 'vstest', test.resolve(strict=True),
                             '--Tests:ContentAdmissionDatabaseTests', '--ResultsDirectory:' + str(root),
                             '--Logger:trx;LogFileName=admission.trx'], env=child, capture_output=True, text=True,
                            encoding='utf8', errors='replace', timeout=160)
    if result.returncode:
        diagnostic = (result.stdout + result.stderr).replace(child['PGPASSWORD'], '[private]')
        lines = [line for line in diagnostic.splitlines() if not line.lstrip().startswith('at ')]
        raise AssertionError('\n'.join(lines)[:1900])
    case, = ET.parse(root / 'admission.trx').findall('.//{*}UnitTestResult')
    if case.get('outcome') != 'Passed' or 'RoundTrip' not in case.get('testName', ''):
        raise AssertionError('Missing content round trip')
    print('Private HTTP content and scoped export round trips passed. Browser:', bool(ui), flush=True)
