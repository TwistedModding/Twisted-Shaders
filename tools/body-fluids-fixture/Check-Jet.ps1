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
    float slowest = 1.f, fastest = 0.f, thinnest = 1.f;
    for (int i = 0; i <= 100; ++i) {
        const auto [speed, taper] = BodyFluidsJet::LaunchPressure(static_cast<float>(i) / 100.f);
        slowest = std::min(slowest, speed);
        fastest = std::max(fastest, speed);
        thinnest = std::min(thinnest, taper);
    }
    if (fastest / slowest > 1.5f || thinnest < 0.7f)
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
    float shortestGap = 1.f, smallestSeparation = 30.f, largestOffset = 0.f;
    for (uint32_t seed = 0; seed < 512; ++seed) {
        std::mt19937 rng(seed);
        const auto pulses = BodyFluidsJet::Schedule(1.f, [&](float low, float high) { return std::uniform_real_distribution<float>(low, high)(rng); });
        if (pulses.size() < 12 || pulses.size() > 18 || pulses.size() % 2 != 0)
            return 4;
        for (const auto forward : { float3(1, 0, 0), float3(0, 0, 1), float3(0, 0, -1) }) {
            float3 previous;
            for (size_t i = 0; i < pulses.size(); ++i) {
                const auto& pulse = pulses[i];
                const auto aim = BodyFluidsJet::Aim(forward, pulse);
                const auto projected = aim * (30.f / forward.Dot(aim));
                largestOffset = std::max(largestOffset, (projected - forward * 30.f).Length());
                if (std::abs(aim.Length() - 1.f) > 1e-5f || pulse.duration < 0.085f || pulse.duration > 0.183f)
                    return 5;
                if (i > 0) {
                    if (pulse.speed >= pulses[i-1].speed || pulse.radius >= pulses[i-1].radius)
                        return 7;
                    shortestGap = std::min(shortestGap, pulse.start - (pulses[i-1].start + pulses[i-1].duration));
                    smallestSeparation = std::min(smallestSeparation, (projected - previous).Length());
                }
                previous = projected;
            }
        }
    }
    if (shortestGap < 0.089f || smallestSeparation < 3.56f || largestOffset > 5.71f)
        return 6;
    std::cout << "512 schedules: minimum gap " << shortestGap << " s, minimum neighboring aim separation " << smallestSeparation
              << " units at 30 units, maximum aim offset " << largestOffset << " units\n";
    std::cout << "Pulse pressure ratio " << fastest / slowest << ", minimum width " << thinnest
              << ", gap before and after solve " << initialGap << " -> " << finalGap << '\n';
}
"@
Set-Content -LiteralPath (Join-Path $scratch 'Jet.cpp') -Value $testSource -Encoding ascii
Push-Location $scratch
try {
    & cl.exe /nologo /std:c++20 /EHsc /W4 /WX "/I$repo/src" Jet.cpp /Fe:Jet.exe
    if ($LASTEXITCODE -ne 0) { throw 'Jet fixture failed to build.' }
    & (Join-Path $scratch 'Jet.exe')
    if ($LASTEXITCODE -ne 0) { throw "Jet fixture failed with code $LASTEXITCODE." }
} finally {
    Pop-Location
}
