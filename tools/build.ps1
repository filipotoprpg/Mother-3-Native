# build.ps1 — one entry point for building Mother3Recomp (humans and agents).
#
#   .\tools\build.ps1                          # incremental build, EN target
#   .\tools\build.ps1 -Target Mother3Recomp    # JP target
#   .\tools\build.ps1 -Regen                   # regenerate recompiled C first
#                                              # (needed after game.toml changes,
#                                              #  e.g. [[code_copy]], [[mod_function_hook]])
#
# Puts MSYS2 mingw64 on PATH (cc1plus/windres fail silently without its DLLs)
# and repairs TEMP if it points somewhere unwritable (e.g. C:\Windows).
param(
    [ValidateSet("Mother3RecompEN", "Mother3Recomp", "Mother3RecompPTBR")]
    [string]$Target = "Mother3RecompEN",
    [switch]$Regen,
    [string]$Mingw = "C:\msys64\mingw64\bin"
)
$ErrorActionPreference = "Stop"
$configure = $false
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root

if (-not ($env:Path -split ";" | Where-Object { $_ -ieq $Mingw })) {
    $env:Path = "$Mingw;" + $env:Path
}
if (-not $env:TEMP -or $env:TEMP -ieq "C:\Windows" -or -not (Test-Path $env:TEMP)) {
    $env:TEMP = Join-Path $env:LOCALAPPDATA "Temp"
    $env:TMP = $env:TEMP
}

if (-not (Test-Path "build\build.ninja")) {
    cmake -S . -B build -G Ninja
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
}

if ($Regen) {
    $v = @{ "Mother3RecompEN" = @("mother3en", "roms\mother3_en.gba");
            "Mother3Recomp"   = @("mother3",   "roms\mother3_jpn.gba");
            "Mother3RecompPTBR" = @("mother3ptbr", "roms\mother3_ptbr.gba") }[$Target]
    cmake --build build --target gba_recompile
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    $recomp = Join-Path $root "build\gbarecomp_build\gba_recompile.exe"
    # The BIOS's own C, once (a clean checkout has only the empty stub: without
    # this step the BIOS is interpreted). CMake picks it up on a new configure.
    $bios = Join-Path $root "gbarecomp\bios\gba_bios.bin"
    if ((Test-Path $bios) -and -not (Test-Path "gbarecomp\src\runtime\generated_bios\bios_recompiled.cpp")) {
        Push-Location (Join-Path $root "gbarecomp")
        try { & $recomp --bios bios\gba_bios.bin --config bios\gba_bios.toml } finally { Pop-Location }
        if ($LASTEXITCODE) { exit $LASTEXITCODE }
        $configure = $true
    }
    # The Portuguese target carries the three languages (Language): the other
    # two games are converted beside it and only what differs is added.
    if ($Target -eq "Mother3RecompPTBR") {
        foreach ($l in @(@("en", "mother3en", "roms\mother3_en.gba"), @("ja", "mother3", "roms\mother3_jpn.gba"))) {
            $o = Join-Path $root "build\languages\$($l[0])"
            New-Item -ItemType Directory -Force $o | Out-Null
            Push-Location (Join-Path $root "variants\$($l[1])")
            try {
                & $recomp --rom $l[2] `
                    --config game.toml --config ..\port_hooks.toml --config symbols\mother3_jpn.toml `
                    --symbols symbols\imported_symbols.tsv `
                    --data-symbols symbols\imported_data_symbols.tsv `
                    --out $o --output-prefix "$($l[0])_" --max-functions 65536
                if ($LASTEXITCODE) { exit $LASTEXITCODE }
            } finally { Pop-Location }
        }
    }
    Push-Location (Join-Path $root "variants\$($v[0])")
    try {
        & $recomp --rom $v[1] `
            --config game.toml --config ..\port_hooks.toml --config symbols\mother3_jpn.toml `
            --symbols symbols\imported_symbols.tsv `
            --data-symbols symbols\imported_data_symbols.tsv `
            --out generated --max-functions 65536
        if ($LASTEXITCODE) { exit $LASTEXITCODE }
        if ($Target -eq "Mother3RecompPTBR") {
            python (Join-Path $root "tools\share_languages.py") generated `
                "en=$root\build\languages\en" "ja=$root\build\languages\ja"
            if ($LASTEXITCODE) { exit $LASTEXITCODE }
        }
        # Overlay-slot variants (slots\*.toml): one routine copied into a RAM
        # slot shared with others, each recompiled at the slot's addresses
        # under its own prefix (see slots\*.toml and gbarecomp
        # runtime_register_overlay_variant).
        foreach ($slot in (Get-ChildItem slots -Filter *.toml -ErrorAction SilentlyContinue)) {
            & $recomp --rom $v[1] --config $slot.FullName --out generated `
                --output-prefix "m3$($slot.BaseName -replace '^hblank', 'hbl')_" `
                --max-functions 64 --codegen-shards 2 --no-symbol-map
            if ($LASTEXITCODE) { exit $LASTEXITCODE }
        }
    } finally { Pop-Location }
}

if ($configure) { cmake -S . -B build; if ($LASTEXITCODE) { exit $LASTEXITCODE } }
cmake --build build --target $Target
exit $LASTEXITCODE
