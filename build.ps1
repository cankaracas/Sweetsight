# build.ps1 — Compiles CFG-enabled Sweetsight.dll and sweetsight_loader.exe
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$srcDir = Join-Path $root 'src'
$binDir = Join-Path $root 'bin'
$objDir = Join-Path $root 'obj'

New-Item -ItemType Directory -Force -Path $binDir, $objDir | Out-Null

# Clean up unlocked stale DLLs; move locked DLLs out of the way so explorer.exe stays stable
Get-ChildItem $objDir -Filter 'stale_*.dll' -ErrorAction SilentlyContinue | ForEach-Object {
    Remove-Item -Force -ErrorAction SilentlyContinue $_.FullName
}

foreach ($dllName in @('Sweetsight.dll', 'TransparentTaskbar.dll')) {
    $dllPath = Join-Path $binDir $dllName
    if (Test-Path $dllPath) {
        try {
            [System.IO.File]::OpenWrite($dllPath).Close()
            if ($dllName -eq 'TransparentTaskbar.dll') {
                Remove-Item -Force -ErrorAction SilentlyContinue $dllPath
            }
        } catch {
            $stale = Join-Path $objDir ("stale_" + [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() + "_" + $dllName)
            Write-Host "Bilgi: Eski $dllName explorer.exe tarafindan kullaniliyor, gecici olarak tasiniyor..." -ForegroundColor Yellow
            Move-Item -Force -Path $dllPath -Destination $stale
        }
    }
}

$oldLoader = Join-Path $binDir 'tb_loader.exe'
if (Test-Path $oldLoader) {
    Remove-Item -Force -ErrorAction SilentlyContinue $oldLoader
}

$dllOut = Join-Path $binDir 'Sweetsight.dll'
$exeOut = Join-Path $binDir 'sweetsight_loader.exe'

# Locate vcvars64.bat
$vcvarsCandidates = @(
    'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat',
    'C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat'
)
$vcvars = $vcvarsCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $vcvars) {
    $vcvars = Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio' -Filter 'vcvars64.bat' -Recurse -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $vcvars) {
    throw 'Visual Studio vcvars64.bat bulunamadi!'
}

Write-Host "[1/3] MSVC ortami yukleniyor: $vcvars" -ForegroundColor Cyan

$cmd = @"
call "$vcvars" >nul
if errorlevel 1 exit /b 1

echo [2/3] Sweetsight.dll (CFG-enabled, Taskbar + File Explorer) derleniyor...
cl.exe /nologo /std:c++20 /O2 /Os /GL /MT /EHsc /guard:cf /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
    /LD /Fo"$objDir\\" /Fe"$dllOut" ^
    "$srcDir\dll_main.cpp" "$srcDir\diag_log.cpp" "$srcDir\taskbar_module.cpp" "$srcDir\explorer_module.cpp" "$srcDir\explorer_xaml_tap.cpp" "$srcDir\iat_hook.cpp" ^
    /link /LTCG /OPT:REF /OPT:ICF /GUARD:CF /DEF:"$srcDir\sweetsight.def" ^
    advapi32.lib user32.lib gdi32.lib dwmapi.lib shell32.lib ole32.lib oleaut32.lib comctl32.lib uxtheme.lib psapi.lib runtimeobject.lib windowsapp.lib
if errorlevel 1 exit /b 1

echo [3/3] sweetsight_loader.exe (CFG-enabled) derleniyor...
cl.exe /nologo /std:c++20 /O2 /Os /GL /MT /EHsc /guard:cf /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN ^
    /Fo"$objDir\\" /Fe"$exeOut" "$srcDir\loader.cpp" "$srcDir\diag_log.cpp" ^
    /link /LTCG /OPT:REF /OPT:ICF /GUARD:CF /SUBSYSTEM:WINDOWS ^
    advapi32.lib user32.lib gdi32.lib
if errorlevel 1 exit /b 1
"@

$batPath = Join-Path $objDir 'build_run.bat'
Set-Content -Path $batPath -Value $cmd -Encoding ASCII

& cmd.exe /c "`"$batPath`""
if ($LASTEXITCODE -ne 0) {
    throw "Derleme basarisiz (exit code: $LASTEXITCODE)"
}

Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $binDir 'Sweetsight.lib'), (Join-Path $binDir 'Sweetsight.exp')

Write-Host "`nDerleme basarili!" -ForegroundColor Green
Get-ChildItem $binDir | Select-Object Name, @{N='SizeKB';E={[math]::Round($_.Length/1KB,1)}} | Format-Table -AutoSize
