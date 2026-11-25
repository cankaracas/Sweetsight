# install.ps1 — Installs, activates Sweetsight, and registers instant logon startup (0 persistent .exe)
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir = Join-Path $root 'bin'
$loader = Join-Path $binDir 'sweetsight_loader.exe'
$dll = Join-Path $binDir 'Sweetsight.dll'
$taskName = 'SweetsightAutoLoad'
$legacyTaskName = 'TransparentTaskbarAutoLoad'

if (-not (Test-Path $loader) -or -not (Test-Path $dll)) {
    Write-Host 'Ikili dosyalar bulunamadi, once build.ps1 calistiriliyor...' -ForegroundColor Yellow
    & (Join-Path $root 'build.ps1')
}

# Step 1: Clean up legacy TransparentTaskbar startup entries & register Sweetsight instant logon
Write-Host '[1/3] Bilgisayar acilisinda sifir-gecikmeli Sweetsight otomatik baslatma kaydediliyor...' -ForegroundColor Cyan

Unregister-ScheduledTask -TaskName $legacyTaskName -Confirm:$false -ErrorAction SilentlyContinue
cmd.exe /c "schtasks /Delete /TN `"$legacyTaskName`" /F >nul 2>&1"

$action = New-ScheduledTaskAction -Execute $loader -WorkingDirectory $binDir
$logonTrigger = New-ScheduledTaskTrigger -AtLogOn -User "$env:USERDOMAIN\$env:USERNAME"
$logonTrigger.Delay = 'PT0S'

$triggers = @($logonTrigger)
try {
    $cimTriggerClass = Get-CimClass -ClassName MSFT_TaskEventTrigger -Namespace Root/Microsoft/Windows/TaskScheduler
    $evtTrigger = New-CimInstance -CimClass $cimTriggerClass -ClientOnly
    $evtTrigger.Enabled = $true
    $evtTrigger.Subscription = "<QueryList><Query Id='0' Path='Application'><Select Path='Application'>*[System[Provider[@Name='Microsoft-Windows-Winlogon'] and (EventID=1002)]]</Select></Query></QueryList>"
    $triggers += $evtTrigger
} catch {}

$settings = New-ScheduledTaskSettingsSet `
    -AllowStartIfOnBatteries `
    -DontStopIfGoingOnBatteries `
    -ExecutionTimeLimit (New-TimeSpan -Minutes 1) `
    -MultipleInstances IgnoreNew `
    -StartWhenAvailable
$settings.Priority = 4

try {
    Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $triggers -Settings $settings -Force | Out-Null
} catch {
    Register-ScheduledTask -TaskName $taskName -Action $action -Trigger $logonTrigger -Settings $settings -Force | Out-Null
}

$serializePath = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\Serialize'
if (-not (Test-Path $serializePath)) {
    New-Item -Path $serializePath -Force | Out-Null
}
Set-ItemProperty -Path $serializePath -Name 'StartupDelayInMSec' -Type DWord -Value 0
Set-ItemProperty -Path $serializePath -Name 'WaitForIdleState' -Type DWord -Value 0

$runPath = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
Remove-ItemProperty -Path $runPath -Name $legacyTaskName -ErrorAction SilentlyContinue
Remove-ItemProperty -Path $runPath -Name '!00_TransparentTaskbar' -ErrorAction SilentlyContinue
Remove-ItemProperty -Path $runPath -Name $taskName -ErrorAction SilentlyContinue
Set-ItemProperty -Path $runPath -Name '!00_Sweetsight' -Value "`"$loader`""

Write-Host 'Aninda oturum acilisi kaydi (Task Scheduler PT0S + Explorer Serialize=0 — 0 surekli .exe) basariyla yapildi.' -ForegroundColor Green

# Step 2: Detect if an older/stale DLL is loaded in explorer.exe; if so, refresh explorer cleanly
Write-Host '[2/3] Mevcut explorer.exe durumu kontrol ediliyor...' -ForegroundColor Cyan
$needsExplorerRefresh = $false
try {
    $hasStaleDll = @(Get-ChildItem (Join-Path $root 'obj') -Filter 'stale_*.dll' -ErrorAction SilentlyContinue).Count -gt 0
    $loadedMods = (Get-Process explorer -ErrorAction SilentlyContinue).Modules |
        Where-Object { $_.FileName -like '*TransparentTaskbar*' -or $_.FileName -like '*Sweetsight*' -or $_.FileName -like '*stale_*.dll' }
    if ($hasStaleDll) {
        $needsExplorerRefresh = $true
    } elseif ($loadedMods) {
        $statusProc = Start-Process -FilePath $loader -ArgumentList '--status' -WorkingDirectory $binDir -Wait -PassThru
        if ($statusProc.ExitCode -ne 0) {
            $needsExplorerRefresh = $true
        }
    }
} catch {}

if ($needsExplorerRefresh) {
    Write-Host 'Eski surum DLL bellekten temizleniyor (explorer.exe 3 saniyeligine yenileniyor)...' -ForegroundColor Yellow
    Start-Process -FilePath $loader -ArgumentList '--restore' -WorkingDirectory $binDir -Wait | Out-Null
    Stop-Process -Name explorer -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
    if (-not (Get-Process explorer -ErrorAction SilentlyContinue)) {
        Start-Process explorer.exe
    }
    for ($w = 0; $w -lt 20; $w++) {
        if (Get-Process explorer -ErrorAction SilentlyContinue) { break }
        Start-Sleep -Milliseconds 250
    }
    Start-Sleep -Milliseconds 4000
    Get-ChildItem (Join-Path $root 'obj') -Filter 'stale_*.dll' -ErrorAction SilentlyContinue |
        Remove-Item -Force -ErrorAction SilentlyContinue
    Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $root 'obj\*.obj'), (Join-Path $root 'obj\build_run.bat')
}

# Step 3: Activate Sweetsight!
Write-Host '[3/3] Sweetsight aktif ediliyor...' -ForegroundColor Cyan
$proc = Start-Process -FilePath $loader -WorkingDirectory $binDir -Wait -PassThru
$stCheck = Start-Process -FilePath $loader -ArgumentList '--status' -WorkingDirectory $binDir -Wait -PassThru
if ($stCheck.ExitCode -ne 0) {
    Start-Sleep -Milliseconds 1500
    $proc = Start-Process -FilePath $loader -WorkingDirectory $binDir -Wait -PassThru
}
if ($proc.ExitCode -eq 0) {
    Write-Host "`nBASARILI! Sweetsight aktif." -ForegroundColor Green
    Write-Host '- Gorev cubugu %100 saydam, 165 Hz GPU otomatik gizlenme ve tiklanabilir bosluklar aktif.' -ForegroundColor Green
    Write-Host '- Dosya Gezgini ve acilan klasorler buzlu cam (Liquid Glass Acrylic) modunda aktif.' -ForegroundColor Green
    Write-Host '- Gorev Yoneticisi''nde 0 ekstra .exe calisiyor.' -ForegroundColor Green
    Write-Host "`nGeri almak icin: powershell -ExecutionPolicy Bypass -File `"$root\uninstall.ps1`"" -ForegroundColor DarkGray
} else {
    Write-Warning "sweetsight_loader.exe cikis kodu: $($proc.ExitCode) (0x$($proc.ExitCode.ToString('X8')))"
}
