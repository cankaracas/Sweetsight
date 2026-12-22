# uninstall.ps1 — Cleanly removes Sweetsight via native sweetsight_loader.exe --uninstall
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$loader = Join-Path $root 'bin\sweetsight_loader.exe'

if (Test-Path $loader) {
    $proc = Start-Process -FilePath $loader -ArgumentList '--uninstall' -WorkingDirectory (Join-Path $root 'bin') -Wait -PassThru
    if ($proc.ExitCode -eq 0) {
        Write-Host "`nTamamlandi! Gorev cubugu ve Dosya Gezgini varsayilana donduruldu, kayitlar ve yerel veriler temizlendi." -ForegroundColor Green
        exit 0
    }
    Write-Warning "sweetsight_loader.exe --uninstall cikis kodu: $($proc.ExitCode)"
    exit $proc.ExitCode
}

# Fallback cleanup if sweetsight_loader.exe is missing
foreach ($tn in @('SweetsightAutoLoad', 'TransparentTaskbarAutoLoad')) {
    Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
    cmd.exe /c "schtasks /Delete /TN `"$tn`" /F >nul 2>&1"
    Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name $tn -ErrorAction SilentlyContinue
}
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name '!00_Sweetsight' -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name '!00_TransparentTaskbar' -ErrorAction SilentlyContinue
Remove-Item -Path 'HKCU:\Software\Sweetsight' -Recurse -Force -ErrorAction SilentlyContinue
$dataDir = Join-Path $env:LOCALAPPDATA 'Sweetsight'
if (Test-Path $dataDir) {
    Remove-Item -Path $dataDir -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Host "`nTamamlandi! Yedek temizlik uygulandi." -ForegroundColor Green
