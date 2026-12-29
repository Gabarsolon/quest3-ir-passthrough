# Temporary root on Quest 3 (v79) via the DirtyFrag chain (fuguquest build), over USB.
# RAM-only: default --adb-root cred-patches adbd in memory; Magisk (--postex) is OFF
# because AGENTS.md forbids persistent root paths.
#
# Build first (once):  cargo build --release   (in fuguquest\rust, checked out in your user folder)
[CmdletBinding()]
param(
    [ValidatePattern('^[A-Za-z0-9]+$')]
    [Parameter(Mandatory)][string]$Serial,  # adb devices
    [string]$Target = "$HOME\fuguquest\targets\q3_51154110174900520.json",
    [string]$Binary = "$HOME\fuguquest\rust\target\release\fuguquest.exe",
    # cleanup mode: default reboots at the end leaving Enforcing; --adb-root keeps
    # adbd cred-patched (new `adb shell` sessions are uid 0) until the next reboot.
    [ValidateSet('AdbRoot', 'Reboot', 'LeaveDisabled', 'NoRestore')]
    [string]$Mode = 'AdbRoot',
    [switch]$CheckOnly
)
$ErrorActionPreference = 'Stop'
$adbCommand = Get-Command adb -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if ($adbCommand) { $adbExe = $adbCommand.Source }
else {
    $adbExe = Join-Path $env:LOCALAPPDATA 'Android-platform-tools\platform-tools\adb.exe'
    if (-not (Test-Path -LiteralPath $adbExe)) { throw 'Android platform-tools adb.exe was not found.' }
}
& $adbExe start-server
if ($LASTEXITCODE -ne 0) { throw 'ADB server could not start.' }

if ($CheckOnly) {
    $build = & $adbExe -s $Serial shell getprop ro.build.version.incremental
    $before = & $adbExe -s $Serial shell getenforce
    Write-Host "device build = $build"
    Write-Host "getenforce   = $before   uid = $(& $adbExe -s $Serial shell id -u)"
    if ($before -ne 'Enforcing') { throw "SELinux is $before; run only from Enforcing." }
    if ($build.Trim() -ne '51154110174900520') { Write-Warning "build does not match the target JSON; fuguquest will warn too." }
    return
}
if (-not (Test-Path -LiteralPath $Binary)) { throw "fuguquest binary missing: $Binary  (cargo build --release in fuguquest\rust)" }
$modeArg = switch ($Mode) {
    'AdbRoot'       { '--adb-root' }
    'LeaveDisabled' { '--leave-disabled' }
    'NoRestore'     { '--no-restore' }
    default         { $null }   # Reboot = fuguquest default
}
$argList = @('-t', $Target, '-d', $Serial)
if ($modeArg) { $argList += $modeArg }
$exitCode = 0
try {
    & $Binary @argList
    $exitCode = $LASTEXITCODE
}
finally {
    # ensure our spawned adb clients (stager/wait-shell) can't outlive the run and wedge the session
    Get-Process adb -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $adbExe } | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
    & $adbExe devices | Out-Null
}
exit $exitCode

