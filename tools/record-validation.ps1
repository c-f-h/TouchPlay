param([Parameter(Mandatory=$true)][string]$EvidenceDirectory)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
New-Item -ItemType Directory -Force $EvidenceDirectory | Out-Null
$evidence = (Resolve-Path -LiteralPath $EvidenceDirectory).Path
& (Join-Path $PSScriptRoot 'build.ps1') 2>&1 | Tee-Object (Join-Path $evidence 'build.log')
Copy-Item (Join-Path $root 'build/Testing/Temporary/LastTest.log') (Join-Path $evidence 'host-tests.log')
$testLog = Get-Content (Join-Path $evidence 'host-tests.log') -Raw
$summary = [regex]::Match($testLog, '(\d+) groups passed, 0 failed')
if (!$summary.Success) { throw 'Missing successful host test evidence' }
$passed = [int]$summary.Groups[1].Value
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
$version = (Get-Content (Join-Path $vs 'VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt')).Trim()
$dumpbin = Join-Path $vs "VC/Tools/MSVC/$version/bin/Hostx64/x64/dumpbin.exe"
$imports = & $dumpbin /dependents (Join-Path $root 'out/TouchPlay.exe')
if ($LASTEXITCODE) { throw 'PE dependency inspection failed' }
$imports | Set-Content (Join-Path $evidence 'pe-imports.txt')
$dlls = @($imports | Where-Object { $_ -match '^\s+\S+\.dll\s*$' } | ForEach-Object { $_.Trim() })
if (!$dlls.Count -or ($dlls | Where-Object { $_ -notin @('WINHTTP.dll','ole32.dll','bcrypt.dll','WS2_32.dll','KERNEL32.dll','ADVAPI32.dll','USER32.dll','GDI32.dll','COMCTL32.dll') })) {
    throw 'Unexpected runtime DLL dependency; review clean-machine requirements'
}
$sources = @(& git -C $root ls-files | ForEach-Object {
    @{ path = $_; sha256 = (Get-FileHash -LiteralPath (Join-Path $root $_) -Algorithm SHA256).Hash.ToLowerInvariant() }
})
$growth = [regex]::Match($testLog, 'working-set growth (\d+) bytes').Groups[1].Value
$workspace = Split-Path $root -Parent
$manifest = [ordered]@{
    recorded_at = (Get-Date).ToString('o')
    milestone = 5
    status = 'Native window and single-instance/session replacement host checks; Explorer integration pending; not hardware-qualified'
    touch_accessed = $false
    clean_machine_run = $false
    source_commit = (& git -C $root rev-parse HEAD)
    source_dirty = [bool](& git -C $root status --porcelain)
    base_commit = (& git -C (Join-Path $workspace 'SBStandaloneBase') rev-parse HEAD)
    radio_commit = (& git -C (Join-Path $workspace 'SBStandalone') rev-parse HEAD)
    compiler = "MSVC $version x64"
    sdk = '10.0.26100.0'
    cmake = '3.31.6'
    configuration = 'Release; static CRT and libraries'
    executable_sha256 = (Get-FileHash (Join-Path $root 'out/TouchPlay.exe')).Hash.ToLowerInvariant()
    executable_bytes = (Get-Item (Join-Path $root 'out/TouchPlay.exe')).Length
    test_executable_sha256 = (Get-FileHash (Join-Path $root 'build/Release/touchplay_tests.exe')).Hash.ToLowerInvariant()
    test_groups_passed = $passed
    test_groups_failed = 0
    large_audio_file_bytes = 536870912
    measured_working_set_growth_bytes = [long]$growth
    runtime_imports = $dlls
    dependencies = (Get-Content (Join-Path $PSScriptRoot 'dependencies.json') -Raw | ConvertFrom-Json)
    sources = $sources
}
$manifest | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $evidence 'host-validation.json')
Write-Output "Evidence: $evidence"
