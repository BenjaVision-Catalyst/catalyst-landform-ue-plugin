#include "CLPlanet.h"
#include "Scene/CLScene.h"
#include "CLExcavationShape.h"
#include "Buffer/VoxelFloatBuffers.h"
#include "Engine/World.h"
#include "Shape/VoxelShapeStamp.h"
#include "VoxelLayer.h"
#include "VoxelMinimal/Utilities/VoxelThreadingUtilities.h"
#include "VoxelQuery.h"
#include "VoxelRuntime.h"
#include "VoxelStampComponent.h"
#include "VoxelState.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogCLTerrainEditing, Log, All);

FVoxelBox FCLExcavationShape::GetLocalBounds() const
{
    return FVoxelBox(FVector::ZeroVector, FVector(Width * Step));
}

float FCLExcavationShape::Distance(const FVector& P) const
{
    const FVector Grid = P / Step;
    if (Grid.GetMin() < -1.e-5 || Grid.GetMax() > Width + 1.e-5) return 1.e6f;
    const int32 X = FMath::Clamp(int32(Grid.X), 0, Width - 1);
    const int32 Y = FMath::Clamp(int32(Grid.Y), 0, Width - 1);
    const int32 Z = FMath::Clamp(int32(Grid.Z), 0, Width - 1);
    const int32 Base = Index(X, Y, Z);
    const auto Row = [&](int32 Offset)
    {
        return FMath::Lerp(float(Field[Offset]), float(Field[Offset + 1]), float(Grid.X - X));
    };
    const auto Plane = [&](int32 Offset)
    {
        return FMath::Lerp(Row(Offset), Row(Offset + Stride), float(Grid.Y - Y));
    };
    return FMath::Lerp(Plane(Base), Plane(Base + Stride * Stride), float(Grid.Z - Z)) * float(Step / 256.);
}

void FCLExcavationShape::Sample(TVoxelArrayView<float> Distances, const FVoxelDoubleVectorBuffer& Positions) const
{
    if (Field.Num() != Count || Step <= 0.)
    {
        for (float& Value : Distances) Value = 1.e6f;
        return;
    }
    for (int32 I = 0; I < Distances.Num(); ++I)
    {
        Distances[I] = Distance(Positions[I]);
    }
}

namespace
{
using FRegionShape = FCLExcavationShape;

struct FCLEditRegion
{
    FRegionShape Shape;
    TWeakObjectPtr<UVoxelStampComponent> Component;
};

FIntVector TileOf(const FIntVector& P)
{
    return FIntVector(FMath::FloorToInt(double(P.X) / FRegionShape::Width),
        FMath::FloorToInt(double(P.Y) / FRegionShape::Width),
        FMath::FloorToInt(double(P.Z) / FRegionShape::Width));
}

template<typename Function>
void VisitBox(const FIntVector& Low, const FIntVector& High, Function&& Visit)
{
    for (int32 Z = Low.Z; Z <= High.Z; ++Z)
    for (int32 Y = Low.Y; Y <= High.Y; ++Y)
    for (int32 X = Low.X; X <= High.X; ++X)
    {
        Visit(FIntVector(X, Y, Z));
    }
}

FIntVector FloorPoint(const FVector& P)
{
    return FIntVector(FMath::FloorToInt(P.X), FMath::FloorToInt(P.Y), FMath::FloorToInt(P.Z));
}

double BoxDistance(const FVector& P, const FVector& Half)
{
    const FVector D = P.GetAbs() - Half;
    return D.ComponentMax(FVector::ZeroVector).Size() + FMath::Min(D.GetMax(), 0.);
}
}

// One mutable working copy per region. SetStamp copies a completed shape
// into VPP, so readers of a previous state never observe writes to it.
struct FCLTerrainEditState
{
    const FCLTerrainEditState* Baseline = nullptr;
    int32 EditCount = 0;
    TArray<FCLTerrainPage> Changes;
    TMap<FIntVector4, int32> PageSlots;
    TMap<FIntVector, FCLEditRegion> Regions;
    TSet<FIntVector> Dirty;
    double Step = 0.;

