# Teste no PC até a luta da Missão 1, sem tutorial: pasta de save de teste vazia (ou cópia do save principal com
# -FromMainSave), entra em NEW GAME pelo roteiro de entrada e troca de estilo na luta. Capturas opcionais em x360\shots12.
# Uso: scripts\dev\mission_test.ps1 [-Seconds 75] [-Shots '2700,2800']
param([int]$Seconds = 75, [string]$Shots = '', [switch]$FromMainSave)
$root = Resolve-Path "$PSScriptRoot\..\.."
$sd = Join-Path $env:TEMP 'dmc3_saves_test'
Remove-Item -Recurse -Force $sd -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $sd | Out-Null
if ($FromMainSave) { Copy-Item -Recurse "$root\saves\SaveGame" $sd }   # padrão: pasta vazia (jogo novo)
$env:DMC3_SAVE_DIR = $sd
$env:DMC3_INPUT_SCRIPT = (Get-Content "$PSScriptRoot\mission_script.txt" -Raw).Trim()
$env:DMC3_SCREENSHOT = $Shots
$env:DMC3_SCREENSHOT_DIR = 'x360\shots12'
New-Item -ItemType Directory -Force "$root\x360\shots12" | Out-Null
& "$PSScriptRoot\iter.ps1" -Seconds $Seconds -Lines 9000 | Select-String 'error|crash\]|\[style\] Dante|evento missao' |
    Select-Object -First 20 | ForEach-Object { $_.Line }
