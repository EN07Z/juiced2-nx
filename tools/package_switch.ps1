# juiced2-nx: the Switch console package builder
param([string]$Name = "package", [string]$Build = "app\out\switch", [string]$Notes = "", [string]$GameRoot = "",
      [string]$Dlc = "", [switch]$FourCore, [string]$Guard = "", [string]$OutDir = "")
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$free = (Get-PSDrive C).Free / 1GB
if ($free -lt 2) { throw ("C: has {0:N1} GB free: not packaging" -f $free) }
$b = Join-Path $root $Build
$nro = Join-Path $b "renut.nro"
$elf = Join-Path $b "renut"
if (-not (Test-Path $nro)) { throw "no NRO at $nro" }
$stamp = Get-Date -Format "yyyy-MM-dd_HHmm"
$out = if ($OutDir) { $OutDir } else { Join-Path (Split-Path -Parent $root) "out\${stamp}_$Name" }
$sd = Join-Path $out "COPY_TO_SD_switch_juiced2-nx"
New-Item -ItemType Directory -Force $sd, (Join-Path $sd "configs"), (Join-Path $sd "game_root") | Out-Null
Copy-Item $nro (Join-Path $sd "juiced2-nx.nro")
$dist = Join-Path $root "dist\switch\juiced2-nx"
$builtin = Select-String -Path (Join-Path $b "CMakeCache.txt") -Pattern "^JUICED2_BUILTIN_CONFIG:BOOL=ON" -Quiet
Copy-Item (Join-Path $dist "renut.toml") (Join-Path $sd $(if ($builtin) { "juiced2.toml" } else { "renut.toml" }))
Copy-Item (Join-Path $dist "renut.toml"), (Join-Path $dist "renut_play.toml"), (Join-Path $dist "renut_ab.toml") (Join-Path $sd "configs")
$extraConfigs = Get-ChildItem (Join-Path $dist "configs\*.toml") -ErrorAction SilentlyContinue
if ($extraConfigs) { Copy-Item $extraConfigs (Join-Path $sd "configs") }
$cache = Join-Path $root "out\deko3d_shaders\deko3d_shaders.bin"
if (Test-Path $cache) { Copy-Item $cache $sd }
if ($Guard) {
    $g = Join-Path $root $Guard
    if (-not (Test-Path (Join-Path $g "renut.nro"))) { throw "no guard NRO at $g" }
    $gcache = Join-Path $g "CMakeCache.txt"
    if ((Test-Path $gcache) -and -not (Select-String -Path $gcache -Pattern '^SASRT_HOT_GUARD_FORMS:BOOL=(ON|1|TRUE|YES|Y)$' -Quiet)) {
        throw "$g was not built with the guard forms (SASRT_HOT_GUARD_FORMS): not a guard NRO"
    }
    Copy-Item (Join-Path $g "renut.nro") (Join-Path $sd "juiced2-nx-guard.nro")
    if (Test-Path (Join-Path $g "renut")) { Copy-Item (Join-Path $g "renut") (Join-Path $out "juiced2-nx-guard.elf") }
}
if ($GameRoot) {
    $need = ((Get-ChildItem $GameRoot -Recurse -File | Measure-Object -Sum Length).Sum + 1GB) / 1GB
    if ((Get-PSDrive C).Free / 1GB -lt $need) { throw ("C: has too little space for the game files ({0:N1} GB needed)" -f $need) }
    & robocopy $GameRoot (Join-Path $sd "game_root") /E /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "robocopy of the game files failed ($LASTEXITCODE)" }
} else {
    Set-Content -Path (Join-Path $sd "game_root\PUT_YOUR_GAME_FILES_HERE.txt") -Encoding ascii -Value `
        "Extract your own Juiced 2: Hot Import Nights disc (and TU1 default.xexp alongside default.xex) here (README.txt)."
}
if ($Dlc) {
    New-Item -ItemType Directory -Force (Join-Path $sd "dlc") | Out-Null
    Copy-Item (Join-Path $Dlc "*") (Join-Path $sd "dlc") -Force
}
if (Test-Path $elf) { Copy-Item $elf (Join-Path $out "juiced2-nx.elf") }
Copy-Item (Join-Path $root "dist\switch\README.txt") $out
if ($Notes) { Copy-Item $Notes (Join-Path $out "PACKAGE_NOTES.txt") }
Push-Location $root
try {
    $sha = (& git rev-parse --short=12 HEAD).Trim()
    & git archive --format=tar.gz -o (Join-Path $out "source_$sha.tgz") HEAD
} finally { Pop-Location }
$md5 = (Get-FileHash -Algorithm MD5 (Join-Path $sd "juiced2-nx.nro")).Hash.ToLower()
Write-Output "package: $out"
Write-Output ("NRO {0:N1} MB, md5 {1}; commit {2}" -f ((Get-Item (Join-Path $sd "juiced2-nx.nro")).Length / 1MB), $md5, $sha)
Get-ChildItem -Recurse $out | Where-Object { -not $_.PSIsContainer } | Select-Object FullName, Length | Format-Table -AutoSize
