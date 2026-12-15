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
constexpr double RegionalDetailStrength = .96;
constexpr double RoughnessStart = -.28, RoughnessEnd = .39;
constexpr double UplandStart = -.24, UplandEnd = .38;
constexpr double CragUplandStart = -.20, CragUplandEnd = .19;
constexpr double CragRegionStart = .28, CragRegionEnd = .72;

struct FNoiseBand
{
    double Frequency;
    double Weight;
};

constexpr FNoiseBand BroadBands[] = {{.8, .74}, {1.67, .19}, {3.17, .07}};
constexpr FNoiseBand RegionBands[] = {{.84, .63}, {1.72, .37}};
constexpr FNoiseBand RidgeBands[] = {{1., .72}, {2.04, .28}};
constexpr FNoiseBand FineBands[] = {{4.1, .78}, {8.7, .22}};
constexpr double RidgeStretch = 1.10;

template <int32 N>
constexpr double GradientFactor(const FNoiseBand (&Bands)[N])
{
    double Sum = 0.;
    for (const auto& Band : Bands) Sum += Band.Weight * Band.Frequency;
    return Sum;
}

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

double NoiseCorner(const FIntVector& Cell, uint32 Seed, int32 X, int32 Y, int32 Z)
{
    const uint32 Key = Seed ^ (uint32(Cell.X + X) * 0x9e3779b9U)
        ^ (uint32(Cell.Y + Y) * 0x85ebca6bU) ^ (uint32(Cell.Z + Z) * 0xc2b2ae35U);
    return double(Hash(Key) >> 8) * (2. / 16777215.) - 1.;
}

struct FNoiseCell
{
    FIntVector Cell = FIntVector::ZeroValue;
    uint32 Seed = 0;
    bool bValid = false;
    double Corners[2][2][2];
};

double ValueNoise(const FVector3d& P, uint32 Seed)
{
    const FIntVector Cell(FMath::FloorToInt(P.X), FMath::FloorToInt(P.Y), FMath::FloorToInt(P.Z));
    const FVector3d T = P - FVector3d(Cell);
    const auto Smooth = [](double V) { return V * V * (3. - 2. * V); };
    const FVector3d F(Smooth(T.X), Smooth(T.Y), Smooth(T.Z));
    // Adjacent voxel samples and exterior probes often share all eight
    // lattice corners. Bits 1..5 distinguish the regional band's seed masks.
    // Each worker checks the full key before reusing values across recipes.
    static thread_local FNoiseCell Cells[32];
    FNoiseCell& Entry = Cells[(Seed >> 1) & 31];
    if (!Entry.bValid || Entry.Seed != Seed || Entry.Cell != Cell)
    {
        Entry.Cell = Cell;
        Entry.Seed = Seed;
        Entry.bValid = true;
        for (int32 Z = 0; Z < 2; ++Z)
        {
            for (int32 Y = 0; Y < 2; ++Y)
            {
                Entry.Corners[Z][Y][0] = NoiseCorner(Cell, Seed, 0, Y, Z);
                Entry.Corners[Z][Y][1] = NoiseCorner(Cell, Seed, 1, Y, Z);
            }
        }
    }
    const auto Plane = [&](int32 Z)
    {
        const auto& V = Entry.Corners[Z];
        return FMath::Lerp(FMath::Lerp(V[0][0], V[0][1], F.X), FMath::Lerp(V[1][0], V[1][1], F.X), F.Y);
    };
    return FMath::Lerp(Plane(0), Plane(1), F.Z);
}

bool InRange(double Value, double Min, double Max)
{
    return FMath::IsFinite(Value) && Value >= Min && Value <= Max;
}

constexpr double RampGradient(double Start, double End) { return 1.5 / (End - Start); }

double BasinValue(double Broad) { return 2. * FMath::SmoothStep(BasinStart, BasinEnd, Broad) - 1.; }

double ShelfValue(double Broad)
{
    return FMath::SmoothStep(LowShelfStart, LowShelfEnd, Broad) +
        FMath::SmoothStep(HighShelfStart, HighShelfEnd, Broad) - 1.;
}

double RidgeValue(double Noise) { return .65 - RidgeStrengthScale * FMath::Abs(Noise); }

FVector3d RotateNoise(const FVector3d& P)
{
    // Orthonormal transform keeps the distance bound and breaks lattice alignment.
    return FVector3d(P.X + 2. * P.Y + 2. * P.Z, 2. * P.X + P.Y - 2. * P.Z,
        -2. * P.X + 2. * P.Y - P.Z) / 3.;
}

