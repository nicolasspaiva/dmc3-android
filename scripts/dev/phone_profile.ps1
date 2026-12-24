# Mede o desempenho no celular: (opcional) instala o APK, roda o roteiro até a luta da Missão 1 com uma pasta de save de
# teste vazia (o save do usuário não é tocado), puxa o log e mostra o relatório de 2 em 2 s. Limpa o env.txt no fim.
# Uso: scripts\dev\phone_profile.ps1 [-Apk <apk>] [-Seconds 80] [-Serial <adb>] [-Tag nome] [-Extra 'VAR=valor;VAR2=valor']
param([string]$Apk = '', [int]$Seconds = 80, [string]$Serial = '', [string]$Tag = 'perfil', [string]$Extra = '')
$sdk = if ($env:ANDROID_HOME) { $env:ANDROID_HOME } else { "$env:LOCALAPPDATA\Android\Sdk" }
$adb = "$sdk\platform-tools\adb.exe"
$s = @(); if ($Serial) { $s = @('-s', $Serial) }
$d = '/sdcard/DMC3'
$out = Join-Path $env:TEMP "dmc3_log_$Tag.txt"
if ($Apk) { & $adb @s install -r $Apk | Select-Object -Last 1 }
& $adb @s shell am force-stop org.dmc3port
& $adb @s shell "rm -rf $d/saves_test; mkdir -p $d/saves_test"
$script = (Get-Content "$PSScriptRoot\mission_script.txt" -Raw).Trim()
$envText = "DMC3_SAVE_DIR=$d/saves_test`nDMC3_INPUT_SCRIPT=$script"
foreach ($e in ($Extra -split ';' | Where-Object { $_ })) { $envText += "`n$e" }
$envFile = Join-Path $env:TEMP 'dmc3_env.txt'
Set-Content -Encoding ascii $envFile $envText
& $adb @s push $envFile "$d/env.txt" | Out-Null
try {
    & $adb @s shell am start -n org.dmc3port/.DMC3Activity | Out-Null
    Start-Sleep $Seconds
} finally {
    # sempre tira o roteiro de teste, senão o próximo jogo do usuário abriria com ele
    & $adb @s shell am force-stop org.dmc3port
    & $adb @s shell "rm -f $d/env.txt; rm -rf $d/saves_test"
}
& $adb @s pull "$d/dmc3_log.txt" $out | Out-Null
Get-Content $out -Encoding UTF8 | Select-String '\[gpu\] quadro|evento' | ForEach-Object {
    $_.Line -replace '^\[gpu\] quadro (\d+): \d+ draws \((\d+) indexados, (\d+) UP\).*?; ([\d.]+) quadros/s, (\d+) pulados; por quadro: ', '$1 i$2 up$3 $4fps pulados=$5 ' }
