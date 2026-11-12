# Downloads the WinFsp MSI and extracts its SDK (headers + import libraries)
# into native/third_party/winfsp WITHOUT installing anything on the machine.
# Needed for building only; running panfs.exe requires WinFsp to be installed.
param(
  [string]$Version = "2.1.25156",
  [string]$Tag = "v2.1"
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dest = Join-Path $root "native\third_party\winfsp"
if (Test-Path (Join-Path $dest "inc\winfsp\winfsp.h")) {
  Write-Host "WinFsp SDK already present: $dest"
  exit 0
}
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("winfsp-sdk-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
$msi = Join-Path $tmp "winfsp.msi"
$url = "https://github.com/winfsp/winfsp/releases/download/$Tag/winfsp-$Version.msi"
Write-Host "Downloading $url"
Invoke-WebRequest -Uri $url -OutFile $msi
# Administrative install = plain extraction, no elevation, no driver install.
$extract = Join-Path $tmp "x"
$p = Start-Process msiexec.exe -ArgumentList "/a", "`"$msi`"", "/qn", "TARGETDIR=`"$extract`"" -Wait -PassThru
if ($p.ExitCode -ne 0) { throw "msiexec failed with exit code $($p.ExitCode)" }
$sdk = Get-ChildItem -Path $extract -Recurse -Filter winfsp.h | Select-Object -First 1
if (-not $sdk) { throw "winfsp.h not found in the extracted MSI" }
$base = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $sdk.FullName))
New-Item -ItemType Directory -Force -Path $dest | Out-Null
Copy-Item -Recurse -Force (Join-Path $base "inc") $dest
Copy-Item -Recurse -Force (Join-Path $base "lib") $dest
Copy-Item -Force (Join-Path $base "License.txt") $dest -ErrorAction SilentlyContinue
Remove-Item -Recurse -Force $tmp
Write-Host "WinFsp SDK extracted to $dest"
