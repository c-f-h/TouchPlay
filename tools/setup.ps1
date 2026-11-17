[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)]
    [ValidateSet('Install', 'Uninstall')]
    [string]$Action,
    [string]$Device = '10.0.0.2',
    [ValidateRange(1, 65535)]
    [int]$Port = 80,
    [switch]$ExplorerOnly
)

$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if (!$ExplorerOnly) {
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    if (!$principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Run setup in an administrator PowerShell under the same Windows account as Explorer. Use -ExplorerOnly to manage the menu separately.'
    }
}

if ($Action -eq 'Install') {
    $privateIPv4 = '^(10\.[0-9]+|172\.(1[6-9]|2[0-9]|3[01])|192\.168)\.[0-9]+\.[0-9]+$'
    $address = $null
    if ($Device -notmatch $privateIPv4 -or
        ![Net.IPAddress]::TryParse($Device, [ref]$address) -or
        $Device -cne $address.ToString()) {
        throw 'Use a canonical private IPv4 address for the Touch, such as 10.0.0.2.'
    }
    $exe = (Get-Item -LiteralPath (Join-Path $PSScriptRoot 'TouchPlay.exe')).FullName
    # REG_SZ and direct execution keep shell metacharacters in the filename literal.
    $command = '"{0}" --device "{1}" --port "{2}" -- "%1"' -f $exe, $Device, $Port
}

if (!('TouchPlay.SetupShell' -as [type])) {
    Add-Type -Namespace TouchPlay -Name SetupShell -MemberDefinition @'
        [System.Runtime.InteropServices.DllImport("shell32.dll")]
        public static extern void SHChangeNotify(int eventId, uint flags, System.IntPtr item1, System.IntPtr item2);
'@
}

if (!$ExplorerOnly) {
    $ruleName = 'TouchPlay.LocalAudioCast.' + $identity.User.Value
    $store = 'PersistentStore'
    $existing = Get-NetFirewallRule -PolicyStore $store | Where-Object Name -eq $ruleName
    if ($Action -eq 'Install') {
        $rule = @{
            Name = $ruleName
            PolicyStore = $store
            Direction = 'Inbound'
            Action = 'Allow'
            Profile = 'Private'
            Enabled = 'True'
            Program = $exe
            Protocol = 'TCP'
            LocalPort = '1024-65535'
            RemoteAddress = $Device
            EdgeTraversalPolicy = 'Block'
        }
        if ($existing) {
            Set-NetFirewallRule @rule
        } else {
            New-NetFirewallRule @rule -DisplayName 'TouchPlay audio from the configured Touch' | Out-Null
        }
    } elseif ($existing) {
        Remove-NetFirewallRule -PolicyStore $store -Name $ruleName
    }
}

$userRegistry = [Microsoft.Win32.Registry]::CurrentUser
try {
    foreach ($extension in '.mp3', '.flac') {
        $verb = "Software\Classes\SystemFileAssociations\$extension\shell\TouchPlay.PlayOnTouch"
        if ($Action -eq 'Uninstall') {
            $userRegistry.DeleteSubKeyTree($verb, $false)
            continue
        }

        $key = $userRegistry.CreateSubKey($verb)
        try {
            $key.SetValue('', 'Play on Touch')
            $key.SetValue('Icon', ('"{0}",0' -f $exe))
            $key.SetValue('NeverDefault', '')
            $key.SetValue('MultiSelectModel', 'Single')
            $commandKey = $key.CreateSubKey('command')
            try {
                $commandKey.SetValue('', $command, [Microsoft.Win32.RegistryValueKind]::String)
            } finally {
                $commandKey.Dispose()
            }
        } finally {
            $key.Dispose()
        }
    }
} finally {
    # SHCNE_ASSOCCHANGED / SHCNF_IDLIST. Flush Explorer's association cache.
    [TouchPlay.SetupShell]::SHChangeNotify(0x08000000, 0, [IntPtr]::Zero, [IntPtr]::Zero)
}

if ($Action -eq 'Install') {
    Write-Output "Play on Touch registered for MP3 and FLAC from $exe"
} else {
    Write-Output 'Play on Touch registration removed.'
}
if (!$ExplorerOnly) {
    if ($Action -eq 'Install') {
        Write-Output "Private-profile TCP firewall rule configured for $Device."
    } else {
        Write-Output 'TouchPlay firewall rule removed.'
    }
}