FVector3d PermuteNoise(const FVector3d& P) { return FVector3d(P.Z, P.X, P.Y); }

double RegionalNoiseGradient(const FCLBaseVolumeSettings& Settings, double BroadSize, double DetailSize, double WarpJacobian)
{
    const double Broad = GradientBound * GradientFactor(BroadBands) / BroadSize;
    const double Roughness = GradientBound * GradientFactor(RegionBands) / BroadSize *
        RampGradient(RoughnessStart, RoughnessEnd);
    const double Upland = Broad * RampGradient(UplandStart, UplandEnd);
    const double Basin = Broad * FMath::Lerp(1., 2. * RampGradient(BasinStart, BasinEnd), Settings.BasinStrength);
    // The two shelf ramps have disjoint supports.
    const double Shelf = Broad * FMath::Max(RampGradient(LowShelfStart, LowShelfEnd),
        RampGradient(HighShelfStart, HighShelfEnd));
    const double ShapedBroad = Basin + Settings.ShelfStrength *
        (FMath::Max(0., Shelf - Basin) + 2. * .65 * Roughness);
    const double Ridge = GradientBound * RidgeStrengthScale * RidgeStretch *
        GradientFactor(RidgeBands) * WarpJacobian / DetailSize;
    const double Carrier = ShapedBroad + Settings.RidgeStrength *
        (FMath::Max(0., Ridge - ShapedBroad) + 2. * (.85 * Roughness + .70 * Upland));
    const double CragMask = Roughness * RampGradient(CragRegionStart, CragRegionEnd) +
        Broad * RampGradient(CragUplandStart, CragUplandEnd);
    const double Fine = GradientBound * GradientFactor(FineBands) * WarpJacobian / DetailSize;
    // The additive octave also tapers as the underlying field approaches either
    // end of its range, so its remaining amplitude has gradient at most Carrier.
    return Carrier + RegionalDetailStrength * Settings.CragStrength * (Carrier + Fine + CragMask);
}
}

