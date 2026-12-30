# Builds visuals.dll (engine module, native x64). Needs MSYS2 with the UCRT64 gcc, and the Vulkan SDK (for its headers).
#   build.ps1                               builds next to the source
#   build.ps1 -dst "C:\MHGURecomp\engine_modules"   also installs it there
#   build.ps1 -release                      without debug information
param([string]$dst = "", [switch]$release, [string]$gcc = "C:\msys64\ucrt64\bin")
if (-not $env:VULKAN_SDK) { Write-Error "VULKAN_SDK is not set: install the Vulkan SDK"; exit 1 }
$env:PATH = "$gcc;" + $env:PATH
Push-Location $PSScriptRoot
$symbols = if ($release) { "-s" } else { "-g" }
& gcc -O2 $symbols -Wall -Wextra -std=gnu11 -shared -static "-I$env:VULKAN_SDK/Include" -o visuals.dll visuals.c
$ok = $LASTEXITCODE -eq 0
Pop-Location
if (-not $ok) { exit 1 }
if ($dst) {
    New-Item -ItemType Directory -Force "$dst\visuals\grass" | Out-Null
    Copy-Item "$PSScriptRoot\visuals.dll" "$dst\visuals" -Force
    Copy-Item "$PSScriptRoot\grass\*.bin" "$dst\visuals\grass" -Force
    if (-not (Test-Path "$dst\visuals\visuals.ini")) { Copy-Item "$PSScriptRoot\visuals.ini" "$dst\visuals" }
    "installed; it loads only when $dst\enabled.txt has the line: visuals"
}
