# Uma iteração no PC: regera as importações, compila e roda o jogo por alguns segundos; mostra o fim do log.
# Uso: scripts\dev\iter.ps1 [-Seconds 60] [-Lines 60]   (variáveis DMC3_* do ambiente valem para a execução)
param([int]$Seconds = 60, [int]$Lines = 60)
$root = Resolve-Path "$PSScriptRoot\..\.."
$c = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter cmake.exe | Select-Object -First 1
$n = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages" -Recurse -Filter ninja.exe | Select-Object -First 1
$env:PATH = "$($c.DirectoryName);$($n.DirectoryName);$env:PATH"
Set-Location $root
python -I scripts\x360_imports.py x360\DMC3.xex tools\XenonRecomp\XenonUtils\xbox runtime x360\imports.txt
cmd /c "recomp\build.bat" > recomp\build_log.txt 2>&1
$errs = Get-Content recomp\build_log.txt | Select-String ': error|error LNK'
if ($errs) { $errs | Select-Object -First 15; exit 1 }
$p = Start-Process -FilePath recomp\bin\DMC3.exe -ArgumentList 'x360\DMC3.pe' -NoNewWindow -PassThru -RedirectStandardError run_err.txt -RedirectStandardOutput run_out.txt
if (-not $p.WaitForExit($Seconds * 1000)) { $p.Kill(); "[parado depois de $Seconds s]" }
Get-Content run_err.txt -Encoding UTF8 | Select-Object -Last $Lines
