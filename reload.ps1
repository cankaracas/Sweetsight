# reload.ps1 — Re-applies Sweetsight taskbar & File Explorer frosted-glass styling
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$loader = Join-Path $root 'bin\sweetsight_loader.exe'

if (-not (Test-Path $loader)) {
    throw 'bin\sweetsight_loader.exe bulunamadi. Once build.ps1 calistirin.'
}

$proc = Start-Process -FilePath $loader -ArgumentList '--refresh' -WorkingDirectory (Join-Path $root 'bin') -Wait -PassThru
if ($proc.ExitCode -eq 0) {
    Write-Host 'Sweetsight yenilendi.' -ForegroundColor Green
} else {
    Write-Warning "sweetsight_loader.exe cikis kodu: $($proc.ExitCode) (0x$($proc.ExitCode.ToString('X8')))"
}
