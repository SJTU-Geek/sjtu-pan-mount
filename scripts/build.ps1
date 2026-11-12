# Builds panfs.exe (Release, x64) and copies it to dist/.
# Requirements: Visual Studio 2022 Build Tools (C++), CMake 3.20+.
param(
  [string]$BuildDir = "",
  [switch]$SkipTests
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root "build" }

& (Join-Path $PSScriptRoot "fetch-winfsp-sdk.ps1")

cmake -S (Join-Path $root "native") -B $BuildDir -A x64
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
cmake --build $BuildDir --config Release
if ($LASTEXITCODE -ne 0) { throw "build failed" }
if (-not $SkipTests) {
  ctest --test-dir $BuildDir -C Release --output-on-failure
  if ($LASTEXITCODE -ne 0) { throw "tests failed" }
}

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path $dist | Out-Null
Copy-Item -Force (Join-Path $BuildDir "Release\panfs.exe") $dist
Copy-Item -Force (Join-Path $root "LICENSE") (Join-Path $dist "LICENSE.txt")
Write-Host "Built $dist\panfs.exe"