void FCLBaseVolumeSettings::ApplyCharacter(double Value)
{
    if (!FMath::IsFinite(Value)) return;
    ProfileVersion = CurrentProfileVersion;
    Character = FMath::Clamp(Value, 0., 1.);
    BroadFeatureRadiusFraction = .60;
    DetailFeatureRadiusFraction = .135;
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
    if (Settings.ProfileVersion < 1 || Settings.ProfileVersion > FCLBaseVolumeSettings::CurrentProfileVersion ||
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
    Volume->ProfileVersion = Settings.ProfileVersion;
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
    if (Volume->ProfileVersion == 3)
        NoiseGradient = RegionalNoiseGradient(Settings, Volume->BroadSize, Volume->DetailSize, WarpJacobian);
    else if (Volume->ProfileVersion == 2)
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
    double Terrain = FMath::Lerp(FMath::Lerp(Broad, BasinValue(Broad), BasinStrength), ShelfValue(Broad), ShelfStrength);
    if (RidgeStrength > 0.)
    {
        const double RidgeNoise = ValueNoise(Position / DetailSize, Seed ^ 0x68e31da4U);
        Terrain = FMath::Lerp(Terrain, RidgeValue(RidgeNoise), RidgeStrength);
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

double FCLCompiledBaseVolume::SampleRegionalLandforms(const FVector3d& Position, const FVector3d& BroadPosition) const
{
    const FVector3d BroadPoint = RotateNoise(BroadPosition);
    const FVector3d Alternate = PermuteNoise(BroadPoint);
    const double Broad =
        BroadBands[0].Weight * ValueNoise(BroadPoint * BroadBands[0].Frequency, Seed) +
        BroadBands[1].Weight * ValueNoise(Alternate * BroadBands[1].Frequency, Seed ^ 0x41c64e6dU) +
        BroadBands[2].Weight * ValueNoise(BroadPoint * BroadBands[2].Frequency, Seed ^ 0x27d4eb2fU);
    const double Basin = FMath::Lerp(Broad, BasinValue(Broad), BasinStrength);
    if (RidgeStrength == 0. && ShelfStrength == 0. && CragStrength == 0.) return Basin;

    const double Region =
        RegionBands[0].Weight * ValueNoise(Alternate * RegionBands[0].Frequency, Seed ^ 0x9e3779b9U) +
        RegionBands[1].Weight * ValueNoise(BroadPoint * RegionBands[1].Frequency, Seed ^ 0x85ebca6bU);
    const double Roughness = FMath::SmoothStep(RoughnessStart, RoughnessEnd, Region);
    const double Upland = FMath::SmoothStep(UplandStart, UplandEnd, Broad);
    const double RidgeWeight = RidgeStrength * (.15 + .85 * Roughness) * (.30 + .70 * Upland);
    const double CragMask = FMath::SmoothStep(CragRegionStart, CragRegionEnd, Roughness) *
        FMath::SmoothStep(CragUplandStart, CragUplandEnd, Broad);
    const double CragAmount = RegionalDetailStrength * CragStrength * CragMask;
    double Terrain = FMath::Lerp(Basin, ShelfValue(Broad), ShelfStrength * (.35 + .65 * Roughness));
    if (RidgeWeight == 0. && CragAmount == 0.) return Terrain;

    const FVector3d Detail = RotateNoise(WarpPosition(Position, BroadPoint) / DetailSize);
    if (RidgeWeight > 0.)
    {
        const FVector3d Stretched(.42 * Detail.X, RidgeStretch * Detail.Y, .72 * Detail.Z);
        const double Ridge =
            RidgeBands[0].Weight * RidgeValue(ValueNoise(Stretched * RidgeBands[0].Frequency, Seed ^ 0x68e31da4U)) +
            RidgeBands[1].Weight * RidgeValue(ValueNoise(PermuteNoise(Stretched) * RidgeBands[1].Frequency, Seed ^ 0x02e5be93U));
        Terrain = FMath::Lerp(Terrain, Ridge, RidgeWeight);
    }
    if (CragAmount > 0.)
    {
        const double Fine =
            FineBands[0].Weight * ValueNoise(Detail * FineBands[0].Frequency, Seed ^ 0x6a09e667U) +
            FineBands[1].Weight * ValueNoise(PermuteNoise(Detail) * FineBands[1].Frequency, Seed ^ 0xbb67ae85U);
        // Retain the broad relief beneath the detail. Taper its remaining range
        // so the final noise stays in [-1, 1] without clipping the terrain.
        Terrain += CragAmount * (1. - FMath::Abs(Terrain)) * Fine;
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
    double Noise;
    if (ProfileVersion == 3)
        Noise = SampleRegionalLandforms(PositionMeters, Broad);
    else if (ProfileVersion == 2)
        Noise = SampleLandforms(PositionMeters, Broad);
    else
        Noise = FMath::Lerp(ValueNoise(Broad, Seed),
            ValueNoise(WarpPosition(PositionMeters, Broad) / DetailSize, Seed ^ 0x68e31da4U), DetailWeight);
    const double Field = Sphere - Noise * Relief;
    const double Bound = FMath::Max(FMath::Abs(Field) * InverseGradientBound, ShellDistance);
    return Field < 0. ? -Bound : Bound;
}

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLNoiseCacheTest, "Catalyst.Landform.Volumes.NoiseCornerParity",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FCLNoiseCacheTest::RunTest(const FString&)
{
    // Check reuse within a cell, boundary crossings and seeds sharing a slot.
    for (const int32 Offset : {0, -5, 1, 0})
    {
        for (const uint32 Seed : {0U, 1729U, 1729U + 64U, 1729U, MAX_uint32})
        {
            for (int32 I = -128; I <= 128; ++I)
            {
                const FVector3d P(Offset + I / 128., Offset - I / 64., I / 256.);
                const FIntVector Cell(FMath::FloorToInt(P.X), FMath::FloorToInt(P.Y), FMath::FloorToInt(P.Z));
                const FVector3d T = P - FVector3d(Cell);
                const auto Smooth = [](double V) { return V * V * (3. - 2. * V); };
                const auto Row = [&](int32 Y, int32 Z)
                {
                    return FMath::Lerp(NoiseCorner(Cell, Seed, 0, Y, Z), NoiseCorner(Cell, Seed, 1, Y, Z), Smooth(T.X));
                };
                const auto Plane = [&](int32 Z) { return FMath::Lerp(Row(0, Z), Row(1, Z), Smooth(T.Y)); };
                const double Expected = FMath::Lerp(Plane(0), Plane(1), Smooth(T.Z));
                if (Expected != ValueNoise(P, Seed))
                {
                    AddError(FString::Printf(TEXT("Incorrect noise for seed %u at %s"), Seed, *P.ToString()));
                    return false;
                }
            }
        }
    }
    return true;
}
#endif
