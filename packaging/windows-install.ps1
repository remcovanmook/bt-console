# btconsole @VERSION@ for Windows: installs the client for this user, no administrator needed.
#
#   powershell -ExecutionPolicy Bypass -File btconsole-windows-install.ps1 [-Uninstall]
#
# Fetches this machine's btconsole.exe from the release, checks it against the sha256 value
# below, puts it in %LOCALAPPDATA%\Programs\btconsole and adds that folder to the user's PATH.
# btconsole-install.ps1 (hexec) runs this file for you, after checking this file's own sha256.
# tools/release.sh fills in the values.
param([switch]$Uninstall)
$ErrorActionPreference = 'Stop'

$Version = '@VERSION@'
$Builds = @{
    'X64'   = @(@{ Name = 'btconsole.exe'; Url = '@URL_X64@'; Sum = '@SUM_X64@' })
    'Arm64' = @(@{ Name = 'btconsole.exe'; Url = '@URL_ARM64@'; Sum = '@SUM_ARM64@' })
}

function Say($m) { [Console]::Error.WriteLine("btconsole-install: $m") }
function Die($m) { Say $m; exit 1 }

if ([Environment]::OSVersion.Platform -ne 'Win32NT') { Die 'this installs the Windows client; on Linux and macOS run btconsole-install.ps1 with bash' }
$dir = Join-Path $env:LOCALAPPDATA 'Programs\btconsole'
$exe = Join-Path $dir 'btconsole.exe'
$stale = Join-Path $dir 'bleconsole.exe'    # a release before btconsole.exe did both

function Set-UserPath([bool]$add) {
    $p = [Environment]::GetEnvironmentVariable('Path', 'User')
    $parts = @(if ($p) { $p -split ';' | Where-Object { $_ -and $_.TrimEnd('\') -ne $dir } })
    if ($add) { $parts += $dir }
    $new = $parts -join ';'
    if ($new -ne $p) { [Environment]::SetEnvironmentVariable('Path', $new, 'User'); return $true }
    return $false
}

if ($Uninstall) {
    foreach ($f in $exe, $stale) { if (Test-Path $f) { Remove-Item $f -Force } }
    if ((Test-Path $dir) -and -not (Get-ChildItem $dir)) { Remove-Item $dir }
    [void](Set-UserPath $false)
    Say "removed btconsole (your hosts file in $env:USERPROFILE\.btconsole is left in place)"
    exit 0
}

$arch = 'X64'
try { $arch = [string][System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture } catch { }
if (-not $Builds.ContainsKey($arch)) { Die "no Windows build for $arch (there are x64 and arm64)" }
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$ProgressPreference = 'SilentlyContinue'
# Everything is fetched and checked before anything is installed.
$fetched = @()
try {
    foreach ($b in $Builds[$arch]) {
        $tmp = [System.IO.Path]::GetTempFileName()
        $fetched += @{ Tmp = $tmp; Dst = (Join-Path $dir $b.Name) }
        Say "fetching $($b.Url)"
        Invoke-WebRequest -UseBasicParsing -Uri $b.Url -OutFile $tmp
        $got = (Get-FileHash -Algorithm SHA256 $tmp).Hash.ToLower()
        if ($got -ne $b.Sum) { Die "CHECKSUM MISMATCH, not installing`n  expected $($b.Sum)`n  got      $got" }
        Say "sha256 verified: $got"
    }
    New-Item -ItemType Directory -Force $dir | Out-Null
    foreach ($f in $fetched) {
        Copy-Item $f.Tmp "$($f.Dst).new" -Force
        Move-Item "$($f.Dst).new" $f.Dst -Force
    }
    if (Test-Path $stale) { Remove-Item $stale -Force }
} finally {
    foreach ($f in $fetched) { Remove-Item $f.Tmp -ErrorAction SilentlyContinue }
}
$changed = Set-UserPath $true
Say "installed btconsole $Version ($arch) in $dir"
if ($changed) { Say 'added to your PATH: open a new terminal to use it' }
Say 'next: open pairing mode on the box (sudo btconsole pairing --now), then add the box here:'
Say 'Settings > Bluetooth & devices > Add device > Bluetooth > Show all devices; then: btconsole NAME'
Say 'a BLE serial adapter: add it the same way, then: btconsole NAME'
exit 0
