# Builds panfs.exe (Release, x64) and copies it to dist/.
# Requirements: Visual Studio Build Tools (C++), CMake 3.20+.
param(
  [string]$BuildDir = "",
  [switch]$SkipTests
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $BuildDir) { $BuildDir = Join-Path $root "build" }

# Use an installed WinFsp (Developer feature: inc/ + lib/) when it already
# provides the headers and import library; only download the SDK otherwise.
$installedSdk = @("${env:ProgramFiles(x86)}\WinFsp", "$env:ProgramFiles\WinFsp") |
  Where-Object { $_ -and (Test-Path (Join-Path $_ "inc\winfsp\winfsp.h")) -and
                         (Test-Path (Join-Path $_ "lib\winfsp-x64.lib")) } |
  Select-Object -First 1
if ($installedSdk) {
  Write-Host "Using installed WinFsp SDK: $installedSdk"
} else {
  & (Join-Path $PSScriptRoot "fetch-winfsp-sdk.ps1")
}

# Prefer the CMake bundled with Visual Studio (vswhere, prereleases included):
# PATH cmake may predate the installed VS and fall back to a generator without
# platform support (NMake), which rejects -A x64.
$cmake = "cmake"
$ctest = "ctest"
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
  $vs = & $vswhere -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath |
    Select-Object -First 1
  if ($vs) {
    $vsCMake = Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if (Test-Path $vsCMake) {
      Write-Host "Using Visual Studio's CMake: $vsCMake"
      $cmake = $vsCMake
      $ctest = Join-Path (Split-Path -Parent $vsCMake) "ctest.exe"
    }
  }
}

& $cmake -S (Join-Path $root "native") -B $BuildDir -A x64
if ($LASTEXITCODE -ne 0) {
  # A cache left by another generator (e.g. a failed run of PATH cmake without
  # VS) poisons reconfiguration; clear it and retry once.
  if (Test-Path (Join-Path $BuildDir "CMakeCache.txt")) {
    Write-Host "Clearing stale CMake cache in $BuildDir and retrying"
    Remove-Item -Force (Join-Path $BuildDir "CMakeCache.txt")
    Remove-Item -Recurse -Force (Join-Path $BuildDir "CMakeFiles") -ErrorAction SilentlyContinue
    & $cmake -S (Join-Path $root "native") -B $BuildDir -A x64
  }
  if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
}
& $cmake --build $BuildDir --config Release
if ($LASTEXITCODE -ne 0) { throw "build failed" }
if (-not $SkipTests) {
  & $ctest --test-dir $BuildDir -C Release --output-on-failure
  if ($LASTEXITCODE -ne 0) { throw "tests failed" }
}

$dist = Join-Path $root "dist"
New-Item -ItemType Directory -Force -Path $dist | Out-Null
Copy-Item -Force (Join-Path $BuildDir "Release\panfs.exe") $dist
Copy-Item -Force (Join-Path $root "LICENSE") (Join-Path $dist "LICENSE.txt")
Write-Host "Built $dist\panfs.exe"
