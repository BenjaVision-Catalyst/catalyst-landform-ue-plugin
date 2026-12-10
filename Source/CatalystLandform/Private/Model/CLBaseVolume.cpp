#include "Model/CLBaseVolume.h"

namespace
{
constexpr double DetailWeight = .52;
constexpr double GradientBound = 3. * UE_DOUBLE_SQRT_3;

uint32 Hash(uint32 Value)
{
    Value ^= Value >> 16;
    Value *= 0x7feb352dU;
    Value ^= Value >> 15;
    Value *= 0x846ca68bU;
    return Value ^ (Value >> 16);
}

double ValueNoise(const FVector3d& P, uint32 Seed)
{
    const FIntVector Cell(FMath::FloorToInt(P.X), FMath::FloorToInt(P.Y), FMath::FloorToInt(P.Z));
    const FVector3d T = P - FVector3d(Cell);
    const auto Smooth = [](double V) { return V * V * (3. - 2. * V); };
    const FVector3d F(Smooth(T.X), Smooth(T.Y), Smooth(T.Z));
    const auto Value = [&](int32 X, int32 Y, int32 Z)
    {
        const uint32 Key = Seed ^ (uint32(Cell.X + X) * 0x9e3779b9U)
            ^ (uint32(Cell.Y + Y) * 0x85ebca6bU) ^ (uint32(Cell.Z + Z) * 0xc2b2ae35U);
        return double(Hash(Key) >> 8) * (2. / 16777215.) - 1.;
    };
    const auto Plane = [&](int32 Z)
    {
        return FMath::Lerp(FMath::Lerp(Value(0, 0, Z), Value(1, 0, Z), F.X),
            FMath::Lerp(Value(0, 1, Z), Value(1, 1, Z), F.X), F.Y);
    };
    return FMath::Lerp(Plane(0), Plane(1), F.Z);
}

bool InRange(double Value, double Min, double Max)
{
    return FMath::IsFinite(Value) && Value >= Min && Value <= Max;
}
}

void FCLBaseVolumeSettings::ApplyCharacter(double Value)
{
    Character = FMath::Clamp(Value, 0., 1.);
    BroadFeatureRadiusFraction = .38;
    DetailFeatureRadiusFraction = .045;
    ReliefRadiusFraction = .17 * Character;
    WarpRadiusFraction = .07 * Character;
}

TSharedPtr<const FCLCompiledBaseVolume> FCLCompiledBaseVolume::Compile(
    const FCLBaseVolumeSettings& Settings, int32 PlanetSeed, double BaseRadius, double OuterRadius, FString& Error)
{
    if (!InRange(Settings.Character, 0, 1) ||
        !InRange(Settings.BroadFeatureRadiusFraction, .005, 2) ||
        !InRange(Settings.DetailFeatureRadiusFraction, .001, Settings.BroadFeatureRadiusFraction) ||
        !InRange(Settings.ReliefRadiusFraction, 0, .3) ||
        !InRange(Settings.WarpRadiusFraction, 0, .25))
    {
        Error = TEXT("Volume settings are out of range. Detail features must be smaller than broad features.");
        return nullptr;
    }

    const double ReliefMeters = Settings.ReliefRadiusFraction * BaseRadius;
    if (!FMath::IsFinite(OuterRadius) || !FMath::IsFinite(BaseRadius) ||
        OuterRadius < 10. || OuterRadius > 1.e7 || BaseRadius < 1. || BaseRadius + ReliefMeters > OuterRadius)
    {
        Error = TEXT("The base sphere and its full volume relief must fit inside the outer sky radius.");
        return nullptr;
    }

    auto Volume = MakeShared<FCLCompiledBaseVolume>();
    Volume->Radius = BaseRadius;
    Volume->Relief = ReliefMeters;
    Volume->Warp = Settings.WarpRadiusFraction * BaseRadius;
    Volume->BroadSize = Settings.BroadFeatureRadiusFraction * BaseRadius;
    Volume->DetailSize = Settings.DetailFeatureRadiusFraction * BaseRadius;
    Volume->Seed = Hash(uint32(PlanetSeed)) ^ Hash(uint32(Settings.Seed) + 0x9e3779b9U);

    // Cubic interpolation has a maximum derivative of 1.5 and lattice values
    // differ by at most 2, giving the component and vector gradient bounds.
    // For the three-component warp, bound its Jacobian by its Frobenius norm.
    const double WarpJacobian = 1. + UE_DOUBLE_SQRT_3 * GradientBound * Volume->Warp / Volume->BroadSize;
    const double NoiseGradient = GradientBound *
        ((1. - DetailWeight) / Volume->BroadSize + DetailWeight * WarpJacobian / Volume->DetailSize);
    Volume->InverseGradientBound = 1. / (1. + ReliefMeters * NoiseGradient);
    return Volume;
}

double FCLCompiledBaseVolume::Sample(const FVector3d& PositionMeters) const
{
    const double Sphere = PositionMeters.Length() - Radius;
    if (Relief == 0.) return Sphere;

    const double ShellDistance = FMath::Abs(Sphere) - Relief;
    if (ShellDistance >= DetailSize)
        return Sphere < 0. ? -ShellDistance : ShellDistance;

    const FVector3d Broad = PositionMeters / BroadSize;
    FVector3d Warped = PositionMeters;
    if (Warp > 0.)
    {
        Warped += Warp * FVector3d(ValueNoise(Broad, Seed ^ 0xa511e9b3U),
            ValueNoise(Broad, Seed ^ 0x63d83595U), ValueNoise(Broad, Seed ^ 0xb5297a4dU));
    }
    const double Noise = FMath::Lerp(ValueNoise(Broad, Seed),
        ValueNoise(Warped / DetailSize, Seed ^ 0x68e31da4U), DetailWeight);
    const double Field = Sphere - Noise * Relief;
    const double Bound = FMath::Max(FMath::Abs(Field) * InverseGradientBound, ShellDistance);
    return Field < 0. ? -Bound : Bound;
}
