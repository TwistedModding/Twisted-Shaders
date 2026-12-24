# Run from an x64 Visual Studio developer PowerShell with cl.exe in PATH.
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$source = Get-Content -Raw (Join-Path $repo 'src/Features/BodyFluids.cpp')
$constants = [regex]::Matches($source, '(?m)^\s*constexpr float k(?:CohesiveRate|CapillaryLength) = [^;]+;').Value
if ($constants.Count -ne 2) {
    throw 'Jet constraint constants changed. Update the fixture extraction.'
}
$scratch = Join-Path $env:TEMP ('body-fluids-jet-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $scratch | Out-Null
$testSource = @"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>

struct float3
{
    float x = 0, y = 0, z = 0;
    float3() = default;
    float3(float x, float y, float z) : x(x), y(y), z(z) {}
    float Length() const { return std::sqrt(x*x + y*y + z*z); }
    float Dot(float3 v) const { return x*v.x + y*v.y + z*v.z; }
    float3 Cross(float3 v) const { return {y*v.z-z*v.y, z*v.x-x*v.z, x*v.y-y*v.x}; }
    void Normalize() { *this *= 1.f / Length(); }
    float3 operator+(float3 v) const { return {x+v.x, y+v.y, z+v.z}; }
    float3 operator-(float3 v) const { return {x-v.x, y-v.y, z-v.z}; }
    float3 operator*(float s) const { return {x*s, y*s, z*s}; }
    void operator+=(float3 v) { x += v.x; y += v.y; z += v.z; }
    void operator-=(float3 v) { *this += v * -1.f; }
    void operator*=(float s) { *this = *this * s; }
};
#include "Features/BodyFluidsJet.h"
#include "Utils/Particles.h"

$($constants -join "`n")
int main()
{
    float slowest = 1.f, fastest = 0.f;
    for (int i = 0; i <= 100; ++i) {
        const float speed = BodyFluidsJet::LaunchPressure(static_cast<float>(i) / 100.f);
        slowest = std::min(slowest, speed);
        fastest = std::max(fastest, speed);
    }
    if (std::abs(fastest - 1.f) > 1e-5f || std::abs(slowest - 0.30f) > 1e-5f ||
        BodyFluidsJet::LaunchPressure(.05f) >= BodyFluidsJet::LaunchPressure(.15f) ||
        BodyFluidsJet::LaunchPressure(.9f) <= BodyFluidsJet::LaunchPressure(.99f))
        return 1;
    if (BodyFluidsJet::ExitSpeedRatio(0) != 1 || BodyFluidsJet::ExitSpeedRatio(1) != 1 ||
        BodyFluidsJet::ExitSpeedRatio(.425f) >= .95f ||
        BodyFluidsJet::FragmentLength(.5f, .4f) <= BodyFluidsJet::FragmentLength(.5f, .1f) ||
        BodyFluidsJet::FragmentLength(.5f, 0) != .5f ||
        BodyFluidsJet::FlightRadius(.08f, .5f) >= BodyFluidsJet::FlightRadius(.08f, 0) ||
        BodyFluidsJet::FlightRadius(.08f, 0) >= .08f)
        return 1;
    constexpr float step = 1.f / 120.f;
    const std::array links{ Particles::Link{ 0, 1, 0.5f * kCapillaryLength, -std::expm1(-kCohesiveRate * step / 2.f) } };
    std::array points{ Particles::Particle{{}, 1, {}, 0}, Particles::Particle{{1.15f, 0, 0}, 1, {40.f, 0, 0}, 0} };
    Particles::Integrate(points, {}, step);
    const float initialGap = (points[1].position - points[0].position).Length();
    Particles::Tauten(points, links, step, 2);
    const float finalGap = (points[1].position - points[0].position).Length();
    if (finalGap >= initialGap || finalGap < links[0].length || std::abs(points[0].velocity.x + points[1].velocity.x - 40.f) > 1e-4f)
        return 2;
    points = { Particles::Particle{{}, 1, {}, 0}, Particles::Particle{{0.4f, 0, 0}, 1, {}, 0} };
    Particles::Tauten(points, links, step, 2);
    if (points[0].position.x != 0.f || points[1].position.x != 0.4f)
        return 3;
    float largestError = 0.f;
    for (const auto forward : { float3(1, 0, 0), float3(0, 0, 1), float3(0, 0, -1) }) {
        for (int i = 0; i < 64; ++i) {
            const float deflection = static_cast<float>(i % 8) / 7.f;
            const auto aim = BodyFluidsJet::Aim(forward, 0.1f * static_cast<float>(i), deflection);
            const auto off = aim * (1.f / forward.Dot(aim)) - forward;
            largestError = std::max({ largestError, std::abs(off.Length() - deflection), std::abs(aim.Length() - 1.f) });
        }
    }
    if (largestError > 1e-5f)
        return 4;
    std::cout << "Largest aiming error " << largestError << '\n';
    std::cout << "Pulse pressure ratio " << fastest / slowest
              << ", gap before and after solve " << initialGap << " -> " << finalGap << '\n';
}
"@
Set-Content -LiteralPath (Join-Path $scratch 'Jet.cpp') -Value $testSource -Encoding ascii
Push-Location $scratch
try {
    & cl.exe /nologo /std:c++20 /EHsc /W4 /WX "/I$repo/src" "/I$repo/features/Body Fluids/Shaders" Jet.cpp /Fe:Jet.exe
    if ($LASTEXITCODE -ne 0) { throw 'Jet fixture failed to build.' }
    & (Join-Path $scratch 'Jet.exe')
    if ($LASTEXITCODE -ne 0) { throw "Jet fixture failed with code $LASTEXITCODE." }
} finally {
    Pop-Location
}
