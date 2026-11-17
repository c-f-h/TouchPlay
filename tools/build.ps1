param([switch]$SkipTests)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$cmake = & (Join-Path $PSScriptRoot 'bootstrap.ps1')
& $cmake -S $root -B (Join-Path $root 'build') -G 'Visual Studio 17 2022' -A x64
if ($LASTEXITCODE) { throw 'Configure failed' }
& $cmake --build (Join-Path $root 'build') --config Release --parallel 4
if ($LASTEXITCODE) { throw 'Build failed' }
if (!$SkipTests) {
    & (Join-Path (Split-Path $cmake) 'ctest.exe') --test-dir (Join-Path $root 'build') -C Release --output-on-failure
    if ($LASTEXITCODE) { throw 'Host tests failed' }
}
$out = Join-Path $root 'out'
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item (Join-Path $root 'build/Release/TouchPlay.exe') $out
Copy-Item (Join-Path $PSScriptRoot 'setup.ps1') $out
Copy-Item (Join-Path $root 'THIRD_PARTY_NOTICES.md') $out
Copy-Item (Join-Path $root 'licenses') $out -Recurse -Force
Get-FileHash (Join-Path $out 'TouchPlay.exe') -Algorithm SHA256
