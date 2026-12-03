# btconsole @VERSION@ for Windows: installs the client for this user, no administrator needed.
#
#   powershell -ExecutionPolicy Bypass -File btconsole-@VERSION@-windows-install.ps1 [-Uninstall]
#
# Fetches this machine's btconsole.exe from the release, checks it against the sha256 below,
# puts it in %LOCALAPPDATA%\Programs\btconsole and adds that folder to the user's PATH.
# btconsole-install.ps1 (hexec) runs this file for you, after checking this file's own sha256.
# tools/release.sh fills in the values.
param([switch]$Uninstall)
$ErrorActionPreference = 'Stop'

$Version = '@VERSION@'
$Builds = @{
    'X64'   = @{ Url = '@URL_X64@'; Sum = '@SUM_X64@' }
    'Arm64' = @{ Url = '@URL_ARM64@'; Sum = '@SUM_ARM64@' }
}

function Say($m) { [Console]::Error.WriteLine("btconsole-install: $m") }
function Die($m) { Say $m; exit 1 }

if ([Environment]::OSVersion.Platform -ne 'Win32NT') { Die 'this installs the Windows client; on Linux and macOS run btconsole-install.ps1 with bash' }
$dir = Join-Path $env:LOCALAPPDATA 'Programs\btconsole'
$exe = Join-Path $dir 'btconsole.exe'

function Set-UserPath([bool]$add) {
    $p = [Environment]::GetEnvironmentVariable('Path', 'User')
    $parts = @(if ($p) { $p -split ';' | Where-Object { $_ -and $_.TrimEnd('\') -ne $dir } })
    if ($add) { $parts += $dir }
    $new = $parts -join ';'
    if ($new -ne $p) { [Environment]::SetEnvironmentVariable('Path', $new, 'User'); return $true }
    return $false
}

if ($Uninstall) {
    if (Test-Path $exe) { Remove-Item $exe -Force }
    if ((Test-Path $dir) -and -not (Get-ChildItem $dir)) { Remove-Item $dir }
    [void](Set-UserPath $false)
    Say "removed btconsole (your hosts file in $env:USERPROFILE\.btconsole is left in place)"
    exit 0
}

$arch = 'X64'
try { $arch = [string][System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture } catch { }
if (-not $Builds.ContainsKey($arch)) { Die "no Windows build for $arch (there are x64 and arm64)" }
$b = $Builds[$arch]

$tmp = [System.IO.Path]::GetTempFileName()
try {
    Say "fetching $($b.Url)"
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
    $ProgressPreference = 'SilentlyContinue'
    Invoke-WebRequest -UseBasicParsing -Uri $b.Url -OutFile $tmp
    $got = (Get-FileHash -Algorithm SHA256 $tmp).Hash.ToLower()
    if ($got -ne $b.Sum) { Die "CHECKSUM MISMATCH, not installing`n  expected $($b.Sum)`n  got      $got" }
    Say "sha256 verified: $got"
    New-Item -ItemType Directory -Force $dir | Out-Null
    Copy-Item $tmp "$exe.new" -Force
    Move-Item "$exe.new" $exe -Force
} finally {
    Remove-Item $tmp -ErrorAction SilentlyContinue
}
$changed = Set-UserPath $true
Say "installed btconsole $Version ($arch) as $exe"
if ($changed) { Say 'added to your PATH: open a new terminal to use it' }
Say 'next: pair this computer with the server (Settings > Bluetooth & devices), then: btconsole NAME'
exit 0
