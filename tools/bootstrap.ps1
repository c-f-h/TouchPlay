$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$cache = Join-Path $root '.cache'
New-Item -ItemType Directory -Force $cache | Out-Null
$lock = Get-Content (Join-Path $PSScriptRoot 'dependencies.json') -Raw | ConvertFrom-Json
foreach ($entry in $lock) {
    $target = Join-Path $cache $entry.file
    if (!(Test-Path -LiteralPath $target)) {
        Invoke-WebRequest $entry.url -OutFile ($target + '.partial')
        Move-Item -LiteralPath ($target + '.partial') -Destination $target -Force
    }
    if ((Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash -ne $entry.sha256) {
        throw "Dependency hash mismatch: $($entry.file)"
    }
    if ($entry.directory -and !(Test-Path (Join-Path $cache $entry.directory))) {
        Expand-Archive -LiteralPath $target -DestinationPath $cache
    }
}
Write-Output (Join-Path $cache 'cmake-3.31.6-windows-x86_64/bin/cmake.exe')
