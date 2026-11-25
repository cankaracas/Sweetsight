# uninstall.ps1 — Instantly restores default Windows 11 Taskbar & File Explorer and removes startup registration
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$loader = Join-Path $root 'bin\sweetsight_loader.exe'
$taskName = 'SweetsightAutoLoad'
$legacyTaskName = 'TransparentTaskbarAutoLoad'

Write-Host '[1/2] Gorev cubugu ve Dosya Gezgini varsayilan Windows haline donduruluyor...' -ForegroundColor Cyan
if (Test-Path $loader) {
    $proc = Start-Process -FilePath $loader -ArgumentList '--restore' -WorkingDirectory (Join-Path $root 'bin') -Wait -PassThru
    Write-Host "Geri yukleme sinyali gonderildi (kod: $($proc.ExitCode))." -ForegroundColor Green
}

Write-Host '[2/2] Otomatik baslatma kayitlari temizleniyor...' -ForegroundColor Cyan
foreach ($tn in @($taskName, $legacyTaskName)) {
    Unregister-ScheduledTask -TaskName $tn -Confirm:$false -ErrorAction SilentlyContinue
    cmd.exe /c "schtasks /Delete /TN `"$tn`" /F >nul 2>&1"
    Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name $tn -ErrorAction SilentlyContinue
}
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name '!00_Sweetsight' -ErrorAction SilentlyContinue
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name '!00_TransparentTaskbar' -ErrorAction SilentlyContinue

Write-Host "`nTamamlandi! Gorev cubugu ve Dosya Gezgini eski haline donduruldu, acilis kayitlari silindi." -ForegroundColor Green
