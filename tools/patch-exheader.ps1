<#
.SYNOPSIS
  Adds bgftpd to the Home Menu's dependency list so Luma3DS starts it at boot.

.DESCRIPTION
  Takes the Home Menu's decrypted extended header (dumped from your own console
  with GodMode9), appends bgftpd's title ID to its list of required system
  modules, and writes the result to
      <OutDir>\luma\titles\<HOME MENU TITLE ID>\exheader.bin
  Copy the resulting "luma" folder to the root of the SD card.

  Nothing on the console's internal storage is modified: Luma applies this file
  at boot only while it is on the SD card and "Enable game patching" is on.

.EXAMPLE
  .\patch-exheader.ps1 -Exheader D:\gm9\out\extheader.bin -OutDir D:\
#>
param(
    [Parameter(Mandatory = $true)][string]$Exheader,
    [string]$OutDir = "."
)

$ErrorActionPreference = "Stop"

$ModuleTid   = [UInt64]0x00040130000F7D02
$DepOffset   = 0x40      # SCI dependency list: 48 little-endian u64 title IDs
$DepCount    = 48
$TidOffset   = 0x200     # ACI program ID

$bytes = [System.IO.File]::ReadAllBytes((Resolve-Path $Exheader))
if ($bytes.Length -ne 0x400 -and $bytes.Length -ne 0x800) {
    throw "Unexpected size $($bytes.Length) bytes. A decrypted extended header is 1024 or 2048 bytes."
}

$tid = [BitConverter]::ToUInt64($bytes, $TidOffset)
$tidHigh = [UInt32]($tid -shr 32)
if ($tidHigh -ne 0x00040030) {
    throw ("This doesn't look like the Home Menu's header (title ID {0:X16}). Is it decrypted, and from the right title?" -f $tid)
}

$slot = -1
for ($i = 0; $i -lt $DepCount; $i++) {
    $dep = [BitConverter]::ToUInt64($bytes, $DepOffset + 8 * $i)
    if ($dep -eq $ModuleTid) {
        Write-Host "bgftpd is already in the dependency list; writing the file unchanged."
        $slot = -2
        break
    }
    if ($dep -eq 0) { $slot = $i; break }
    if ((($dep -shr 32) -band 0xFFFFFFFF) -ne 0x00040130) {
        throw ("Dependency {0} is {1:X16}, which isn't a system module. The file is probably still encrypted." -f $i, $dep)
    }
}
if ($slot -eq -1) { throw "The dependency list is full (48 entries)." }

if ($slot -ge 0) {
    [BitConverter]::GetBytes($ModuleTid).CopyTo($bytes, $DepOffset + 8 * $slot)
    Write-Host ("Added {0:X16} as dependency #{1}." -f $ModuleTid, $slot)
}

$dir = Join-Path $OutDir ("luma\titles\{0:X16}" -f $tid)
New-Item -ItemType Directory -Force -Path $dir | Out-Null
$out = Join-Path $dir "exheader.bin"
[System.IO.File]::WriteAllBytes($out, $bytes)
Write-Host "Wrote $out"
