[CmdletBinding()]
param(
    [Parameter(Mandatory,Position=0)][ValidateNotNullOrEmpty()][string]$Predicate,
    [Parameter(Mandatory,Position=1)][ValidateNotNullOrEmpty()][string]$Argument
)
$ErrorActionPreference = 'Stop'
$target = laplace --where | ConvertFrom-Json
if ($LASTEXITCODE -or !$target.database_host -or !$target.database) { throw 'Installed Laplace database target is unavailable' }
$statement = Join-Path $PSScriptRoot '../tests/live-predicate-bindings.sql'
& psql -X -w -P pager=off -h $target.database_host -d $target.database -v ON_ERROR_STOP=1 -v "predicate=$Predicate" -v "argument=$Argument" -f $statement
if ($LASTEXITCODE) { throw 'Attested role lookup failed' }
