#Requires -Version 7
# Follow one open portal through 100,000 public paths, after warming the
# same pages. Sample memory between fetches, before the cursor is closed.
param([string]$Connection = $env:LAPLACE_CONNINFO)
$ErrorActionPreference = 'Stop'
if (-not $Connection) { throw 'Specify a local Postgres connection or set LAPLACE_CONNINFO' }
$start = [System.Diagnostics.ProcessStartInfo]::new((Get-Command psql).Source)
$start.UseShellExecute = $false
$start.CreateNoWindow = $true
$start.RedirectStandardInput = $true
$start.RedirectStandardOutput = $true
foreach ($arg in @('-XwqAt','-v','ON_ERROR_STOP=1',$Connection)) { $start.ArgumentList.Add($arg) }
$client = [System.Diagnostics.Process]::Start($start)
function Read-GeometryResult([string]$Query) {
    $client.StandardInput.WriteLine($Query)
    $client.StandardInput.Flush()
    $answer = $client.StandardOutput.ReadLine()
    if ($null -eq $answer) { throw 'psql exited before returning geometry results' }
    return $answer
}
try {
    $identity = Read-GeometryResult @'
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '8s';
SELECT pg_backend_pid(), current_database(), extversion, inet_server_addr() = inet_client_addr()
FROM pg_extension WHERE extname='laplace';
'@
    $backend, $database, $version, $isLocal = $identity.Split('|')
    if ($isLocal -eq 'f') { throw 'RSS sampling needs a local backend' }
    $server = Get-Process -Id ([int]$backend)
    if ($server.ProcessName -ne 'postgres') { throw 'Expected a local postgres backend' }
    $sample = 'SELECT laplace_path_length(path) AS n, laplace_claim_predicate(path) AS k FROM physicality_t1 ORDER BY entity,tier LIMIT 100000'
    $expected = Read-GeometryResult "SELECT count(*),sum(n),count(k) FROM ($sample) warm;"
    if (-not $expected.StartsWith('100000|')) { throw "Fewer than 100000 sampled paths on $database" }
    $memory = @'
SELECT sum(used_bytes),sum(used_bytes) FILTER (WHERE name IN ('ExecutorState','ExprContext','PortalContext'))
FROM pg_backend_memory_contexts;
'@
    [long]$total = 0
    [long]$predicates = 0
    $client.StandardInput.WriteLine("DECLARE geometry_paths NO SCROLL CURSOR FOR $sample;")
    for ($round = 0; $round -le 10; ++$round) {
        if ($round) {
            $client.StandardInput.WriteLine('FETCH FORWARD 10000 FROM geometry_paths;')
            $client.StandardInput.Flush()
            for ($i = 0; $i -lt 10000; ++$i) {
                $row = $client.StandardOutput.ReadLine()
                if ($null -eq $row) { throw 'Missing path during cursor scan' }
                $length, $predicate = $row.Split('|')
                $total += [long]$length
                if ($predicate) { ++$predicates }
            }
        }
        $allocated, $executor = (Read-GeometryResult $memory).Split('|')
        $server.Refresh()
        [pscustomobject]@{
            HostName = [Environment]::MachineName
            Backend = $backend
            Database = $database
            Version = $version
            Paths = $round * 10000
            ContextBytes = [long]$allocated
            ExecutionBytes = [long]$executor
            ResidentBytes = $server.WorkingSet64
            PrivateBytes = $server.PrivateMemorySize64
        } | ConvertTo-Json -Compress
    }
    if ("100000|$total|$predicates" -ne $expected) { throw 'Streamed counts differ from aggregate' }
    $client.StandardInput.WriteLine('ROLLBACK;')
} finally {
    $client.StandardInput.Close()
    $client.WaitForExit()
    $client.Dispose()
}