    void Subtract(const FVector& Center, const FVector& Half, const FQuat& Rotation,
        const TFunction<double(FVector)>& WorkDistance = {})
    {
        // Union in removal space. Keep a positive band around the shape
        // so interpolation at the outside edge sees a continuous distance.
        const FVector Radius = Rotation.GetAxisX().GetAbs() * Half.X
            + Rotation.GetAxisY().GetAbs() * Half.Y + Rotation.GetAxisZ().GetAbs() * Half.Z + FVector(2. * Step);
        const FIntVector Low = FloorPoint((Center - Radius) / Step);
        const FIntVector High = FloorPoint((Center + Radius) / Step);
        VisitBox(TileOf(Low - FIntVector(1)), TileOf(High), [&](const FIntVector& Key)
        {
            const FIntVector Origin = Key * FRegionShape::Width;
            const FIntVector Min = (Low - Origin).ComponentMax(FIntVector::ZeroValue);
            const FIntVector Max = (High - Origin).ComponentMin(FIntVector(FRegionShape::Width));
            FCLEditRegion* Region = Regions.Find(Key);
            if (!Region && Baseline)
                if (const auto* PreviousRegion = Baseline->Regions.Find(Key))
                    Region = &Regions.Add(Key, *PreviousRegion);
            bool bChanged = false;
            VisitBox(Min, Max, [&](const FIntVector& I)
            {
                const FVector P = FVector(Origin + I) * Step;
                double Distance = BoxDistance(Rotation.UnrotateVector(P - Center), Half);
                // Intersect this brush before union with earlier removals. The
                // overlap allowance for adjoining boxes must stop here too.
                if (WorkDistance) Distance = FMath::Max(Distance, -WorkDistance(P));
                if (Distance > 2. * Step) return;
                if (!Region)
                {
                    Region = &Regions.Add(Key);
                    Region->Shape.Field.Init(MAX_int16, FRegionShape::Count);
                    Region->Shape.Step = Step;
                }
                int16& Previous = Region->Shape.Field[FRegionShape::Index(I.X, I.Y, I.Z)];
                const int32 Value = FMath::Max(int32(MIN_int16), FMath::RoundToInt(Distance * 256. / Step));
                if (Value < Previous)
                {
                    Previous = int16(Value);
                    const int32 Index = FRegionShape::Index(I.X, I.Y, I.Z);
                    const FIntVector4 Address(Key.X, Key.Y, Key.Z, Index / 1024);
                    int32& Slot = PageSlots.FindOrAdd(Address, INDEX_NONE);
                    if (Slot == INDEX_NONE) Slot = Changes.Add(FCLTerrainPage{Key, Address.W, {}});
                    Changes[Slot].Samples.Add(Index % 1024, Value);
                    bChanged = true;
                }
            });
            if (bChanged) Dirty.Add(Key);
        });
    }

    bool Removed(const FIntVector& Cell) const
    {
        const FIntVector P = Cell * FRegionShape::Divisions;
        const FIntVector Key = TileOf(P);
        const FCLEditRegion* Region = Regions.Find(Key);
        if (!Region && Baseline) Region = Baseline->Regions.Find(Key);
        if (!Region) return false;
        const FIntVector I = P - Key * FRegionShape::Width;
        return Region->Shape.Field[FRegionShape::Index(I.X, I.Y, I.Z)] < 0;
    }

    // Only consider small pieces bordering the new excavation. Anything
    // connected to the edge of the inspection window is supported. An
    // attached spur must be a single sample flanked by actual cuts.
    void Clean(const FIntVector& Low, const FIntVector& Size, TArrayView<uint8> Solid,
        TArrayView<const uint8> Fresh, TArray<FIntVector>& Fragments,
        const TFunction<double(FVector)>& WorkDistance = {})
    {
        const int32 Plane = Size.X * Size.Y;
        const int32 Stride[] = {1, -1, Size.X, -Size.X, Plane, -Plane};
        const auto Cell = [&](int32 I) { return Low + FIntVector(I % Size.X, I / Size.X % Size.Y, I / Plane); };
        const auto Boundary = [&](int32 I)
        {
            const FIntVector Local = Cell(I) - Low;
            return Local.GetMin() == 0 || (Size - Local).GetMin() == 1;
        };
        TBitArray<> Seen(false, Solid.Num());
        TArray<int32> Group;
        const auto CheckIsland = [&](int32 I)
        {
            if (!Solid[I] || Seen[I] || Boundary(I)) return;
            Group.Reset();
            Group.Add(I);
            Seen[I] = true;
            bool bSupported = false;
            for (int32 J = 0; J < Group.Num(); ++J)
            {
                const int32 Index = Group[J];
                if (Boundary(Index))
                {
                    bSupported = true;
                    continue;
                }
                for (const int32 Delta : Stride)
                {
                    const int32 Other = Index + Delta;
                    if (!Solid[Other] || Seen[Other]) continue;
                    Seen[Other] = true;
                    Group.Add(Other);
                }
            }
            if (!bSupported && Group.Num() <= 8)
            {
                for (const int32 Index : Group) Fragments.AddUnique(Cell(Index));
            }
        };
        TArray<int32> Trims;
        for (int32 I = 0; I < Solid.Num(); ++I)
        {
            if (!Solid[I] || Boundary(I)) continue;
            int32 Supports = 0;
            bool bFresh = false;
            for (const int32 Delta : Stride)
            {
                Supports += Solid[I + Delta];
                bFresh |= Fresh[I + Delta] != 0;
            }
            if (!bFresh) continue;
            if (Supports <= 2)
            {
                int32 Pairs = 0;
                for (const int32 Delta : {1, Size.X, Plane})
                {
                    Pairs += Removed(Cell(I + Delta)) && Removed(Cell(I - Delta));
                }
                if (Pairs >= 2 || (Pairs == 1 && Supports <= 1)) Trims.Add(I);
            }
            CheckIsland(I);
        }

        // A thin support can connect a slab to the wall during the first
        // flood. Remove all such supports together before checking again.
        if (!Trims.IsEmpty())
        {
            for (const int32 I : Trims)
            {
                Solid[I] = 0;
                Fragments.AddUnique(Cell(I));
            }
            Seen.Init(false, Solid.Num());
            for (const int32 I : Trims)
            {
                for (const int32 Delta : Stride) CheckIsland(I + Delta);
            }
        }
        // The second flood never trims again. Publish both sets together.
        const double Spacing = Step * FRegionShape::Divisions;
        for (const FIntVector& P : Fragments)
        {
            Subtract(FVector(P) * Spacing, FVector(.55 * Spacing), FQuat::Identity, WorkDistance);
        }
    }

