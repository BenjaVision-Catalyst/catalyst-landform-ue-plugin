#include "Model/CLBaseVolume.h"

namespace
{
constexpr double DetailWeight = .52;
constexpr double GradientBound = 3. * UE_DOUBLE_SQRT_3;
constexpr double BasinStart = -.46, BasinEnd = .36;
constexpr double LowShelfStart = -.48, LowShelfEnd = -.21;
constexpr double HighShelfStart = .16, HighShelfEnd = .43;
constexpr double CragMaskFrequency = .65, CragMaskStart = .02, CragMaskEnd = .70;
constexpr double CragFrequency = 4.;
constexpr double RidgeStrengthScale = 1.65;

struct FCharacterAnchor
{
    double Character, Relief, Basin, Ridge, Shelf, Crag, Warp;
};

constexpr FCharacterAnchor CharacterAnchors[] = {
    {0.,  0.,    0.,   0.,   0.,   0.,   0.},
    {.15, .035,  .04,  .02,  0.,    0.,   0.},
    {.35, .096,  .80,  .08,  0.,    0.,   0.},
    {.55, .112,  .34,  .46,  .06,   .04,  .006},
    {.75, .133,  .22,  .27,  .78,   .22,  .022},
    {1.,  .16,   .20,  .30,  .46,   .64,  .052}
};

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
    if (!FMath::IsFinite(Value)) return;
    ProfileVersion = 2;
    Character = FMath::Clamp(Value, 0., 1.);
    BroadFeatureRadiusFraction = .53;
    DetailFeatureRadiusFraction = .12;
    int32 Upper = 1;
    while (Character > CharacterAnchors[Upper].Character)
        ++Upper;

    const auto& A = CharacterAnchors[Upper - 1];
    const auto& B = CharacterAnchors[Upper];
    const double Blend = FMath::SmoothStep(A.Character, B.Character, Character);
    ReliefRadiusFraction = FMath::Lerp(A.Relief, B.Relief, Blend);
    BasinStrength = FMath::Lerp(A.Basin, B.Basin, Blend);
    RidgeStrength = FMath::Lerp(A.Ridge, B.Ridge, Blend);
    ShelfStrength = FMath::Lerp(A.Shelf, B.Shelf, Blend);
    CragStrength = FMath::Lerp(A.Crag, B.Crag, Blend);
    WarpRadiusFraction = FMath::Lerp(A.Warp, B.Warp, Blend);
}

TSharedPtr<const FCLCompiledBaseVolume> FCLCompiledBaseVolume::Compile(
    const FCLBaseVolumeSettings& Settings, int32 PlanetSeed, double BaseRadius, double OuterRadius, FString& Error)
{
    if ((Settings.ProfileVersion != 1 && Settings.ProfileVersion != 2) ||
        !InRange(Settings.Character, 0, 1) ||
        !InRange(Settings.BroadFeatureRadiusFraction, .005, 2) ||
        !InRange(Settings.DetailFeatureRadiusFraction, .001, Settings.BroadFeatureRadiusFraction) ||
        !InRange(Settings.ReliefRadiusFraction, 0, .3) ||
        !InRange(Settings.WarpRadiusFraction, 0, .25) ||
        !InRange(Settings.BasinStrength, 0, 1) || !InRange(Settings.RidgeStrength, 0, 1) ||
        !InRange(Settings.ShelfStrength, 0, 1) || !InRange(Settings.CragStrength, 0, 1))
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
    Volume->bShapeProgression = Settings.ProfileVersion == 2;
    Volume->BasinStrength = Settings.BasinStrength;
    Volume->RidgeStrength = Settings.RidgeStrength;
    Volume->ShelfStrength = Settings.ShelfStrength;
    Volume->CragStrength = Settings.CragStrength;

    // Cubic interpolation has a maximum derivative of 1.5 and lattice values
    // differ by at most 2, giving the component and vector gradient bounds.
    // For the three-component warp, bound its Jacobian by its Frobenius norm.
    const double WarpJacobian = 1. + UE_DOUBLE_SQRT_3 * GradientBound * Volume->Warp / Volume->BroadSize;
    double NoiseGradient = GradientBound *
        ((1. - DetailWeight) / Volume->BroadSize + DetailWeight * WarpJacobian / Volume->DetailSize);
    if (Volume->bShapeProgression)
    {
        const double BroadGradient = GradientBound / Volume->BroadSize;
        const double BasinGradient = FMath::Lerp(1., 3. / (BasinEnd - BasinStart), Settings.BasinStrength);
        // The two shelf ramps have disjoint supports.
        const double ShelfGradient = 1.5 / FMath::Min(LowShelfEnd - LowShelfStart, HighShelfEnd - HighShelfStart);
        const double ShapedBroadGradient = BroadGradient * FMath::Lerp(BasinGradient, ShelfGradient, Settings.ShelfStrength);
        const double RidgeGradient = RidgeStrengthScale * GradientBound / Volume->DetailSize;
        const double TerrainGradient = FMath::Lerp(ShapedBroadGradient, RidgeGradient, Settings.RidgeStrength);
        const double CragGradient = CragFrequency * GradientBound * WarpJacobian / Volume->DetailSize;
        const double MaskGradient = 1.5 * CragMaskFrequency * BroadGradient / (CragMaskEnd - CragMaskStart);
        // A spatial lerp adds the gradient of its weight times the difference
        // of the fields, bounded by 2. Outside crag regions the carrier is used.
        NoiseGradient = TerrainGradient + Settings.CragStrength *
            (FMath::Max(0., CragGradient - TerrainGradient) + 2. * MaskGradient);
    }
    Volume->InverseGradientBound = 1. / (1. + ReliefMeters * NoiseGradient);
    return Volume;
}

