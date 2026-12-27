# juiced2-nx: runs one of the tools/rdc_*.py capture scripts inside qrenderdoc
param([string]$Script, [string]$In, [string]$Out, [int]$First = 0, [int]$Last = 1000000000, [int]$TimeoutS = 900)
$root = Split-Path -Parent $PSScriptRoot
$rdcDir = if ($env:RENDERDOC_DIR) { $env:RENDERDOC_DIR } else { "$env:USERPROFILE\Documents\recomps\renderdoc" }
New-Item -ItemType Directory -Force $Out | Out-Null
$env:RDC_IN = $In
$env:RDC_OUT = $Out
$env:RDC_FIRST = "$First"
$env:RDC_LAST = "$Last"
$q = Start-Process -FilePath (Join-Path $rdcDir "qrenderdoc.exe") `
     -ArgumentList @("--python", "`"$(Join-Path $root "tools\$Script")`"") -PassThru -WindowStyle Minimized
$deadline = (Get-Date).AddSeconds($TimeoutS)
while ((Get-Date) -lt $deadline -and -not $q.HasExited) { Start-Sleep -Seconds 2 }
if (-not $q.HasExited) { Stop-Process -Id $q.Id -Force; Write-Output "timed out after $TimeoutS s" }
else { Write-Output "qrenderdoc exited with $($q.ExitCode)" }
Get-ChildItem $Out | Select-Object Name, Length
