<#
build.ps1 -- makes "Instalar MOTHER 3.exe" (one file).

  -Game    a working folder of the game: its images, DLLs and game.toml are used
  -Exe     the players' build of the game (default: build\Mother3RecompPTBR.exe)
  -Patch   the PT-BR patch, mother3.ups
  -PatchEn the English patch v1.3, mother3.ups
  -Out     the installer to write

What goes inside is the list in pack.py: never a ROM, a BIOS, a save or a log.
#>
param(
  [Parameter(Mandatory = $true)][string]$Game,
  [Parameter(Mandatory = $true)][string]$Patch,
  [Parameter(Mandatory = $true)][string]$PatchEn,
  [Parameter(Mandatory = $true)][string]$Out,
  [string]$Exe,
  [switch]$KeepPayload,   # only the installer's own code changed
  [string]$Work = (Join-Path $env:TEMP 'm3_installer')
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
if (-not $Exe) { $Exe = Join-Path $root 'build\Mother3RecompPTBR.exe' }
# one version for the game and its installer (the file VERSION)
$version = (Get-Content (Join-Path $root 'VERSION') -TotalCount 1).Trim()
$inside = (Get-Item $Exe).VersionInfo.ProductVersion
if ($inside -ne $version) { throw "the game says it is $inside, VERSION says $version : build the game again" }
$env:PATH = 'C:\msys64\mingw64\bin;' + $env:PATH
New-Item -ItemType Directory -Force $Work, (Split-Path -Parent $Out) | Out-Null
if (-not $KeepPayload) { python (Join-Path $PSScriptRoot 'pack.py') $Exe $Game $Patch $PatchEn (Join-Path $Work 'payload.xz') } else { $global:LASTEXITCODE = 0 }
if ($LASTEXITCODE -ne 0) { throw 'pack.py failed' }
Copy-Item (Join-Path $root 'variants\mother3ptbr\launcher\icon.ico') (Join-Path $Work 'icon.ico') -Force
# the logo, cut from the title picture (manifest.ini: region of title_logo)
ffmpeg -y -loglevel error -i (Join-Path $Game 'assets\hd\boot\08_title.png') -vf 'crop=1105:283:398:250' (Join-Path $Work 'logo.png')
if ($LASTEXITCODE -ne 0) { throw 'the logo could not be cut' }
# the window's letters: the port's menu font, from the ROMs of variants\
python (Join-Path $PSScriptRoot 'font.py') (Join-Path $root 'variants\mother3ptbr\roms\mother3_ptbr.gba') (Join-Path $root 'variants\mother3\roms\mother3_jpn.gba') (Join-Path $Work 'font.bin')
if ($LASTEXITCODE -ne 0) { throw 'font.py failed' }
foreach ($f in 'installer.rc', 'resource.h', 'installer.manifest', 'installer.cpp') { Copy-Item (Join-Path $PSScriptRoot $f) $Work -Force }
$rc = Join-Path $Work 'installer.rc'
$text = [IO.File]::ReadAllText($rc).Replace('@VERSION_COMMAS@', $version.Replace('.', ',')).Replace('@VERSION@', $version)
[IO.File]::WriteAllText($rc, $text)
Push-Location $Work
try {
  windres -c 65001 installer.rc -O coff -o res.o
  if ($LASTEXITCODE -ne 0) { throw 'windres failed' }
  g++ -std=c++17 -O2 -Wall -Wextra -municode -mwindows -static -s installer.cpp res.o -o installer.exe `
      -lgdiplus -lole32 -luuid -lshell32 -lshlwapi -lgdi32 -llzma
  if ($LASTEXITCODE -ne 0) { throw 'g++ failed' }
} finally { Pop-Location }
Copy-Item (Join-Path $Work 'installer.exe') $Out -Force
$h = (Get-FileHash $Out -Algorithm SHA256).Hash
"{0} {3}: {1:N1} MB, SHA-256 {2}" -f (Split-Path -Leaf $Out), ((Get-Item $Out).Length / 1MB), $h.Substring(0, 12), $version