param(
  [string]$EnvName = "s3touch",
  [string]$OutDir = "release",
  [switch]$NoBuild
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not $NoBuild) {
  pio run -t buildfs -e $EnvName
  pio run -e $EnvName
}

pio run -t merge -e $EnvName

$merged = Join-Path $root ".pio/build/$EnvName/firmware-merged.bin"
$app = Join-Path $root ".pio/build/$EnvName/firmware.bin"
$littlefs = Join-Path $root ".pio/build/$EnvName/littlefs.bin"
$elf = Join-Path $root ".pio/build/$EnvName/firmware.elf"
if (-not (Test-Path $merged)) {
  throw "Expected merged image not found: $merged"
}
if (-not (Test-Path $app)) {
  throw "Expected app image not found: $app"
}
if (-not (Test-Path $littlefs)) {
  throw "Expected filesystem image not found: $littlefs"
}
if (-not (Test-Path $elf)) {
  throw "Expected firmware ELF not found: $elf"
}

$versionLine = Select-String -Path (Join-Path $root "platformio.ini") `
  -Pattern 'PLANE_RADAR_VERSION=\\?"([^"\\]+)' | Select-Object -First 1
if ($null -eq $versionLine -or $versionLine.Matches.Count -eq 0) {
  throw "Unable to determine PLANE_RADAR_VERSION from platformio.ini"
}
$version = $versionLine.Matches[0].Groups[1].Value
$symbolElf = Join-Path $root ".pio/build/$EnvName/firmware-$version.elf"
Copy-Item $elf $symbolElf -Force

$outAbsDir = Join-Path $root $OutDir
if (-not (Test-Path $outAbsDir)) {
  New-Item -ItemType Directory -Path $outAbsDir | Out-Null
}

function Write-Sha256File {
  param(
    [Parameter(Mandatory=$true)][string]$BinPath
  )

  $hash = (Get-FileHash -Algorithm SHA256 -Path $BinPath).Hash.ToLowerInvariant()
  $name = Split-Path -Leaf $BinPath
  $shaPath = "$BinPath.sha256"
  Set-Content -Path $shaPath -NoNewline -Value "$hash  $name"
  Write-Host "Wrote $shaPath"
}

$mergedOut = Join-Path $outAbsDir "plane-radar-$EnvName-merged.bin"
$appOut = Join-Path $outAbsDir "plane-radar-$EnvName-app.bin"
$littlefsOut = Join-Path $outAbsDir "plane-radar-$EnvName-littlefs.bin"

Copy-Item $merged $mergedOut -Force
Copy-Item $app $appOut -Force
Copy-Item $littlefs $littlefsOut -Force

Write-Sha256File -BinPath $mergedOut
Write-Sha256File -BinPath $appOut
Write-Sha256File -BinPath $littlefsOut

Write-Host "Wrote $mergedOut"
Write-Host "Wrote $appOut"
Write-Host "Wrote $littlefsOut"
Write-Host "Preserved matching core-dump symbols: $symbolElf"
Write-Host "Flash at offset 0x0 with chip ESP32-S3, 16MB flash."
Write-Host "OTA uses the app binary asset: $appOut"
Write-Host "Filesystem-only OTA (web/ assets) uses: $littlefsOut"