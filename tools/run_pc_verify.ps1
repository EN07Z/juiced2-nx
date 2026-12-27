# juiced2-nx: a PC verify run on Renut
param([int]$Seconds = 300, [string]$Name = "verify1", [int]$Every = 15, [string]$Script = "", [int]$Sticks = 0,
      [string]$Extra = "")
$root = Split-Path -Parent $PSScriptRoot
$cache = Join-Path $root "app\out\pc\CMakeCache.txt"
if ((Test-Path $cache) -and (Select-String -Path $cache -Pattern '^SASRT_HOT_GUARD_FORMS:BOOL=(OFF|0|FALSE|NO|N)$' -Quiet)) {
    Write-Output "app\out\pc has no guard forms (SASRT_HOT_GUARD_FORMS OFF)"
    exit 2
}
if ((Test-Path $cache) -and (Select-String -Path $cache -Pattern '^SASRT_HOT_IN_PLACE:BOOL=(ON|1|TRUE|YES|Y)$' -Quiet)) {
    Write-Output "app\out\pc has the copies in place (SASRT_HOT_IN_PLACE ON)"
    exit 2
}
$runKeys = "--banjo_cpu_verify=true --banjo_hot_guard_calls=4000 --banjo_hot_guard_period=1"
if ($Extra) { $runKeys += " $Extra" }
if ($Script) { $runKeys += " --input_script=$Script" }
if ($Sticks -gt 0) { $runKeys += " --input_script_sticks=$Sticks" }
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root "tools\run_pc.ps1") -Seconds $Seconds -Name $Name -Every $Every -Visible -Extra $runKeys
