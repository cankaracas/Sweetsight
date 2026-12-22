# install.ps1 — Developer wrapper around native sweetsight_loader.exe --install
# Handles stale-DLL explorer.exe reload when rebuilding in-place, then delegates
# startup registration and activation to sweetsight_loader.exe (single source of truth).
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$binDir = Join-Path $root 'bin'
$loader = Join-Path $binDir 'sweetsight_loader.exe'
$dll = Join-Path $binDir 'Sweetsight.dll'

if (-not (Test-Path $loader) -or -not (Test-Path $dll)) {
    Write-Host 'Ikili dosyalar bulunamadi, once build.ps1 calistiriliyor...' -ForegroundColor Yellow
    & (Join-Path $root 'build.ps1')
}

# Step 1: Detect if an older/stale DLL is loaded in explorer.exe; if so, refresh explorer cleanly
Write-Host '[1/2] Mevcut explorer.exe durumu kontrol ediliyor...' -ForegroundColor Cyan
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

# Step 2: Native install (resets SafeMode, registers PT0S + Winlogon 1002 + Run, and activates)
Write-Host '[2/2] Sweetsight v2.0 kuruluyor ve aktif ediliyor...' -ForegroundColor Cyan
$proc = Start-Process -FilePath $loader -ArgumentList '--install' -WorkingDirectory $binDir -Wait -PassThru
$stCheck = Start-Process -FilePath $loader -ArgumentList '--status' -WorkingDirectory $binDir -Wait -PassThru
if ($proc.ExitCode -eq 0 -and $stCheck.ExitCode -ne 0) {
    Start-Sleep -Milliseconds 1500
    $proc = Start-Process -FilePath $loader -ArgumentList '--install' -WorkingDirectory $binDir -Wait -PassThru
}

if ($proc.ExitCode -eq 0) {
    Write-Host "`nBASARILI! Sweetsight v2.0 aktif." -ForegroundColor Green
    Write-Host '- Gorev cubugu %100 saydam, 165 Hz GPU otomatik gizlenme ve coklu monitor/DPI izolasyonu aktif.' -ForegroundColor Green
    Write-Host '- Dosya Gezgini buzlu cam (Liquid Glass Acrylic) + SEH korumali modda aktif.' -ForegroundColor Green
    Write-Host '- Crash-loop Circuit Breaker (0 surekli .exe, Shift bypass) aktif.' -ForegroundColor Green
    Write-Host "`nKaldirmak icin: .\Uninstall_Sweetsight.cmd veya .\bin\sweetsight_loader.exe --uninstall" -ForegroundColor DarkGray
} else {
    Write-Warning "sweetsight_loader.exe cikis kodu: $($proc.ExitCode) (0x$($proc.ExitCode.ToString('X8')))"
    exit $proc.ExitCode
}
