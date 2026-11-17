# Run in Windows PowerShell 5.1 on a host without TouchPlay registered.
# ShellExecute launches an argument recorder. No audio or network traffic is sent.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$verbs = @('.mp3', '.flac') | ForEach-Object {
    "HKCU:\Software\Classes\SystemFileAssociations\$_\shell\TouchPlay.PlayOnTouch"
}
if ($verbs | Where-Object { Test-Path -LiteralPath $_ }) {
    throw 'Use a Windows account without an existing Play on Touch registration.'
}

$directory = Join-Path $root ('build\Explorer fixture & (quoted) %1 ' + [Guid]::NewGuid())
New-Item -ItemType Directory -Path $directory | Out-Null
try {
    $exe = Join-Path $directory 'TouchPlay.exe'
    Add-Type -OutputType ConsoleApplication -OutputAssembly $exe -TypeDefinition @'
using System;
using System.IO;

public static class ArgumentRecorder {
    public static void Main(string[] args) {
        var directory = AppDomain.CurrentDomain.BaseDirectory;
        File.WriteAllLines(Path.Combine(directory, "arguments.txt"), args);
    }
}
'@
    $setup = Join-Path $directory 'setup.ps1'
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'setup.ps1') -Destination $setup
    & $setup Install -ExplorerOnly
    & $setup Install -ExplorerOnly -Device 192.168.2.18 -Port 8012
    foreach ($extension in '.mp3', '.flac') {
        $file = Join-Path $directory ("Bj$([char]0x00F6)rk & 100% ^ (live) !; ' mix" + $extension)
        [IO.File]::WriteAllBytes($file, [byte[]]@())
        $record = Join-Path $directory 'arguments.txt'
        [IO.File]::Delete($record)
        $process = Start-Process -FilePath $file -Verb 'TouchPlay.PlayOnTouch' -PassThru
        try {
            if (!$process.WaitForExit(10000)) {
                $process.Kill()
                throw "Explorer verb did not exit for $extension."
            }
            if ($process.ExitCode -ne 0) { throw "Explorer verb failed for $extension." }
        } finally {
            $process.Dispose()
        }
        $actual = [IO.File]::ReadAllLines($record)
        $expected = @('--device', '192.168.2.18', '--port', '8012', '--', $file)
        if ($actual.Count -ne $expected.Count -or (Compare-Object $expected $actual -CaseSensitive -SyncWindow 0)) {
            throw "Explorer delivered incorrect arguments for $extension."
        }
        Write-Output "Shell invocation preserved the exact $extension arguments."
    }
    & $setup Uninstall -ExplorerOnly
    & $setup Uninstall -ExplorerOnly
    if ($verbs | Where-Object { Test-Path -LiteralPath $_ }) {
        throw 'A TouchPlay verb survived removal.'
    }
} finally {
    if ($setup -and (Test-Path -LiteralPath $setup)) {
        & $setup Uninstall -ExplorerOnly | Out-Null
    }
    # Delete only the generated fixture files and their now-empty directory.
    Get-ChildItem -LiteralPath $directory -File | Remove-Item
    Remove-Item -LiteralPath $directory
}