    // Pending removals may be newer than State. Use the same interpolated
    // field that VPP will receive to exclude them from the receipt.
    bool IsExcavated(const FVector& Position) const
    {
        const FIntVector Key = TileOf(FloorPoint(Position / Step));
        const FCLEditRegion* Region = Regions.Find(Key);
        if (!Region && Baseline) Region = Baseline->Regions.Find(Key);
        return Region && Region->Shape.Distance(Position - FVector(Key) * (Step * FRegionShape::Width)) <= 0.f;
    }

    bool Measure(TConstArrayView<FTransform> Cells, const FCLBodyFrame& Frame,
        const FTransform& Native, const FVoxelState& State, const FCLPlanetStampRuntime& Runtime,
        FCLTerrainRecovery& Receipt) const
    {
        // Full dimensions and centres in body metres. Each cell is sampled
        // independently so packing simultaneous cuts never changes their price.
        TArray<FVector> Body;
        TArray<int32> Ends;
        for (const auto& Cell : Cells)
        {
            const FVector Size = Cell.GetScale3D();
            const FVector Resolution = Size * (100. / (Step * FRegionShape::Divisions));
            if (Cell.ContainsNaN() || Resolution.GetMin() <= 0. || Resolution.GetMax() > 32.) return false;
            const FIntVector Count(FMath::CeilToInt(Resolution.X), FMath::CeilToInt(Resolution.Y), FMath::CeilToInt(Resolution.Z));
            if (Body.Num() + Count.X * Count.Y * Count.Z > 65536) return false;
            VisitBox(FIntVector::ZeroValue, Count - FIntVector(1), [&](const FIntVector& I)
            {
                Body.Add(Cell.TransformPosition((FVector(I) + .5) / FVector(Count) - .5));
            });
            Ends.Add(Body.Num());
        }
        const int32 Total = Body.Num();
        if (!Total) return false;
        FVoxelDoubleVectorBuffer Points;
        Points.Allocate(Total);
        for (int32 I = 0; I < Total; ++I)
        {
            Points.Set(I, Native.TransformPosition(Frame.BodyToNativeCentimeters(Body[I])));
        }
        const auto Values = Voxel::ExecuteSynchronously([&]
        {
            return Voxel::AsyncTask([&State, &Points]
            {
                FVoxelDependencyCollector Dependencies(STATIC_FNAME("Landform.Recovery"));
                const FVoxelQuery Query(0, *State.Layers, *State.SurfaceTypeTable, Dependencies);
                return Query.SampleVolumeLayer(State.Config->LayerToRender, Points);
            });
        });
        if (Values->Num() != Total) return false;
        FString Error;
        const auto Scene = Runtime.Scene ? Runtime.Scene : FCLScene::FromPlanet(Runtime.RecipePlan, Error);
        TArray<FCLMaterialSample> Layers;
        if (!Scene || !Scene->SampleMaterials({MakeArrayView(Body)}, Layers, Error, false) || Layers.Num() != Total) return false;
        int32 CellIndex = 0;
        for (int32 I = 0; I < Total; ++I)
        {
            if (I == Ends[CellIndex]) ++CellIndex;
            const FCLRockSample& Rock = Layers[I].Material;
            const float Distance = (*Values)[I];
            if (!FMath::IsFinite(Distance)) return false;
            if (Distance >= 0.f || IsExcavated(Frame.BodyToNativeCentimeters(Body[I]))) continue;
            if (!Rock.bValid || Rock.SurfaceId.IsNone()) continue;
            const auto& Cell = Cells[CellIndex];
            auto* Entry = Receipt.Materials.FindByPredicate([&](const FCLRecoveredMaterial& M)
            {
                return M.CellIndex == CellIndex && M.UnitId == Rock.UnitId && M.StratumId == Rock.StratumId
                    && M.DepositId == Rock.DepositId;
            });
            if (!Entry)
            {
                Entry = &Receipt.Materials.Add_GetRef({Rock.SurfaceId, Rock.SurfaceRevision, Cell.GetLocation(), 0., CellIndex,
                    Rock.UnitId, Rock.StratumId, Rock.DepositId});
            }
            const FVector Size = Cell.GetScale3D();
            const int32 Samples = Ends[CellIndex] - (CellIndex ? Ends[CellIndex - 1] : 0);
            Entry->CubicMeters += Size.X * Size.Y * Size.Z / Samples;
        }
        return true;
    }

