[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Setup,
    [Parameter(Mandatory)][string] $Fixtures
)
$ErrorActionPreference = 'Stop'
# Exercise actual shell registration only on a disposable Windows runner.
if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted' -or (Test-Path 'HKCU:\Software\IV-Lite')) {
    throw 'Installer integration test requires a fresh GitHub-hosted user profile.'
}
$registry = [Microsoft.Win32.Registry]::CurrentUser
$directory = Join-Path $env:LOCALAPPDATA 'Programs\IV-Lite'
$app = Join-Path $directory 'IV-Lite.exe'
$capabilities = 'Software\IV-Lite\Capabilities'
$extensions = '.jpg','.jpeg','.jfif','.png','.gif','.bmp','.dib','.tif','.tiff','.ico','.wdp','.jxr','.webp','.avif','.avifs'
function RegistryValue($key, $name) {
    $sub = $registry.OpenSubKey($key)
    if ($sub) { try { return $sub.GetValue($name) } finally { $sub.Dispose() } }
}
function Install {
    $p = Start-Process -FilePath $Setup -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP-' -PassThru -Wait
    if ($p.ExitCode -ne 0) { throw "Installer exited with $($p.ExitCode)" }
}
function CheckRegistration($ext, [bool]$enabled) {
    $actual = RegistryValue "$capabilities\FileAssociations" $ext
    if (($enabled -and $actual -ne 'IV-Lite.Image') -or (!$enabled -and $null -ne $actual)) { throw "Unexpected capability for $ext" }
    $sub = $registry.OpenSubKey("Software\Classes\$ext\OpenWithProgids")
    try { $listed = $null -ne $sub -and $sub.GetValueNames() -contains 'IV-Lite.Image' }
    finally { if ($sub) { $sub.Dispose() } }
    if ($enabled -ne $listed) { throw "Unexpected Open With registration for $ext" }
}
$initialChoices = @{}
foreach ($ext in $extensions) {
    $initialChoices[$ext] = RegistryValue "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$ext\UserChoice" 'ProgId'
}
Install
$uninstall = Join-Path $directory 'unins000.exe'
$shortcut = Join-Path ([Environment]::GetFolderPath('Programs')) 'IV-Lite.lnk'
if (!(Test-Path $app) -or !(Test-Path $shortcut) -or !(Test-Path $uninstall)) { throw 'Installed files or shortcut missing' }
if ((RegistryValue 'Software\RegisteredApplications' 'IV-Lite') -ne $capabilities) { throw 'Missing Default Apps registration' }
if ((RegistryValue 'Software\Classes\IV-Lite.Image\shell\open\command' '') -ne ('"{0}" "%1"' -f $app)) { throw 'Invalid shell open command' }
foreach ($ext in $extensions) { CheckRegistration $ext $true }
& "$PSScriptRoot/window-check.ps1" -Exe $app -Fixtures $Fixtures
# Exercise the same progress-mode installer handoff as the automatic updater.
# WaitForExit waits for Setup, not the newly launched viewer's process tree.
$upgrade = Start-Process -FilePath $Setup -ArgumentList '/SP- /SILENT /NORESTART /IVLITEUPDATE=1' -PassThru
if (!$upgrade.WaitForExit(90000) -or $upgrade.ExitCode -ne 0) { throw 'Update installation failed' }
$watch = [Diagnostics.Stopwatch]::StartNew()
do {
    $reopened = Get-Process -Name 'IV-Lite' -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $app } | Select-Object -First 1
    if ($reopened) { $handle = [IvWindowCheck]::Find($reopened.Id) }
    if ($reopened -and $handle -ne [IntPtr]::Zero) { break }
    Start-Sleep -Milliseconds 100
} while ($watch.ElapsedMilliseconds -lt 15000)
if (!$reopened -or $handle -eq [IntPtr]::Zero) { throw 'Updater did not relaunch the installed viewer' }
[IvWindowCheck]::Post($handle, 0x0010, 0)
if (!$reopened.WaitForExit(10000)) { throw 'Updated viewer failed to close' }
if ((RegistryValue 'Software\IV-Lite' 'FullscreenSlideshow') -ne 1) { throw 'Upgrade lost user preferences' }
Write-Host 'Update-mode installation relaunched the viewer and retained slideshow preferences.'
# The window test explicitly deselects JFIF and keeps the other 14 formats.
foreach ($ext in $extensions) { CheckRegistration $ext ($ext -ne '.jfif') }
$p = Start-Process -FilePath $uninstall -ArgumentList '/VERYSILENT /SUPPRESSMSGBOXES /NORESTART' -PassThru -Wait
if ($p.ExitCode -ne 0) { throw "Uninstaller exited with $($p.ExitCode)" }
if ((Test-Path $app) -or (Test-Path $shortcut) -or (RegistryValue 'Software\RegisteredApplications' 'IV-Lite')) { throw 'Uninstall cleanup incomplete' }
foreach ($ext in $extensions) {
    CheckRegistration $ext $false
    $choice = RegistryValue "Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\$ext\UserChoice" 'ProgId'
    if ($choice -ne $initialChoices[$ext]) { throw "Unexpected Windows default change for $ext" }
}
Write-Host 'Per-user install, all 15 registrations, selected formats after reinstall, existing Windows defaults and uninstall verified.'
