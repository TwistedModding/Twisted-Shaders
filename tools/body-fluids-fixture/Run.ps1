[CmdletBinding()]
param(
    [string]$Output = (Join-Path ([System.IO.Path]::GetTempPath()) 'cs-body-fluids-fixture'),
    [ValidateRange(320, 3840)][int]$Width = 800,
    [ValidateRange(180, 2160)][int]$Height = 450,
    [ValidateSet(0, 1)][int]$LightRig = 0,
    [ValidateSet(0, 1)][int]$CameraRig = 0,
    [ValidateSet('curved', 'sphere', 'plate')][string]$ReferenceSurface = 'curved',
    [switch]$Hardware,
    [switch]$Handoff
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$outPath = (New-Item -ItemType Directory -Force -Path $Output).FullName
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$visualStudio = & $vswhere -latest -prerelease -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$visualStudio) { throw 'Visual Studio with C++ x64 build tools is required.' }

$devShell = Join-Path $visualStudio 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll'
Import-Module $devShell
Enter-VsDevShell -VsInstallPath $visualStudio -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64'
$sdk = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10/bin'
$fxc = Get-ChildItem -LiteralPath $sdk -Directory | Sort-Object { try { [version]$_.Name } catch { [version]'0.0' } } -Descending |
    ForEach-Object { Join-Path $_.FullName 'x64/fxc.exe' } | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (!$fxc) { throw 'A Windows SDK containing x64/fxc.exe is required.' }

$fixture = Join-Path $PSScriptRoot 'Fixture.hlsl'
$fluidShaders = Join-Path $root 'features/Body Fluids/Shaders'
$includes = @('/I', $fluidShaders, '/I', (Join-Path $root 'package/Shaders'))
$entries = [ordered]@{
    MakeAtlases = 'cs_5_0'
    FullscreenVS = 'vs_5_0'
    OpaquePS = 'ps_5_0'
    MakeReferenceFilm = 'cs_5_0'
    ReferenceSkinPS = 'ps_5_0'
    ReferenceWetPS = 'ps_5_0'
    StrandVS = 'vs_5_0'
    ExpandedVS = 'vs_5_0'
    StrandPS = 'ps_5_0'
    OpticalStrandPS = 'ps_5_0'
    ResolveTransmission = 'cs_5_0'
    Landing = 'cs_5_0'
    MotionProbe = 'cs_5_0'
    ContactSplat = 'cs_5_0'
    Surface = 'cs_5_0'
}
foreach ($entry in $entries.Keys) {
    $defines = @()
    if ($entry -in 'StrandPS', 'OpticalStrandPS') { $defines = @('/D', 'BODY_FLUIDS_VOLUME=1') }
    if ($entry -eq 'OpticalStrandPS') { $defines += @('/D', 'BODY_FLUIDS_OPTICS=1') }
    $source = switch ($entry) {
        ResolveTransmission { Join-Path $PSScriptRoot 'ResolveTransmission.hlsl' }
        { $_ -in 'Landing', 'MotionProbe' } { Join-Path $fluidShaders 'BodyFluids/Land.cs.hlsl' }
        Surface { Join-Path $fluidShaders 'BodyFluids/Surface.cs.hlsl' }
        ContactSplat { Join-Path $fluidShaders 'BodyFluids/Splat.cs.hlsl' }
        default { $fixture }
    }
    $function = switch ($entry) {
        ResolveTransmission { 'main' }
        Landing { 'main' }
        MotionProbe { 'Probe' }
        Surface { 'main' }
        ContactSplat { 'main' }
        default { $entry }
    }
    $bytecode = Join-Path $outPath "$entry.dxbc"
    & $fxc /nologo /WX /Ges /O3 /T $entries[$entry] /E $function @includes @defines /Fo $bytecode $source
    if ($LASTEXITCODE -ne 0) { throw "Fixture shader did not compile: $entry" }
}

Push-Location $outPath
try {
    cl.exe /nologo /std:c++20 /W4 /WX /EHsc "/I$fluidShaders" (Join-Path $PSScriptRoot 'Fixture.cpp') d3d11.lib /Fe:Fixture.exe
    if ($LASTEXITCODE -ne 0) { throw 'Fixture C++ build failed.' }
    $device = if ($Hardware) { 'hardware' } else { 'warp' }
    $surface = @{ curved = 0; sphere = 1; plate = 2 }[$ReferenceSurface]
    if ($Handoff) {
        & (Join-Path $outPath 'Fixture.exe') $outPath $outPath $Width $Height $LightRig $CameraRig $surface $device --handoff
    } else {
        & (Join-Path $outPath 'Fixture.exe') $outPath $outPath $Width $Height $LightRig $CameraRig $surface $device
    }
    if ($LASTEXITCODE -ne 0) { throw 'Fixture validation failed.' }
    $shaders = [ordered]@{}
    foreach ($entry in $entries.Keys) {
        $shaders[$entry] = (Get-FileHash -LiteralPath (Join-Path $outPath "$entry.dxbc")).Hash
    }
    [ordered]@{ width = $Width; height = $Height; light = $LightRig; camera = $CameraRig;
        surface = $ReferenceSurface; device = $device; shaderSha256 = $shaders } |
        ConvertTo-Json | Set-Content -LiteralPath (Join-Path $outPath 'capture.json')
} finally {
    Pop-Location
}