    void Apply(const FVector& Center, const FVector& Half, const FQuat& Rotation,
        const FTransform& Native, const FVoxelState& State, TArray<FIntVector>& Fragments,
        const TFunction<double(FVector)>& WorkDistance)
    {
        const double Spacing = Step * FRegionShape::Divisions;
        const FVector Radius = Rotation.GetAxisX().GetAbs() * Half.X + Rotation.GetAxisY().GetAbs() * Half.Y
            + Rotation.GetAxisZ().GetAbs() * Half.Z + FVector(3. * Spacing);
        const FIntVector Low = FloorPoint((Center - Radius) / Spacing);
        const FIntVector High = FloorPoint((Center + Radius) / Spacing) + FIntVector(1);
        const FIntVector Size = High - Low + FIntVector(1);
        const int32 Count = Size.X * Size.Y * Size.Z;
        TArray<uint8> Fresh;
        Fresh.Reserve(Count);
        VisitBox(Low, High, [&](const FIntVector& P) { Fresh.Add(!Removed(P)); });
        Subtract(Center, Half, Rotation, WorkDistance);
        if (Dirty.IsEmpty()) return;

        FVoxelDoubleVectorBuffer Points;
        Points.Allocate(Count);
        int32 Index = 0;
        bool bNew = false;
        VisitBox(Low, High, [&](const FIntVector& P)
        {
            Fresh[Index] &= Removed(P);
            bNew |= Fresh[Index] != 0;
            Points.Set(Index++, Native.TransformPosition(FVector(P) * Spacing));
        });
        if (!bNew) return;

        const auto Values = Voxel::ExecuteSynchronously([&]
        {
            return Voxel::AsyncTask([&State, &Points]
            {
                FVoxelDependencyCollector Dependencies(STATIC_FNAME("Landform.Excavation"));
                const FVoxelQuery Query(0, *State.Layers, *State.SurfaceTypeTable, Dependencies);
                return Query.SampleVolumeLayer(State.Config->LayerToRender, Points);
            });
        });
        if (Values->Num() != Count) return;
        TArray<uint8> Solid;
        Solid.Reserve(Count);
        for (int32 I = 0; I < Count; ++I)
        {
            const float Value = (*Values)[I];
            if (!FMath::IsFinite(Value)) return;
            const FIntVector P = Low + FIntVector(I % Size.X, I / Size.X % Size.Y, I / (Size.X * Size.Y));
            Solid.Add(Value <= 0.f && !Removed(P));
            Fresh[I] &= Value <= 0.f;
        }
        Clean(Low, Size, Solid, Fresh, Fragments, WorkDistance);
    }

    void Publish(ACLPlanet& Planet)
    {
        for (const FIntVector& Key : Dirty)
        {
            FCLEditRegion& Region = Regions.FindChecked(Key);
            UVoxelStampComponent* Component = Region.Component.Get();
            if (!Component)
            {
                Component = NewObject<UVoxelStampComponent>(&Planet, NAME_None, RF_Transient);
                Component->SetupAttachment(Planet.TerrainStamp);
                Component->SetRelativeLocation(FVector(Key) * (Step * FRegionShape::Width));
                Region.Component = Component;
            }
            FVoxelShapeStamp Stamp;
            TVoxelInstancedStruct<FRegionShape> Shape(FRegionShape::StaticStruct());
            *Shape = Region.Shape;
            Stamp.Shape = Shape;
            Stamp.Layer = Planet.TerrainLayer ? Planet.TerrainLayer.Get() : UVoxelVolumeLayer::Default();
            Stamp.BlendMode = EVoxelVolumeBlendMode::Subtractive;
            Stamp.Behavior = EVoxelStampBehavior::AffectShape;
            Stamp.Smoothness = 0;
            Stamp.Priority = 1000000;
            Component->SetStamp(Stamp);
            if (!Component->IsRegistered()) Component->RegisterComponent();
        }
        Dirty.Reset();
    }
};

