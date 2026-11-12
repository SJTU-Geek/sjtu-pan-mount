# Exercises file semantics on a mounted drive through the regular Win32 / .NET APIs.
# Everything happens inside a fresh "panfs-smoke-<time>" folder that is removed at the end,
# so it is also safe to run against a real cloud drive.
#
#   powershell -ExecutionPolicy Bypass -File scripts\smoke-test.ps1 -Drive J:
#
# Keep this file ASCII-only: Windows PowerShell 5.1 reads BOM-less scripts as ANSI.
param(
  [Parameter(Mandatory = $true)][string]$Drive,
  [int]$ManyFiles = 300
)
$ErrorActionPreference = 'Stop'
$Drive = $Drive.TrimEnd('\')
$root = Join-Path "$Drive\" ('panfs-smoke-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$script:failed = 0
$script:passed = 0

function Check([string]$name, [scriptblock]$body) {
  try {
    $r = & $body
    if ($r -is [bool] -and -not $r) { throw 'condition is false' }
    $script:passed++
    Write-Host "ok    $name"
  } catch {
    $script:failed++
    Write-Host "FAIL  $name : $($_.Exception.Message)" -ForegroundColor Red
  }
}

# Passes when $body throws an exception whose type name or message matches $pattern.
function CheckThrows([string]$name, [string]$pattern, [scriptblock]$body) {
  try {
    & $body | Out-Null
  } catch {
    $e = $_.Exception
    while ($e.InnerException) { $e = $e.InnerException }
    $text = $e.GetType().Name + ': ' + $e.Message
    if ($text -match $pattern) {
      $script:passed++
      Write-Host "ok    $name ($($e.GetType().Name))"
    } else {
      $script:failed++
      Write-Host "FAIL  $name : unexpected error $text" -ForegroundColor Red
    }
    return
  }
  $script:failed++
  Write-Host "FAIL  $name : no error raised" -ForegroundColor Red
}

function RandomBytes([int]$n, [int]$seed) {
  $b = New-Object byte[] $n
  (New-Object System.Random $seed).NextBytes($b)
  return , $b
}

function SameBytes([byte[]]$a, [byte[]]$b) {
  if ($a.Length -ne $b.Length) { return $false }
  for ($i = 0; $i -lt $a.Length; $i++) { if ($a[$i] -ne $b[$i]) { return $false } }
  return $true
}

function ReadAt([string]$path, [long]$offset, [int]$count) {
  $fs = [IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
  try {
    [void]$fs.Seek($offset, 'Begin')
    $buf = New-Object byte[] $count
    $got = 0
    while ($got -lt $count) {
      $n = $fs.Read($buf, $got, $count - $got)
      if ($n -eq 0) { break }
      $got += $n
    }
    if ($got -lt $count) { $buf = $buf[0..($got - 1)] }
    return , $buf
  } finally { $fs.Dispose() }
}

function Slice([byte[]]$a, [long]$offset, [int]$count) {
  $out = New-Object byte[] $count
  [Array]::Copy($a, $offset, $out, 0, $count)
  return , $out
}

Write-Host "Testing $root"
$drv = New-Object IO.DriveInfo $Drive
Check 'volume reports size and format' { $drv.TotalSize -gt 0 -and $drv.DriveFormat.Length -gt 0 }
Check 'root is listable' { @(Get-ChildItem "$Drive\" -Force).Count -ge 0 }

New-Item -ItemType Directory -Path $root | Out-Null
Check 'create directory' { Test-Path $root -PathType Container }
CheckThrows 'create existing directory fails' 'Exists|IOException' {
  [IO.Directory]::CreateDirectory($root) | Out-Null  # .NET treats this as success...
  New-Item -ItemType Directory -Path $root          # ...but New-Item must refuse
}

# ---- create / read / overwrite ------------------------------------------------
$small = Join-Path $root 'small.txt'
[IO.File]::WriteAllText($small, 'hello panfs')
Check 'write and read small file' { [IO.File]::ReadAllText($small) -eq 'hello panfs' }
[IO.File]::WriteAllText($small, 'short')
Check 'overwrite with shorter content' { [IO.File]::ReadAllText($small) -eq 'short' -and (Get-Item $small).Length -eq 5 }
[IO.File]::AppendAllText($small, '+tail')
Check 'append' { [IO.File]::ReadAllText($small) -eq 'short+tail' }
CheckThrows 'CreateNew on existing file fails' 'IOException|exists' {
  [IO.File]::Open($small, 'CreateNew').Dispose()
}
$empty = Join-Path $root 'empty.bin'
[IO.File]::WriteAllBytes($empty, (New-Object byte[] 0))
Check 'empty file' { (Get-Item $empty).Length -eq 0 -and ([IO.File]::ReadAllBytes($empty)).Length -eq 0 }

# ---- large file, partial reads and writes ---------------------------------------
$bigPath = Join-Path $root 'big.bin'
$big = RandomBytes (5 * 1MB + 123) 42
[IO.File]::WriteAllBytes($bigPath, $big)
Check 'large file round trip (5 MB)' { SameBytes ([IO.File]::ReadAllBytes($bigPath)) $big }
Check 'partial read in the middle' { SameBytes (ReadAt $bigPath (3MB + 5) 100) (Slice $big (3MB + 5) 100) }
Check 'partial read across a 1 MB boundary' { SameBytes (ReadAt $bigPath (2MB - 50) 100) (Slice $big (2MB - 50) 100) }
Check 'short read at end of file' { (ReadAt $bigPath ($big.Length - 10) 4096).Length -eq 10 }

$fs = [IO.File]::Open($bigPath, 'Open', 'ReadWrite', 'None')
try {
  [void]$fs.Seek(1MB + 100, 'Begin')
  $patch = [Text.Encoding]::ASCII.GetBytes('PATCHED!')
  $fs.Write($patch, 0, $patch.Length)
} finally { $fs.Dispose() }
[Array]::Copy($patch, 0, $big, 1MB + 100, $patch.Length)
Check 'write in the middle keeps the rest' { SameBytes ([IO.File]::ReadAllBytes($bigPath)) $big }

$fs = [IO.File]::Open($bigPath, 'Open', 'ReadWrite', 'None')
try { $fs.SetLength(1MB + 10); $fs.SetLength(1MB + 20) } finally { $fs.Dispose() }
$expect = New-Object byte[] (1MB + 20)
[Array]::Copy($big, 0, $expect, 0, 1MB + 10)
Check 'truncate then extend yields zeros' { SameBytes ([IO.File]::ReadAllBytes($bigPath)) $expect }

$fs = [IO.File]::Open($bigPath, 'Truncate', 'Write', 'None')
try { $fs.Write([byte[]](1, 2, 3), 0, 3) } finally { $fs.Dispose() }
Check 'open with truncate' { SameBytes ([IO.File]::ReadAllBytes($bigPath)) ([byte[]](1, 2, 3)) }

# ---- sharing ------------------------------------------------------------------
$shared = Join-Path $root 'shared.txt'
[IO.File]::WriteAllText($shared, 'abc')
$h1 = [IO.File]::Open($shared, 'Open', 'Read', 'ReadWrite')
$h2 = [IO.File]::Open($shared, 'Open', 'ReadWrite', 'ReadWrite')
try {
  $h2.Write([byte[]](0x58), 0, 1); $h2.Flush()
  $b = New-Object byte[] 3; [void]$h1.Read($b, 0, 3)
  Check 'second handle sees writes of the first' { [Text.Encoding]::ASCII.GetString($b) -eq 'Xbc' }
} finally { $h1.Dispose(); $h2.Dispose() }
$lock = [IO.File]::Open($shared, 'Open', 'ReadWrite', 'None')
try {
  CheckThrows 'share mode None blocks a second open' 'IOException|being used' { [IO.File]::OpenRead($shared).Dispose() }
} finally { $lock.Dispose() }

# ---- timestamps / attributes ------------------------------------------------------
Check 'set last write time' {
  $t = Get-Date '2020-01-02 03:04:05'
  (Get-Item $small).LastWriteTime = $t
  ((Get-Item $small).LastWriteTime - $t).Duration().TotalSeconds -lt 2
}

# ---- rename / move -------------------------------------------------------------
$a = Join-Path $root 'a.txt'; $b2 = Join-Path $root 'b.txt'
[IO.File]::WriteAllText($a, 'AAA'); [IO.File]::WriteAllText($b2, 'BBB')
CheckThrows 'rename onto existing file without replace fails' 'IOException|exists' { [IO.File]::Move($a, $b2) }
cmd /c "move /y `"$a`" `"$b2`"" | Out-Null
Check 'rename with replace (move /y)' { -not (Test-Path $a) -and [IO.File]::ReadAllText($b2) -eq 'AAA' }
Rename-Item $b2 'B.TXT'
Check 'case-only rename' { (Get-ChildItem $root -Filter 'b.txt').Name -ceq 'B.TXT' }

$sub = Join-Path $root 'sub'
New-Item -ItemType Directory -Path (Join-Path $sub 'deep') | Out-Null
[IO.File]::WriteAllText((Join-Path $sub 'deep\x.txt'), 'deep content')
Move-Item (Join-Path $root 'B.TXT') (Join-Path $sub 'moved.txt')
Check 'move file into another folder' { [IO.File]::ReadAllText((Join-Path $sub 'moved.txt')) -eq 'AAA' }
Rename-Item $sub 'sub2'
Check 'rename folder keeps contents' { [IO.File]::ReadAllText((Join-Path $root 'sub2\deep\x.txt')) -eq 'deep content' }
CheckThrows 'move folder into itself fails' 'IOException|denied|subdirectory|itself' {
  [IO.Directory]::Move((Join-Path $root 'sub2'), (Join-Path $root 'sub2\deep\inner'))
}

# Editor-style safe save: write a temp file, then replace the original.
$doc = Join-Path $root 'report.docx'
[IO.File]::WriteAllText($doc, 'version-1')
$tmp = Join-Path $root '~report.tmp'
[IO.File]::WriteAllText($tmp, 'version-2')
[IO.File]::Replace($tmp, $doc, [NullString]::Value)  # plain $null would be passed as ''
Check 'ReplaceFile safe save' { [IO.File]::ReadAllText($doc) -eq 'version-2' -and -not (Test-Path $tmp) }

# ---- delete --------------------------------------------------------------------
CheckThrows 'deleting a non-empty folder fails' 'IOException|not empty' { [IO.Directory]::Delete((Join-Path $root 'sub2'), $false) }
Remove-Item (Join-Path $root 'sub2') -Recurse
Check 'recursive delete' { -not (Test-Path (Join-Path $root 'sub2')) }
Remove-Item $small
Check 'delete file' { -not (Test-Path $small) }
$doc2 = Join-Path $root 'temp-delete-on-close.bin'
# Typed arguments: a bare 'DeleteOnClose' string would bind to the (..., bool useAsync) overload.
$fs = New-Object IO.FileStream $doc2, ([IO.FileMode]::Create), ([IO.FileAccess]::ReadWrite), ([IO.FileShare]::None), 4096, ([IO.FileOptions]::DeleteOnClose)
$fs.Write([byte[]](1, 2, 3), 0, 3); $fs.Dispose()
Check 'FILE_FLAG_DELETE_ON_CLOSE' { -not (Test-Path $doc2) }

# ---- errors ----------------------------------------------------------------------
CheckThrows 'open missing file' 'FileNotFound' { [IO.File]::OpenRead((Join-Path $root 'nope.txt')).Dispose() }
CheckThrows 'open file in missing folder' 'DirectoryNotFound' { [IO.File]::OpenRead((Join-Path $root 'nodir\nope.txt')).Dispose() }
CheckThrows 'create file under a file' 'DirectoryNotFound|IOException' { [IO.File]::WriteAllText((Join-Path $doc 'child.txt'), 'x') }

# ---- many files / enumeration paging ---------------------------------------------
$many = Join-Path $root 'many'
New-Item -ItemType Directory -Path $many | Out-Null
for ($i = 0; $i -lt $ManyFiles; $i++) {
  [IO.File]::WriteAllText((Join-Path $many ('file-{0:D4}-with-a-reasonably-long-name.txt' -f $i)), "content $i")
}
Check "enumerate $ManyFiles files" { @(Get-ChildItem $many).Count -eq $ManyFiles }
Check 'wildcard search' { @(Get-ChildItem $many -Filter 'file-01*').Count -eq [Math]::Min(100, [Math]::Max(0, $ManyFiles - 100)) }
$copy = Join-Path $root 'many-copy'
Copy-Item $many $copy -Recurse
Check 'copy folder tree' {
  @(Get-ChildItem $copy).Count -eq $ManyFiles -and
  [IO.File]::ReadAllText((Join-Path $copy 'file-0007-with-a-reasonably-long-name.txt')) -eq 'content 7'
}

# ---- cleanup -------------------------------------------------------------------------
Remove-Item $root -Recurse -Force
Check 'cleanup' { -not (Test-Path $root) }

Write-Host ''
Write-Host "passed: $script:passed  failed: $script:failed"
if ($script:failed -gt 0) { exit 1 }
