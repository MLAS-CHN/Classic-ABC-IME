[CmdletBinding()]
param([switch]$Uninstall)
$ErrorActionPreference = 'Stop'
$machine = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64')
$configKey = 'SOFTWARE\ClassicABC\Dictionary'
$run = $machine.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\Run', $true)
$config = $machine.OpenSubKey($configKey)
$previousData = if ($config) { $config.GetValue('DataDir') }
if ($config) { $config.Close() }
$programs = if ($env:ProgramW6432) { $env:ProgramW6432 } else { $env:ProgramFiles }
$bin = Join-Path $programs 'ClassicABC\Dictionary'
if ($Uninstall) {
    $run.DeleteValue('ClassicABC Dictionary', $false)
    $machine.DeleteSubKey($configKey, $false)
} else {
    $platform = if ([Environment]::Is64BitOperatingSystem) { 'x64' } else { 'Win32' }
    $source = Join-Path $PSScriptRoot "ClassicABCDict$platform.exe"
    $hash = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
    $exe = Join-Path $bin "ClassicABCDict-$hash.exe"
    [IO.Directory]::CreateDirectory($bin) | Out-Null
    if (!(Test-Path -LiteralPath $exe)) { Copy-Item -LiteralPath $source -Destination $exe }
    if ((Get-FileHash -LiteralPath $exe).Hash -ne $hash) { throw 'Service image verification failed.' }
    $data = if ($previousData -and (Test-Path -LiteralPath $previousData)) {
        $previousData
    } elseif (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'data\user_dict.txt')) {
        Join-Path $PSScriptRoot 'data'
    } else { Join-Path $env:ProgramData 'ClassicABC\data' }
    $config = $machine.CreateSubKey($configKey)
    $config.SetValue('DataDir', $data)
    $config.SetValue('ServicePath', $exe)
    $config.Close()
    $run.SetValue('ClassicABC Dictionary', ('"{0}" --installed' -f $exe))
    Write-Host "TSF and IMM32 will share the existing dictionary in $data"
    Write-Host "Other dictionary directories are retained. New learning is stored in each user's LocalAppData."
}
$run.Close()
$machine.Close()
# Old instances observe the registry change, drain edits and release their images.
if (Test-Path -LiteralPath $bin) {
    foreach ($file in Get-ChildItem -LiteralPath $bin -File) {
        if ($file.Name -notmatch '^ClassicABCDict-[0-9A-F]{64}\.exe$' -or $file.FullName -eq $exe) { continue }
        for ($i = 0; $i -lt 20; $i++) {
            try { Remove-Item -LiteralPath $file.FullName -ErrorAction Stop; break }
            catch [IO.IOException], [UnauthorizedAccessException] { Start-Sleep -Milliseconds 250 }
        }
        if (Test-Path -LiteralPath $file.FullName) { Write-Warning "Image still in use: $($file.FullName)" }
    }
}