FVector3d FCLCompiledBaseVolume::WarpPosition(const FVector3d& Position, const FVector3d& BroadPosition) const
{
    if (Warp == 0.) return Position;
    return Position + Warp * FVector3d(ValueNoise(BroadPosition, Seed ^ 0xa511e9b3U),
        ValueNoise(BroadPosition, Seed ^ 0x63d83595U), ValueNoise(BroadPosition, Seed ^ 0xb5297a4dU));
}

double FCLCompiledBaseVolume::SampleLandforms(const FVector3d& Position, const FVector3d& BroadPosition) const
{
    const double Broad = ValueNoise(BroadPosition, Seed);
    const double Basin = 2. * FMath::SmoothStep(BasinStart, BasinEnd, Broad) - 1.;
    const double Shelf = FMath::SmoothStep(LowShelfStart, LowShelfEnd, Broad) +
        FMath::SmoothStep(HighShelfStart, HighShelfEnd, Broad) - 1.;
    double Terrain = FMath::Lerp(FMath::Lerp(Broad, Basin, BasinStrength), Shelf, ShelfStrength);
    if (RidgeStrength > 0.)
    {
        const double RidgeNoise = ValueNoise(Position / DetailSize, Seed ^ 0x68e31da4U);
        const double Ridge = .65 - RidgeStrengthScale * FMath::Abs(RidgeNoise);
        Terrain = FMath::Lerp(Terrain, Ridge, RidgeStrength);
    }
    if (CragStrength > 0.)
    {
        const double Region = ValueNoise(BroadPosition * CragMaskFrequency, Seed ^ 0x9e3779b9U);
        const double Weight = CragStrength * FMath::SmoothStep(CragMaskStart, CragMaskEnd, Region);
        if (Weight > 0.)
        {
            const double Fine = ValueNoise(WarpPosition(Position, BroadPosition) * (CragFrequency / DetailSize),
                Seed ^ 0x6a09e667U);
            Terrain = FMath::Lerp(Terrain, Fine, Weight);
        }
    }
    return Terrain;
}

double FCLCompiledBaseVolume::Sample(const FVector3d& PositionMeters) const
{
    const double Sphere = PositionMeters.Length() - Radius;
    if (Relief == 0.) return Sphere;

    const double ShellDistance = FMath::Abs(Sphere) - Relief;
    if (ShellDistance >= DetailSize)
        return Sphere < 0. ? -ShellDistance : ShellDistance;

    const FVector3d Broad = PositionMeters / BroadSize;
    const double Noise = bShapeProgression ? SampleLandforms(PositionMeters, Broad) :
        FMath::Lerp(ValueNoise(Broad, Seed),
            ValueNoise(WarpPosition(PositionMeters, Broad) / DetailSize, Seed ^ 0x68e31da4U), DetailWeight);
    const double Field = Sphere - Noise * Relief;
    const double Bound = FMath::Max(FMath::Abs(Field) * InverseGradientBound, ShellDistance);
    return Field < 0. ? -Bound : Bound;
}
