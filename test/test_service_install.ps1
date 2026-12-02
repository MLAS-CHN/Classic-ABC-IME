# Run in a disposable PowerShell process. The registry redirection is local to
# this process. The installer sees temporary Program Files and registry roots.
$ErrorActionPreference = 'Stop'
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class TemporaryRegistry {
    [DllImport("advapi32.dll")]
    public static extern int RegOverridePredefKey(IntPtr root, IntPtr replacement);
}
"@
$id = [Guid]::NewGuid().ToString('N')
$testKey = "Software\ClassicABC-Test-$id"
$hive = [Microsoft.Win32.Registry]::CurrentUser.CreateSubKey($testKey)
$hive.SetValue('TestId', $id)
$hive.CreateSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\Run').Close()
$hklm = [IntPtr]::new([int]-2147483646)
$base = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
$work = Join-Path $base "ClassicABC-Test-$id"
$oldPrograms = $env:ProgramW6432
try {
    $package = New-Item -ItemType Directory -Path (Join-Path $work 'package')
    $env:ProgramW6432 = Join-Path $work 'programs'
    $script = Join-Path $package 'dictionary-service.ps1'
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\dictionary-service.ps1') -Destination $script
    $data = New-Item -ItemType Directory -Path (Join-Path $package 'data')
    [IO.File]::WriteAllText((Join-Path $data 'user_dict.txt'), 'synthetic')
    $platform = if ([Environment]::Is64BitOperatingSystem) { 'x64' } else { 'Win32' }
    $source = Join-Path $package "ClassicABCDict$platform.exe"
    [IO.File]::WriteAllText($source, 'build1')
    Import-Module Microsoft.PowerShell.Utility -ErrorAction Stop
    # Windows PowerShell's default SHA provider reopens HKLM for each hash.
    # Keep a managed SHA256 provider in the fixture while HKLM is redirected.
    $sha = [Security.Cryptography.SHA256Managed]::new()
    function Get-FileHash([string]$LiteralPath, [string]$Algorithm = 'SHA256') {
        if ($Algorithm -ne 'SHA256') { throw "Unexpected algorithm $Algorithm" }
        $bytes = [IO.File]::ReadAllBytes($LiteralPath)
        [pscustomobject]@{ Hash = [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-', '') }
    }
    if ([TemporaryRegistry]::RegOverridePredefKey($hklm, $hive.Handle.DangerousGetHandle()) -ne 0) {
        throw 'Cannot establish private registry view'
    }
    $view = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine','Registry64')
    if ($view.GetValue('TestId') -ne $id) { throw 'Private registry view verification failed' }
    & $script
    $configName = 'SOFTWARE\ClassicABC\Dictionary'
    $config = $view.OpenSubKey($configName)
    $first = $config.GetValue('ServicePath')
    if (!(Test-Path -LiteralPath $first) -or $config.GetValue('DataDir') -ne $data.FullName) { throw 'Install failed' }
    $config.Close()
    [IO.File]::WriteAllText($source, 'build2')
    & $script
    $config = $view.OpenSubKey($configName)
    $next = $config.GetValue('ServicePath')
    $config.Close()
    $run = $view.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\Run')
    if ($run.GetValue('ClassicABC Dictionary') -ne ('"{0}" --installed' -f $next) -or $next -eq $first) {
        throw 'Upgrade did not register the new image'
    }
    & $script -Uninstall
    if ($run.GetValue('ClassicABC Dictionary') -or $view.OpenSubKey($configName) -or
        (Test-Path -LiteralPath $next) -or !(Test-Path -LiteralPath (Join-Path $data 'user_dict.txt'))) {
        throw 'Uninstall failed'
    }
    $run.Close()
    $view.Close()
    Write-Output 'Isolated install, upgrade and uninstall passed.'
} finally {
    [void][TemporaryRegistry]::RegOverridePredefKey($hklm, [IntPtr]::Zero)
    $env:ProgramW6432 = $oldPrograms
    $hive.Close()
    [Microsoft.Win32.Registry]::CurrentUser.DeleteSubKeyTree($testKey, $false)
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($work))).TrimEnd('\') -eq $base.TrimEnd('\') -and
        (Split-Path -Leaf $work) -eq "ClassicABC-Test-$id" -and (Test-Path -LiteralPath $work)) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}