bool ACLPlanet::PreviewTerrainRecovery(TConstArrayView<FTransform> Boxes, FCLTerrainRecovery& Preview) const
{
    Preview = {};
    if (!IsInGameThread() || !TerrainStamp || !GetSamplingRuntime() || !IsRuntimeCreated() || VoxelSize <= 0) return false;
    const auto Runtime = GetRuntime();
    const auto State = Runtime ? Runtime->GetState() : nullptr;
    if (!State || !State->IsRendered()) return false;
    const FTransform Native = TerrainStamp->GetComponentTransform();
    const FCLBodyFrame Frame = SamplingWindow.bEnabled ? SamplingWindow.Frame() : FCLBodyFrame{};
    TArray<FTransform> Cells;
    for (const auto& Box : Boxes)
    {
        Cells.Emplace(Frame.BodyFromLocal * Native.GetRotation().Inverse() * Box.GetRotation(),
            Frame.NativeToBodyMeters(Native.InverseTransformPosition(Box.GetLocation())), Box.GetScale3D() * .02);
    }
    FCLTerrainEditState Empty;
    Empty.Step = double(VoxelSize) / FRegionShape::Divisions;
    const auto& Edits = TerrainEdits ? *TerrainEdits : Empty;
    return Edits.Measure(Cells, Frame, Native, *State, *GetSamplingRuntime(), Preview);
}

FString ACLPlanet::ExcavationLayout() const
{
    const FCLBodyFrame Frame = SamplingWindow.bEnabled ? SamplingWindow.Frame() : FCLBodyFrame{};
    return FString::Printf(TEXT("CL1/33/1024/%.17g/%s/%s"), double(VoxelSize) / FRegionShape::Divisions,
        *Frame.BodyToNativeCentimeters(FVector::ZeroVector).ToString(), *Frame.BodyFromLocal.ToString());
}

TConstArrayView<FCLTerrainPage> ACLPlanet::LastTerrainChange() const
{
    if (!TerrainEdits) return {};
    return TerrainEdits->Changes;
}

bool ACLPlanet::RestoreTerrainPage(const FCLTerrainPage& Page)
{
    if (!IsInGameThread() || !GetWorld() || !GetWorld()->IsGameWorld() || !TerrainStamp || VoxelSize <= 0
        || Page.Page < 0 || Page.Page > (FRegionShape::Count - 1) / 1024 || Page.Samples.IsEmpty()
        || (TerrainEdits && TerrainEdits->EditCount)) return false;
    for (const auto& Pair : Page.Samples)
        if (Pair.Key < 0 || Pair.Key >= 1024 || Page.Page * 1024 + Pair.Key >= FRegionShape::Count
            || Pair.Value < MIN_int16 || Pair.Value > 512) return false;
    if (!TerrainEdits) TerrainEdits = MakeShared<FCLTerrainEditState>();
    auto& Edits = *TerrainEdits;
    Edits.Step = double(VoxelSize) / FRegionShape::Divisions;
    auto& Shape = Edits.Regions.FindOrAdd(Page.Region).Shape;
    Shape.Step = Edits.Step;
    if (Shape.Field.IsEmpty()) Shape.Field.Init(MAX_int16, FRegionShape::Count);
    for (const auto& Pair : Page.Samples)
    {
        int16& Slot = Shape.Field[Page.Page * 1024 + Pair.Key];
        if (Slot != MAX_int16) return false;
        Slot = int16(Pair.Value);
    }
    Edits.Dirty.Add(Page.Region);
    return true;
}

void ACLPlanet::DiscardUnpublishedTerrainRestore()
{
    check(IsInGameThread());
    if (TerrainEdits && !TerrainEdits->EditCount && !TerrainEdits->Dirty.IsEmpty())
        TerrainEdits.Reset();
}

bool ACLPlanet::FinishTerrainRestore(int32 Count)
{
    if (!IsInGameThread() || Count <= 0 || !TerrainEdits || TerrainEdits->EditCount
        || TerrainEdits->Dirty.IsEmpty() || !IsVoxelWorldReady()) return false;
    TerrainEdits->EditCount = Count;
    TerrainEdits->Publish(*this);
    if (PendingTerrainEdits++ == 0)
    {
        bRestoreTerrainWaitForPCG = bWaitForPCG;
        bWaitForPCG = false;
    }
    OnNextStateRendered(FSimpleDelegate::CreateWeakLambda(this, [this]
    {
        if (--PendingTerrainEdits == 0) bWaitForPCG = bRestoreTerrainWaitForPCG;
    }));
    return true;
}

