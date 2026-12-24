# Run from an x64 Visual Studio developer PowerShell.
param(
    [string]$Output = 'build/BodyFluidsMotion',
    [string]$Dependencies = 'build/Dev-Fast/vcpkg_installed/x64-windows-static-md-release/include'
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$include = (Resolve-Path -LiteralPath $Dependencies).Path
$outPath = (New-Item -ItemType Directory -Force -Path $Output).FullName
Push-Location $outPath
try {
    & cl.exe /nologo /std:c++20 /EHsc /W4 /WX /O2 /DNOMINMAX "/I$repo/src" "/I$repo/features/Body Fluids/Shaders" "/external:I$include" /external:W0 (Join-Path $PSScriptRoot 'Motion.cpp') /Fe:Motion.exe
    if ($LASTEXITCODE -ne 0) { throw 'Motion fixture failed to build.' }
    & (Join-Path $outPath 'Motion.exe') (Join-Path $outPath 'motion.csv') | Tee-Object -FilePath motion.txt
    if ($LASTEXITCODE -ne 0) { throw "Motion fixture failed with code $LASTEXITCODE." }
} finally {
    Pop-Location
}
