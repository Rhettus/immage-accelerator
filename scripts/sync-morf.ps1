# Resync the vendored copy of morfBeacon under third_party/morf/beacon
# from the neighboring source checkout.
#
# Default source: the project parent directory (e.g. 01-Travail/).
# Override: $env:MORF_SRC_BASE = "C:\path\to\checkouts"
$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot        # project root
$srcBase = if ($env:MORF_SRC_BASE) { $env:MORF_SRC_BASE } else { Split-Path -Parent $root }

function Sync-One($name, $srcDir, $dstDir) {
    if (-not (Test-Path $srcDir)) {
        Write-Error "Source not found for ${name}: $srcDir (set MORF_SRC_BASE if elsewhere)"
    }
    Remove-Item -Recurse -Force "$dstDir\include", "$dstDir\src" -ErrorAction SilentlyContinue
    Copy-Item -Recurse "$srcDir\include" "$dstDir\include"
    Copy-Item -Recurse "$srcDir\src"     "$dstDir\src"
    Copy-Item "$srcDir\VERSION" "$dstDir\VERSION"
    $v = (Get-Content "$dstDir\VERSION" -First 1).Trim()
    Write-Output "OK  $name  (version $v)"
}

# morfPhoto vendors only morfBeacon. The source checkout may be named
# morfBeacon or morfBeacon_travail; use the first one found.
$beaconSrc = if (Test-Path "$srcBase\morfBeacon") { "$srcBase\morfBeacon" } else { "$srcBase\morfBeacon_travail" }

Sync-One "morfBeacon" $beaconSrc "$root\third_party\morf\beacon"

# Deployment core (morfdeploy): Python package; its source of truth is the dedicated
# morfDeploy checkout. Temporarily fall back to morfTools\lib\morfdeploy until
# all projects have migrated.
$deploySrc = $null; $deployVer = $null
if     (Test-Path "$srcBase\morfDeploy\morfdeploy")         { $deploySrc = "$srcBase\morfDeploy\morfdeploy";         $deployVer = "$srcBase\morfDeploy\VERSION" }
elseif (Test-Path "$srcBase\morfDeploy_travail\morfdeploy") { $deploySrc = "$srcBase\morfDeploy_travail\morfdeploy"; $deployVer = "$srcBase\morfDeploy_travail\VERSION" }
elseif (Test-Path "$srcBase\morfTools\lib\morfdeploy")         { $deploySrc = "$srcBase\morfTools\lib\morfdeploy" }
elseif (Test-Path "$srcBase\morfTools_travail\lib\morfdeploy") { $deploySrc = "$srcBase\morfTools_travail\lib\morfdeploy" }

$deployDst = "$root\third_party\morf\morfdeploy"
if ($deploySrc -and (Test-Path $deploySrc)) {
    Remove-Item -Recurse -Force $deployDst -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Force $deployDst | Out-Null
    Copy-Item -Recurse "$deploySrc\*" $deployDst
    Get-ChildItem -Recurse -Force -Directory $deployDst | Where-Object Name -eq "__pycache__" | Remove-Item -Recurse -Force
    if ($deployVer -and (Test-Path $deployVer)) { Copy-Item $deployVer "$deployDst\VERSION" }
    Write-Output "OK  morfdeploy"
} else {
    Write-Error "Source not found for morfdeploy (morfDeploy or morfTools\lib\morfdeploy)"
}

Write-Output "Synchronization complete. The vendored CMakeLists is unchanged."