int32 ACLPlanet::GetTerrainEditCount() const
{
    return TerrainEdits ? TerrainEdits->EditCount : 0;
}

int32 ACLPlanet::GetExcavationRegionCount() const
{
    return TerrainEdits ? TerrainEdits->Regions.Num() : 0;
}

bool ACLPlanet::RemoveTerrainBox(const FVector& CenterMeters, const FVector& SizeMeters, const FQuat& Rotation,
    FCLTerrainRecovery* Recovery, FIntPoint Columns, const FCLTerrainClip* Clip, FCLTerrainPreparation* Preparation)
{
    if (Preparation) *Preparation = {};
    if (Recovery) *Recovery = {};
    if (!IsInGameThread() || !GetWorld() || !GetWorld()->IsGameWorld() || (GetNetMode() == NM_Client && Recovery)
        || !IsRuntimeCreated() || !IsVoxelWorldReady()
        || !TerrainStamp || !GetSamplingRuntime() || CenterMeters.ContainsNaN() || SizeMeters.ContainsNaN()
        || SizeMeters.GetMin() <= 0. || !Rotation.IsNormalized() || VoxelSize <= 0)
    {
        return false;
    }

    const double Start = FPlatformTime::Seconds();
    const FTransform Native = TerrainStamp->GetComponentTransform();
    if (!Native.GetScale3D().Equals(FVector::OneVector))
    {
        return false;
    }
    const FCLBodyFrame Frame = SamplingWindow.bEnabled ? SamplingWindow.Frame() : FCLBodyFrame{};
    const auto Runtime = GetRuntime();
    const auto State = Runtime ? Runtime->GetState() : nullptr;
    if (!State) return false;
    const FVector Center = Frame.BodyToNativeCentimeters(CenterMeters);
    const FQuat Orientation = Frame.BodyFromLocal.Inverse() * Rotation;
    TFunction<double(FVector)> NativeDistance;
    if (Clip)
    {
        if (!Clip->Distance || !Clip->BoxRange
            || Clip->BoxRange(CenterMeters*100., Rotation, SizeMeters*50.).Y <= 0.) return false;
        NativeDistance = [Clip,Frame](FVector P)
        {
            return Clip->Distance(Frame.NativeToBodyMeters(P)*100.);
        };
    }
    const double Step = double(VoxelSize) / FRegionShape::Divisions;
    // Bound the local inspection allocation and integer coordinates before
    // accepting an edit. Preserve the original request for chronological replay.
    if (SizeMeters.GetMax() * 100. > 32. * VoxelSize || Center.GetAbsMax() / Step > MAX_int32 - 1024.) return false;
    if (!TerrainEdits) TerrainEdits = MakeShared<FCLTerrainEditState>();
    FCLTerrainEditState Staged;
    Staged.Baseline = TerrainEdits.Get();
    auto& Edits = Preparation ? Staged : *TerrainEdits;
    if (TerrainEdits->Step && TerrainEdits->Step != Step) return false;
    Edits.Step = Step;
    TArray<FIntVector> Fragments;
    Edits.Changes.Reset();
    Edits.PageSlots.Reset();
    FCLTerrainRecovery Measured;
    if (Recovery)
    {
        if (Columns.X < 1 || Columns.Y < 1 || int64(Columns.X) * Columns.Y > 65536) return false;
        const FVector Cell = SizeMeters / FVector(Columns.X, Columns.Y, 1.);
        TArray<FTransform> Cells;
        for (int32 Y = 0; Y < Columns.Y; ++Y)
        for (int32 X = 0; X < Columns.X; ++X)
        {
            const FVector Offset = FVector(X + .5, Y + .5, .5) * Cell - SizeMeters * .5;
            Cells.Emplace(Rotation, CenterMeters + Rotation.RotateVector(Offset), Cell);
        }
        if (!Edits.Measure(Cells, Frame, Native, *State, *GetSamplingRuntime(), Measured)) return false;
    }
    // A thin protected wedge may be smaller than the sampling pitch.
    // Qualify whole-cell recovery analytically, independently of that pitch.
    if (Recovery && Clip)
    {
        const FVector Half = SizeMeters * 50. / FVector(Columns.X, Columns.Y, 1.);
        Measured.Materials.RemoveAll([&](const FCLRecoveredMaterial& Part)
        {
            return Clip->BoxRange(Part.CellCenterMeters*100.,Rotation,Half).X < -1.e-6;
        });
    }
    Edits.Apply(Center, SizeMeters * 50. + FVector(Step), Orientation, Native, *State, Fragments, NativeDistance);
    if (Edits.Dirty.IsEmpty()) return true;
    if (Recovery)
    {
        Measured.EditIndex = TerrainEdits->EditCount + 1;
        *Recovery = MoveTemp(Measured);
    }
    if (!Preparation) return PublishTerrainChange(Start);
    Preparation->Pages = MoveTemp(Staged.Changes);
    Preparation->Commit = [Weak = TWeakObjectPtr<ACLPlanet>(this), Base = TerrainEdits,
        Index = TerrainEdits->EditCount, Pending = MoveTemp(Staged)]() mutable
    {
        if (!IsInGameThread() || !Weak.IsValid() || Weak->TerrainEdits != Base || Base->EditCount != Index)
            return false;
        Base->Step = Pending.Step;
        Base->Dirty = MoveTemp(Pending.Dirty);
        for (const auto& Key : Base->Dirty)
            Base->Regions.Add(Key, MoveTemp(Pending.Regions.FindChecked(Key)));
        return Weak->PublishTerrainChange(FPlatformTime::Seconds());
    };
    return true;
}

bool ACLPlanet::PublishTerrainChange(double Start)
{
    ++TerrainEdits->EditCount;
    TerrainEdits->Publish(*this);
    // Publication normally waits for every generating PCG component in the world.
    // Let this local collision and mesh change publish independently of scenery.
    if (PendingTerrainEdits++ == 0)
    {
        bRestoreTerrainWaitForPCG = bWaitForPCG;
        bWaitForPCG = false;
    }
    // VPP moves these delegates onto the state that consumes the stamps.
    // Later edits can belong to a different state while this one is in flight.
    const double Accepted = FPlatformTime::Seconds();
    OnNextStateRendered(FSimpleDelegate::CreateWeakLambda(this, [this, Start, Accepted]
    {
        if (--PendingTerrainEdits == 0)
        {
            bWaitForPCG = bRestoreTerrainWaitForPCG;
        }
        UE_LOG(LogCLTerrainEditing, Log, TEXT("Landform edit accepted_ms=%.3f state_ms=%.3f pending=%d"),
            (Accepted - Start) * 1000., (FPlatformTime::Seconds() - Accepted) * 1000., PendingTerrainEdits);
    }));
    return true;
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGradeCutTest, "Landform.Excavation.GuidePlane",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLGradeCutTest::RunTest(const FString&)
{
    FCLTerrainEditState Edits;
    Edits.Step = 12.5;
    const FVector N = FQuat(FVector::RightVector,FMath::DegreesToRadians(10.)).GetAxisZ();
    const auto Grade = [N](FVector P){ return P.Dot(N); };
    const FVector Half(112.5);
    Edits.Subtract(FVector::ZeroVector, Half, FQuat::Identity, Grade);
    TestTrue(TEXT("Uphill corner is removed"), Edits.IsExcavated(FVector(75,0,0)));
    TestFalse(TEXT("Downhill corner is preserved"), Edits.IsExcavated(FVector(-75,0,0)));
    TestFalse(TEXT("Protected rock below grade"), Edits.IsExcavated(FVector(0,0,-25)));
    Edits.Subtract(FVector(0,0,-50), FVector(25), FQuat::Identity);
    Edits.Subtract(FVector::ZeroVector, Half, FQuat::Identity, Grade);
    TestTrue(TEXT("Prior excavation stays open"), Edits.IsExcavated(FVector(0,0,-50)));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLRoundCutTest, "Landform.Excavation.RoundStops",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLRoundCutTest::RunTest(const FString&)
{
    for (bool Sphere : {false,true})
    for (double Side : {1., -1.})
    {
        FCLTerrainEditState Edits;
        Edits.Step=12.5;
        Edits.Subtract(FVector::ZeroVector,FVector(150.),FQuat::Identity,[=](FVector P)
        {
            return Side*((Sphere ? P.Length() : P.Size2D())-80.);
        });
        TestEqual(TEXT("Interior"),Edits.IsExcavated(FVector(25.,25.,0.)),Side<0.);
        TestEqual(TEXT("Outside"),Edits.IsExcavated(FVector(100.,0.,0.)),Side>0.);
        TestEqual(TEXT("Axial extent"),Edits.IsExcavated(FVector(0.,0.,100.)),Sphere==(Side>0.));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLRegionUnionTest, "Landform.Excavation.RegionUnion",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLRegionUnionTest::RunTest(const FString&)
{
    FCLTerrainEditState Edits;
    Edits.Step = 12.5;
    const FVector Half(62.5);
    const FQuat Rotation(FVector::UpVector, .37);
    const FVector Axis = Rotation.GetAxisX();
    Edits.Subtract(-50. * Axis, Half, Rotation);
    Edits.Subtract(50. * Axis, Half, Rotation);
    TestEqual(TEXT("Two cuts straddling three tile planes"), Edits.Regions.Num(), 8);
    for (const auto& Entry : Edits.Regions)
    {
        const FVector Origin = FVector(Entry.Key) * 400.;
        TestEqual(TEXT("Shared sample agrees on all eight tiles"), Entry.Value.Shape.Distance(-Origin), -12.5f);
    }
    const auto Distance = [&](const FVector& P)
    {
        const FIntVector Key = TileOf(FloorPoint(P / Edits.Step));
        return Edits.Regions.FindChecked(Key).Shape.Distance(P - FVector(Key) * 400.);
    };
    for (int32 Y = -50; Y <= 50; Y += 5)
    for (int32 X = -100; X <= 100; X += 5)
    {
        TestTrue(TEXT("Rotated excavation has no internal skin"), Distance(Rotation.RotateVector(FVector(X,Y,50))) < 0.f);
    }
    Edits.Dirty.Reset();
    Edits.Subtract(50. * Axis, Half, Rotation);
    TestTrue(TEXT("Duplicate does not republish"), Edits.Dirty.IsEmpty());
    Edits.Subtract(50. * Axis + 100. * Rotation.GetAxisY(), Half, Rotation);
    TestTrue(TEXT("L-shaped cut preserves inside corner"), Distance(-50. * Axis + 100. * Rotation.GetAxisY()) > 0.f);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLFragmentTest, "Landform.Excavation.LocalCleanup",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLFragmentTest::RunTest(const FString&)
{
    FCLTerrainEditState Edits;
    Edits.Step = 12.5;
    TArray<uint8> Solid, Fresh;
    Solid.Init(0, 343);
    Fresh.Init(0, 343);
    const auto Index = [](int32 X, int32 Y) { return X + 7 * Y + 49 * 3; };
    Solid[Index(1,1)] = 1;
    Solid[Index(3,1)] = Solid[Index(4,1)] = 1;
    Fresh[Index(3,2)] = 1;
    for (int32 X = 0; X <= 6; ++X) Solid[Index(X,5)] = 1;
    Solid[Index(3,4)] = 1;
    for (int32 X : {2,4})
    {
        Fresh[Index(X,4)] = 1;
        Edits.Subtract(FVector(X,4,3) * 50., FVector(27.5), FQuat::Identity);
    }
    TArray<FIntVector> Fragments;
    Edits.Clean(FIntVector::ZeroValue, FIntVector(7), Solid, Fresh, Fragments);
    TestEqual(TEXT("Only new island and bracketed spur"), Fragments.Num(), 3);
    TestTrue(TEXT("Island"), Edits.Removed({3,1,3}) && Edits.Removed({4,1,3}));
    TestTrue(TEXT("Spur"), Edits.Removed({3,4,3}));
    TestFalse(TEXT("Old isolated sample preserved"), Edits.Removed({1,1,3}));
    TestFalse(TEXT("Wall preserved"), Edits.Removed({3,5,3}));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLSlabTest, "Landform.Excavation.DetachedSlab",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLSlabTest::RunTest(const FString&)
{
    // FirstPlanet at (-10550, 31700, 128400) cm. Restore the inferred
    // one-sample bridge B between the captured 2x2 slab and the wall.
    const char* Rows[] = {
        ".......", ".......", ".......", ".......", ".......", ".......",
        "......X", ".......", "..XXBX.", "..XX.XX", "......X", "......X",
        "......X", ".......", ".......", ".......", ".......", "......."
    };
    const FIntVector Low(-213, 632, 2567);
    const FIntVector Size(7, 6, 3);
    FCLTerrainEditState Edits;
    Edits.Step = 12.5;
    TArray<uint8> Solid, Fresh;
    VisitBox(FIntVector::ZeroValue, Size - FIntVector(1), [&](const FIntVector& I)
    {
        Solid.Add(Rows[I.Y + Size.Y * I.Z][I.X] != '.');
        Fresh.Add(I == FIntVector(4,2,2));
        if (!Solid.Last()) Edits.Subtract(FVector(Low + I) * 50., FVector(27.5), FQuat::Identity);
    });
    TArray<FIntVector> Fragments;
    Edits.Clean(Low, Size, Solid, Fresh, Fragments);
    TestEqual(TEXT("One bridge and four detached samples"), Fragments.Num(), 5);
    for (int32 X : {2,3})
    for (int32 Y : {2,3})
    {
        TestTrue(TEXT("Slab cleared"), Edits.Removed(Low + FIntVector(X,Y,1)));
    }
    TestTrue(TEXT("Bridge trimmed"), Edits.Removed(Low + FIntVector(4,2,1)));
    TestFalse(TEXT("Wall tip survives"), Edits.Removed(Low + FIntVector(5,2,1)));
    return true;
}
#endif
