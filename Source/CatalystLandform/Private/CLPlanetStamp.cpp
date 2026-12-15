#include "CLPlanetStamp.h"
#include "Async/ParallelFor.h"
#include "Containers/ChunkedArray.h"
#include "VoxelQuery.h"
#include "VoxelLinearColorMetadata.h"
#include "UObject/StrongObjectPtr.h"
#include "CLPlanetShape.h"
#include "Heightmap/VoxelHeightmap.h"
#include "Heightmap/VoxelHeightmap_Height.h"
#include "VoxelStampUtilities.h"
#include "Surface/VoxelSurfaceTypeBlendBuilder.h"
#include "Scene/CLBodyFrame.h"
#include "Scene/CLScene.h"
#include "Shape/VoxelCubeShape.h"
#include "Shape/VoxelShapeFunctionLibrary.h"
#include "VoxelBlendModeUtilities.h"
#include "Engine/World.h"

// Cache only immutable per-recipe inputs. Composition, sculpt stamps, material
// queries and collision still see the current VPP layer on every evaluation.
class FCLBaseDistanceCache
{
    struct FKey
    {
        FVector Start;
        FIntVector Min;
        FIntVector Max;
        float Step;
        FVector Position;
        FQuat4f Rotation;
        FVector3f Scale;
        bool operator==(const FKey&) const = default;
        friend uint32 GetTypeHash(const FKey& Key)
        {
            return HashCombineFast(GetTypeHash(Key.Start), GetTypeHash(Key.Min));
        }
    };
    struct FTile
    {
        FCriticalSection Mutex;
        TSharedPtr<const FVoxelFloatBuffer> Distances;
    };
    struct FTileSet
    {
        FCriticalSection Mutex;
        TMap<FKey, TSharedPtr<FTile>> Tiles;

        TArray<FKey> Slots;
        int32 Oldest = 0;
    };
    FTileSet Mesh;
    FTileSet Small;

    // VPP partitions a surface into different rectangles as its sparse
    // bounds change. Their four-sample groups still share exact positions.
    struct FGroupKey
    {
        FIntVector Origin;
        int32 Step;
        bool operator==(const FGroupKey&) const = default;
        friend uint32 GetTypeHash(const FGroupKey& Key)
        {
            return HashCombineFast(GetTypeHash(Key.Origin), GetTypeHash(Key.Step));
        }
    };
    struct FGroup
    {
        FGroupKey Key;
        float Values[64];
    };
    FRWLock GroupLock;
    TOptional<FVoxelVolumeTransform> GroupTransform;
    TMap<FGroupKey, int32> GroupIndices;
    TChunkedArray<FGroup> Groups;
    int32 OldestGroup = 0;

public:
    FVoxelFloatBuffer SampleGrid(const FVoxelVolumeBulkQuery& Query, const FVoxelVolumeTransform& Transform,
        TFunctionRef<FVoxelFloatBuffer(const FVoxelDoubleVectorBuffer&)> Compute)
    {
        const auto Points = FVoxelStampUtilities::ComputePositions(Query, Transform);
        const FIntVector Size = Query.Indices.Max - Query.Indices.Min;
        // Restrict sharing to integer centimetre grids. Fractional offsets
        // and other transforms retain their original VPP sampling path.
        if (Query.Query.LOD > 2 || Query.Num() > 65536 || ((Size.X | Size.Y | Size.Z) & 3)
            || Query.Step < 1.f || Query.Step > 4096.f || Query.Step != FMath::FloorToFloat(Query.Step)
            || Query.Start.GetAbsMax() > 1.e9 || Query.Indices.Min.GetMin() < 0 || Query.Indices.Max.GetMax() > 65536
            || Query.Start != FVector(FIntVector(Query.Start)))
        {
            return Compute(Points);
        }
        const int32 Step = int32(Query.Step);
        const FIntVector Origin = FIntVector(Query.Start) + Query.Indices.Min * Step;
        // The cell generator includes a one-cell apron. Keep unrelated
        // scenery lattices from evicting the moving mesh and collision data.
        const auto Aligned = [Step](int32 Coordinate) { return (Coordinate + Step) % (4 * Step) == 0; };
        if (!Aligned(Origin.X) || !Aligned(Origin.Y) || !Aligned(Origin.Z)) return Compute(Points);
        struct FMissing
        {
            FGroupKey Key;
            int32 Index;
        };
        TArray<FMissing> Missing;
        FVoxelFloatBuffer Result;
        Result.Allocate(Query.Num());
        // VPP bulk buffers are X-major within the requested indices.
        const auto Visit = [&](int32 Index, auto&& Copy)
        {
            for (int32 Z = 0; Z < 4; ++Z)
            for (int32 Y = 0; Y < 4; ++Y)
            for (int32 X = 0; X < 4; ++X)
            {
                Copy(Index + X + Size.X * (Y + Size.Y * Z), X + 4 * (Y + 4 * Z));
            }
        };
        const auto Compatible = [&]
        {
            return !GroupTransform || (GroupTransform->Position == Transform.Position
                && GroupTransform->Rotation == Transform.Rotation && GroupTransform->Scale == Transform.Scale);
        };
        bool bCompatible;
        {
            FReadScopeLock Lock(GroupLock);
            bCompatible = Compatible();
            if (bCompatible)
            {
                for (int32 Z = 0; Z < Size.Z; Z += 4)
                for (int32 Y = 0; Y < Size.Y; Y += 4)
                for (int32 X = 0; X < Size.X; X += 4)
                {
                    const FGroupKey Key{Origin + FIntVector(X, Y, Z) * Step, Step};
                    const int32 Index = X + Size.X * (Y + Size.Y * Z);
                    if (const int32* Slot = GroupIndices.Find(Key))
                    {
                        const FGroup& Group = Groups[*Slot];
                        Visit(Index, [&](int32 I, int32 J) { Result.Set(I, Group.Values[J]); });
                    }
                    else
                    {
                        Missing.Add({Key, Index});
                    }
                }
            }
        }
        if (!bCompatible) return Compute(Points);
        if (Missing.IsEmpty()) return Result;

        // Batch all cold groups together and leave the lock free while
        // sampling. A concurrent fill is harmless for an immutable stamp.
        FVoxelDoubleVectorBuffer Cold;
        Cold.Allocate(Missing.Num() * 64);
        for (int32 K = 0; K < Missing.Num(); ++K)
        {
            Visit(Missing[K].Index, [&](int32 I, int32 J) { Cold.Set(64 * K + J, Points[I]); });
        }
        const auto Values = Compute(Cold);
        for (int32 K = 0; K < Missing.Num(); ++K)
        {
            Visit(Missing[K].Index, [&](int32 I, int32 J) { Result.Set(I, Values[64 * K + J]); });
        }
        FWriteScopeLock Lock(GroupLock);
        if (!GroupTransform) GroupTransform = Transform;
        if (!Compatible()) return Result;
        constexpr int32 Capacity = 262144; // 64 MiB of samples, plus keys and indices
        for (int32 K = 0; K < Missing.Num(); ++K)
        {
            const FMissing& Item = Missing[K];
            if (GroupIndices.Contains(Item.Key)) continue;
            int32 Slot;
            if (Groups.Num() == Capacity)
            {
                Slot = OldestGroup;
                GroupIndices.Remove(Groups[Slot].Key);
                OldestGroup = (OldestGroup + 1) % Capacity;
            }
            else
            {
                Slot = Groups.Add();
            }
            FGroup& Group = Groups[Slot];
            Group.Key = Item.Key;
            for (int32 J = 0; J < 64; ++J) Group.Values[J] = Values[64 * K + J];
            GroupIndices.Add(Item.Key, Slot);
        }
        return Result;
    }

public:
    struct FVertex
    {
        FVoxelSurfaceTypeBlend Surface;
        FLinearColor Rock;
        float Distance;
    };

    // The mesher revisits the same vertices after a nearby subtraction.
    // Compare exact stamp-local positions so newly exposed vertices always
    // evaluate the recipe at their own coordinates.
    bool SampleVertices(const FVoxelDoubleVectorBuffer& Positions, TArray<FVertex>& Out,
        TFunctionRef<bool(const FVoxelDoubleVectorBuffer&, TArrayView<FVertex>)> Compute)
    {
        Out.SetNum(Positions.Num());
        TArray<int32> Missing;
        {
            FReadScopeLock Lock(VertexLock);
            for (int32 Index = 0; Index < Positions.Num(); ++Index)
            {
                if (const FVertex* Cached = Vertices.Find(Positions[Index]))
                {
                    Out[Index] = *Cached;
                }
                else
                {
                    Missing.Add(Index);
                }
            }
        }
        if (Missing.IsEmpty())
        {
            return true;
        }
        FVoxelDoubleVectorBuffer Points;
        Points.Allocate(Missing.Num());
        for (int32 I = 0; I < Missing.Num(); ++I)
        {
            Points.Set(I, Positions[Missing[I]]);
        }
        TArray<FVertex> Values;
        Values.SetNum(Missing.Num());
        if (!Compute(Points, Values))
        {
            return false;
        }
        FWriteScopeLock Lock(VertexLock);
        for (int32 I = 0; I < Missing.Num(); ++I)
        {
            Out[Missing[I]] = Values[I];
            const FVector Point = Points[I];
            if (Vertices.Contains(Point))
            {
                continue;
            }
            constexpr int32 Capacity = 131072;
            if (VertexSlots.Num() == Capacity)
            {
                Vertices.Remove(VertexSlots[OldestVertex]);
                VertexSlots[OldestVertex] = Point;
                OldestVertex = (OldestVertex + 1) % Capacity;
            }
            else
            {
                VertexSlots.Add(Point);
            }
            Vertices.Add(Point, Values[I]);
        }
        return true;
    }

private:
    FRWLock VertexLock;
    TMap<FVector, FVertex> Vertices;
    TArray<FVector> VertexSlots;
    int32 OldestVertex = 0;

public:
    TSharedPtr<const FVoxelFloatBuffer> Get(const FVoxelVolumeBulkQuery& Query, const FVoxelVolumeTransform& Transform,
        TFunctionRef<FVoxelFloatBuffer()> Compute)
    {
        const FKey Key{Query.Start, Query.Indices.Min, Query.Indices.Max, Query.Step,
            Transform.Position, Transform.Rotation, Transform.Scale};
        const bool bSmall = Query.Num() <= 4096;
        FTileSet& Set = bSmall ? Small : Mesh;
        TSharedPtr<FTile> Tile;
        {
            FScopeLock Lock(&Set.Mutex);
            Tile = Set.Tiles.FindRef(Key);
            if (!Tile)
            {
                const int32 Capacity = bSmall ? 4096 : 64;
                if (Set.Slots.Num() == Capacity)
                {
                    Set.Tiles.Remove(Set.Slots[Set.Oldest]);
                    Set.Slots[Set.Oldest] = Key;
                    Set.Oldest = (Set.Oldest + 1) % Capacity;
                }
                else
                {
                    Set.Slots.Add(Key);
                }
                Tile = MakeShared<FTile>();
                Set.Tiles.Add(Key, Tile);
            }
        }
        // Collision, scenery and rendering may request the same cold tile.
        // Only serialise those callers. Sampling is synchronous and invokes
        // the base scene directly without re-entering the VPP layer.
        FScopeLock Lock(&Tile->Mutex);
        if (!Tile->Distances)
        {
            Tile->Distances = MakeShared<FVoxelFloatBuffer>(Compute());
        }
        return Tile->Distances;
    }
};

bool FCLSphericalHeightmapPlacement::ToChart(double Radius, const FVector& Direction, FVector2D& Chart) const
{
    if (bPlanar)
    {
        const FVector2D D = FVector2D(Direction)-Center;
        Chart = FVector2D(D.X*TangentX.X+D.Y*TangentX.Y,-D.X*TangentX.Y+D.Y*TangentX.X);
        return true;
    }
    FCLPlanetShape Map;
    Map.Radius = ChartRadius > 0 ? ChartRadius : Radius;
    Map.AnchorDirection = Anchor;
    Map.ChartXAxis = TangentX;
    return Map.ToChart(Direction, Chart);
}

FVector FCLSphericalHeightmapPlacement::FromChart(double Radius, const FVector2D& Chart) const
{
    FCLPlanetShape Map;
    Map.Radius = ChartRadius > 0 ? ChartRadius : Radius;
    Map.AnchorDirection = Anchor;
    Map.ChartXAxis = TangentX;
    return Map.FromChart(Chart);
}

namespace {
FVoxelSurfaceTypeBlendBuffer NativeMaterialTypes(TConstArrayView<FCLMaterialSample> Samples,const FCLCompiledSurfaceLibrary& Library)
{
    FVoxelSurfaceTypeBlendBuffer Out;Out.Allocate(Samples.Num());FVoxelSurfaceTypeBlendBuilder Builder;
    for(int32 I=0;I<Samples.Num();++I)
    {
        Builder.Reset();for(int32 K=0;K<Library.NativeTypes.Num();++K)if(Samples[I].Surfaces.Values[K]>0)Builder.AddLayer(Library.NativeTypes[K],Samples[I].Surfaces.Values[K]);
        FVoxelSurfaceTypeBlend Blend;Builder.Build(Blend);Out.Set(I,Blend);
    }
    return Out;
}
}

class FCLRockMetadataBinding
{
public:
    explicit FCLRockMetadataBinding(UVoxelLinearColorMetadata* Value):Asset(Value){}
    TStrongObjectPtr<UVoxelLinearColorMetadata> Asset;
};

double FCLPlanetStampRuntime::FSource::Weight(double Radius, const FVector& Direction, FVector2D& Chart) const
{
    return Direction.ContainsNaN() || (!Placement.bPlanar && Direction.IsNearlyZero()) ? 0 : WeightNormalized(Radius, Placement.bPlanar ? Direction : Direction.GetSafeNormal(), Chart);
}

double FCLPlanetStampRuntime::FSource::WeightNormalized(double Radius, const FVector& Direction, FVector2D& Chart) const
{
    if (Direction.ContainsNaN() || (!Placement.bPlanar && (Direction.IsNearlyZero() ||
        FVector::DotProduct(Direction, Placement.Anchor) < CapCosine))) return 0;
    if (!Placement.ToChart(Radius, Direction, Chart)) return 0;
    const FVector2D Local(Chart.X / Placement.Scale.X, Chart.Y / Placement.Scale.Y);
    // VPP reserves a pixel border for its native bilinear/bicubic sampler.
    const double Margin = FMath::Min(
        FMath::Min(Local.X - SafeMin.X, SafeMax.X - Local.X) * Placement.Scale.X,
        FMath::Min(Local.Y - SafeMin.Y, SafeMax.Y - Local.Y) * Placement.Scale.Y);
    const double T = FMath::Clamp(Margin / Placement.EdgeFalloff, 0.0, 1.0);
    return T * T * (3 - 2 * T);
}

bool FCLPlanetStampRuntime::Initialize(FVoxelDependencyCollector& Dependencies)
{
    check(IsInGameThread());
    NativeShapes=GetDefault<UVoxelShapeFunctionLibrary>();
    RuntimeMetadata=Stamp.MetadataOverrides.CreateRuntime();
    if (!FMath::IsFinite(Stamp.Radius) || Stamp.Radius < 1000) return false;
    if(Stamp.Window.bEnabled)
    {
        FString Error;
        if(!Stamp.Window.Validate(Error)||!Stamp.bUseRecipe||Stamp.bPlanarSources||!Stamp.Placements.IsEmpty()||Stamp.bSectionPreview)
        return false;
        SamplingFrame=Stamp.Window.Frame();
    }
    if(Stamp.bSectionPreview&&(!FMath::IsFinite(Stamp.SectionWidthMeters)||Stamp.SectionWidthMeters<1||!FMath::IsFinite(Stamp.SectionReferenceRadiusMeters)||Stamp.SectionReferenceRadiusMeters<=0))return false;
    if(Stamp.bCaveInspectionPreview&&(Stamp.bSectionPreview||Stamp.Window.bEnabled||!Stamp.bUseRecipe))return false;
    Extent = Stamp.Radius;
    if (Stamp.bUseRecipe)
    {
        FString Error;
        RecipePlan = Stamp.CompiledRecipe ? Stamp.CompiledRecipe : FCLPlanetCompiler::Compile(Stamp.Recipe, Error);
        if (!RecipePlan) return false;
        if(RecipePlan->Rock||(RecipePlan->MaterialLayers&&RecipePlan->MaterialLayers->HasDeposits()))
        {
            auto* Asset=LoadObject<UVoxelLinearColorMetadata>(nullptr,FCLCompiledRock::PropertiesAssetPath());if(!Asset)return false;
            RockBinding=MakeShared<FCLRockMetadataBinding>(Asset);RockMetadata=FVoxelMetadataRef(Asset);
        }
        Extent += FMath::Max(FMath::Abs(RecipePlan->MinimumHeightMeters), FMath::Abs(RecipePlan->MaximumHeightMeters)) * 100;
    }
    if(Stamp.bCaveInspectionPreview&&(!RecipePlan||!RecipePlan->Caves||!RecipePlan->Caves->Cutters))return false;
    for (const FCLSphericalHeightmapPlacement& Placement : Stamp.Placements)
    {
        UVoxelHeightmap* Heightmap = Placement.Source.Heightmap;
        if (!Heightmap || !Heightmap->Height || Placement.Scale.GetMin() <= 0 || Placement.EdgeFalloff <= 0) return false;
        const auto Data = Heightmap->Height->GetData();
        if (!Data || Data->SizeX < 4 || Data->SizeY < 4 || Heightmap->ScaleXY <= 0) return false;
        FSource Source;
        Source.Placement = Placement;
        Source.Ref = FVoxelStampRef::New(Placement.Source);
        Source.Runtime = StaticCastSharedPtr<FVoxelHeightmapStampRuntime>(
            FVoxelStampRuntime::Create(GetWorld(), Source.Ref, GetComponent()));
        if (!Source.Runtime) return false;
        Source.SafeMin = (FVector2D(1, 1) - FVector2D(Data->SizeX, Data->SizeY) * .5) * Heightmap->ScaleXY;
        Source.SafeMax = (FVector2D(Data->SizeX - 2.0001, Data->SizeY - 2.0001) -
            FVector2D(Data->SizeX, Data->SizeY) * .5) * Heightmap->ScaleXY;
        const FVector2D Corner(FMath::Max(FMath::Abs(Source.SafeMin.X), FMath::Abs(Source.SafeMax.X)) * Placement.Scale.X,
            FMath::Max(FMath::Abs(Source.SafeMin.Y), FMath::Abs(Source.SafeMax.Y)) * Placement.Scale.Y);
        Source.CapCosine = FMath::Cos(FMath::Min(Corner.Size() / (Placement.ChartRadius > 0 ? Placement.ChartRadius : Stamp.Radius), UE_PI));
        // Native compressed caches store raw uint16 extrema. Normalize them
        // exactly like the native sampler before computing our volume bounds.
        const double Unit = Data->bIsUINT16 ? 1.0 / 65535 : 1.0;
        const double Low = (Data->DataMin * Unit * Data->InternalScaleZ + Data->InternalOffsetZ) * Source.Runtime->ScaleZ + Source.Runtime->OffsetZ;
        const double High = (Data->DataMax * Unit * Data->InternalScaleZ + Data->InternalOffsetZ) * Source.Runtime->ScaleZ + Source.Runtime->OffsetZ;
        if (!FMath::IsFinite(Low) || !FMath::IsFinite(High)) return false;
        Extent += FMath::Max(FMath::Abs(Low), FMath::Abs(High)) * Placement.Scale.Z +
            FMath::Abs(Placement.HeightOffset) + Placement.Source.Smoothness;
        Sources.Add(MoveTemp(Source));
    }
    if (RecipePlan)
    {
        Extent = Stamp.Radius;
        if (Sources.IsEmpty() && !Stamp.bPlanarSources && RecipePlan->Coordinates != ECLTerrainCoordinates::LocalPatch &&
            FMath::IsNearlyEqual(Stamp.Radius, RecipePlan->RadiusMeters * 100., 1.e-6))
        {
            FString Error;
            Scene = FCLScene::FromPlanet(RecipePlan, Error);
            if (!Scene) return false;
            const UWorld* World = GetWorld().Resolve();
            if (World && World->IsGameWorld() && !Stamp.bSectionPreview && !Stamp.bCaveInspectionPreview)
            {
                BaseDistances = MakeShared<FCLBaseDistanceCache>();
            }
        }
        if((RecipePlan->MaterialLayers||RecipePlan->Volumes||(RecipePlan->Caves&&RecipePlan->Caves->Cutters)||Stamp.Window.bEnabled)&&!Scene)return false; // Shared body-space composition requires a whole-body scene.
    }
    if(Stamp.bCaveInspectionPreview&&Stamp.CaveInspectionDomain.IsValid())
    {
        const auto* Domain=RecipePlan->Caves->InspectionDomains.FindByPredicate([&](const auto& D){return D.Id==Stamp.CaveInspectionDomain;});
        if(!Domain)return false;InspectionCutters=RecipePlan->Caves->Cutters->Select(Domain->Networks);
    }
    else if(Stamp.bCaveInspectionPreview&&Stamp.CaveInspectionNetwork.IsValid())
    {
        InspectionCutters=RecipePlan->Caves->Cutters->Select(Stamp.CaveInspectionNetwork);
        if(!InspectionCutters->Bounds().IsValid)return false;
    }
    return true;
}

FVector FCLPlanetStampRuntime::SectionToBodyMeters(const FVector& P,double Reference)
{
    const double Arc=FVector2D(P.X,P.Y).Size(),A=Arc/Reference;
    const double S=Arc>1.e-10?FMath::Sin(A)/Arc:1./Reference;
    return FVector(P.X*S,P.Y*S,FMath::Cos(A))*P.Z;
}
FVoxelBox FCLPlanetStampRuntime::GetLocalBounds() const
{
    if(Stamp.bCaveInspectionPreview&&RecipePlan&&RecipePlan->Caves&&RecipePlan->Caves->Cutters)
    {const auto& Cutters=InspectionCutters?InspectionCutters:RecipePlan->Caves->Cutters;const auto Bounds=Cutters->Bounds();return FVoxelBox(Bounds.Min*100,Bounds.Max*100);}
    if(Stamp.Window.bEnabled)return FVoxelBox(Stamp.Window.BoundsCm());
    if(Stamp.bSectionPreview)
    {
        const double H=Stamp.SectionWidthMeters*50.;
        return FVoxelBox(FVector(-H,-H,0),FVector(H,H,Extent));
    }
    return FVoxelBox(-Extent,Extent);
}

FVoxelFloatBuffer FCLPlanetStampRuntime::SampleHeights(const FVoxelQuery& Query, const FVoxelDoubleVectorBuffer& Directions) const
{
    FVoxelFloatBuffer Heights;
    Heights.Allocate(Directions.Num());
    TArray<FVector> UnitDirections;
    TArray<double> Samples;
    if (RecipePlan)
    {
        UnitDirections.SetNumUninitialized(Directions.Num());
        for (int32 I = 0; I < Directions.Num(); ++I) UnitDirections[I] = Directions[I];
        RecipePlan->SampleHeightsMeters(UnitDirections, Samples);
    }
    for (int32 I = 0; I < Heights.Num(); ++I)
        Heights.Set(I, RecipePlan ? Samples[I] * 100 : 0);
    ApplySources(Query, Directions, Heights);
    // A recipe radius is the outer sky boundary, including native stamp output.
    if (RecipePlan) for (int32 I = 0; I < Heights.Num(); ++I) Heights.Set(I, FMath::Min(Heights[I], 0.f));
    return Heights;
}

FVoxelFloatBuffer FCLPlanetStampRuntime::SampleExteriorHeights(const FVoxelQuery& Query, const FVoxelDoubleVectorBuffer& Directions) const
{
    auto Heights = SampleHeights(Query, Directions);
    if (!RecipePlan || !RecipePlan->BaseVolume) return Heights;

    TArray<FVector> BodyDirections;
    TArray<double> Meters;
    BodyDirections.Reserve(Directions.Num());
    Meters.Reserve(Directions.Num());
    for (int32 Index = 0; Index < Directions.Num(); ++Index)
    {
        BodyDirections.Add(Directions[Index]);
        Meters.Add(Heights[Index] * .01);
    }
    RecipePlan->ResolveExteriorHeights(BodyDirections, Meters);
    for (int32 Index = 0; Index < Directions.Num(); ++Index)
        Heights.Set(Index, Meters[Index] * 100.);
    return Heights;
}

void FCLPlanetStampRuntime::ApplySources(const FVoxelQuery& Query, const FVoxelDoubleVectorBuffer& Directions, FVoxelFloatBuffer& Heights) const
{
    TArray<FVector> Units;Units.SetNumUninitialized(Directions.Num());
    for(int32 I=0;I<Directions.Num();++I)Units[I]=Stamp.bPlanarSources?Directions[I]:Directions[I].GetSafeNormal();
    for(const FSource& Source:Sources)
    {
        TArray<int32> Indices;TArray<FVector2D> Charts;TArray<float> Weights;
        for(int32 I=0;I<Units.Num();++I)
        {
            FVector2D Chart;const double W=Source.WeightNormalized(Stamp.Radius,Units[I],Chart);
            if(W>0){Indices.Add(I);Charts.Add(Chart);Weights.Add(W);}
        }
        if(Indices.IsEmpty())continue;
        FVoxelDoubleVector2DBuffer Positions;Positions.Allocate(Indices.Num());
        FVoxelFloatBuffer Next;Next.Allocate(Indices.Num());
        for(int32 I=0;I<Indices.Num();++I){Positions.Set(I,Charts[I]);Next.Set(I,Heights[Indices[I]]);}
        FVoxelHeightTransform Transform;
        Transform.Scale=FVector2f(Source.Placement.Scale.X,Source.Placement.Scale.Y);
        Transform.ScaleZ=Source.Placement.Scale.Z;Transform.OffsetZ=Source.Placement.HeightOffset;
        const auto NativeQuery=FVoxelHeightSparseQuery::Create(Query,Next.View(),{},FVoxelMetadataMap(),Positions,false,{});
        Source.Runtime->Apply(NativeQuery,Transform);
        for(int32 I=0;I<Indices.Num();++I)Heights.Set(Indices[I],FMath::Lerp(Heights[Indices[I]],Next[I],Weights[I]));
    }
}

FVoxelFloatBuffer FCLPlanetStampRuntime::SampleDistances(const FVoxelQuery& Query, const FVoxelDoubleVectorBuffer& Positions) const
{
    if(Stamp.bSectionPreview)
    {
        FVoxelFloatBuffer Distances;Distances.Allocate(Positions.Num());
        TArray<FVector3d> Body;TArray<FVector> Local;Body.Reserve(Positions.Num());Local.Reserve(Positions.Num());
        FVoxelDoubleVectorBuffer ClipPositions;ClipPositions.Allocate(Positions.Num());
        for(int32 I=0;I<Positions.Num();++I)
        {
            const FVector P=Positions[I]*.01;Body.Add(SectionToBodyMeters(P,Stamp.SectionReferenceRadiusMeters));Local.Add(FVector(P.X,P.Y,0));
            ClipPositions.Set(I,Positions[I]-FVector(0,0,Extent*.5));
        }
        if(Scene)
        {
            TArray<FCLSceneShapeSample> S;FString Error;checkf(Scene->SampleShape({Body},S,Error),TEXT("Section scene query failed: %s"),*Error);
            for(int32 I=0;I<Positions.Num();++I)Distances.Set(I,S[I].FieldMeters*100);
        }
        else
        {
            TArray<double> H;
            if(RecipePlan&&RecipePlan->Coordinates==ECLTerrainCoordinates::LocalPatch)RecipePlan->SampleLocalHeightsMeters(Local,H);
            else {TArray<FVector> D;for(const auto& P:Body)D.Add(P);RecipePlan->SampleHeightsMeters(D,H);}
            for(int32 I=0;I<Positions.Num();++I)Distances.Set(I,Positions[I].Z-Stamp.Radius-H[I]*100);
        }
        FVoxelCubeShape Clip;Clip.Size=FVector(Stamp.SectionWidthMeters*100,Stamp.SectionWidthMeters*100,Extent);
        FVoxelFloatBuffer Box;Box.Allocate(Positions.Num());Clip.Sample(Box.View(),ClipPositions);
        for(int32 I=0;I<Positions.Num();++I)Distances.Set(I,FVoxelBlendModeUtilities::ComputeDistance(FVoxelVolumeTransform(),Distances[I],Box[I],EVoxelVolumeBlendMode::Intersect,true,0,nullptr));
        return Distances;
    }
    if (Scene)
    {
        FVoxelFloatBuffer Distances;
        Distances.Allocate(Positions.Num());
        const FCLBodyFrame& Frame = SamplingFrame;
        constexpr int32 BatchSize = 512;
        const int32 Batches = FMath::DivideAndRoundUp(Positions.Num(), BatchSize);
        const auto SampleBatch = [&](int32 Batch)
        {
            const int32 Start = Batch * BatchSize;
            const int32 Count = FMath::Min(BatchSize, Positions.Num() - Start);
            TArray<FVector3d> BodyPositions;
            BodyPositions.Reserve(Count);
            for (int32 I = 0; I < Count; ++I)
            {
                const FVector P=Frame.NativeToBodyMeters(Positions[Start+I]);
                BodyPositions.Add(P);
            }
            TArray<FCLSceneShapeSample> Samples;
            FString Error;
            const bool bSampled = Stamp.bCaveInspectionPreview?Scene->SampleCaveVoid({BodyPositions},Samples,Error,InspectionCutters.Get()):Scene->SampleShape({BodyPositions}, Samples, Error);
            checkf(bSampled, TEXT("Compiled point scene query failed: %s"), *Error);
            for (int32 I = 0; I < Count; ++I)
            {
                check(Samples[I].State == ECLSceneSampleState::Known);
                Distances.Set(Start + I, Samples[I].FieldMeters * 100.);
            }
        };
        // A single VPP worker can own multiple stacked mesh chunks. Split
        // large tiles across workers. Give full resolution batches precedence
        // over distant refinement, which inherits the VPP task priority.
        if (BaseDistances && Positions.Num() > 4096)
        {
            ParallelFor(TEXT("Landform terrain distances"), Batches, 2, SampleBatch,
                Query.LOD == 0 ? EParallelForFlags::BackgroundPriority : EParallelForFlags::None);
        }
        else
        {
            for (int32 Batch = 0; Batch < Batches; ++Batch)
            {
                SampleBatch(Batch);
            }
        }
        return Distances;
    }
    const auto Heights=SampleHeights(Query,Positions);
    if (RecipePlan && RecipePlan->BaseVolume)
    {
        FVoxelFloatBuffer Distances;
        Distances.Allocate(Positions.Num());
        const double RadiusOffset = (Stamp.Radius * .01) - RecipePlan->RadiusMeters;
        for (int32 Index = 0; Index < Positions.Num(); ++Index)
            Distances.Set(Index, RecipePlan->SampleVolumeField(Positions[Index] * .01, Heights[Index] * .01 + RadiusOffset) * 100.);
        return Distances;
    }
    FVoxelDoubleBuffer Radii;Radii.Allocate(Positions.Num());
    for(int32 I=0;I<Positions.Num();++I)Radii.Set(I,Stamp.Radius+double(Heights[I]));
    return NativeShapes->MakeSphere(Positions,Radii);
}

void FCLPlanetStampRuntime::Apply(const FVoxelVolumeBulkQuery& Query, const FVoxelVolumeTransform& Transform) const
{
    if (!AffectShape()) return;
    const auto Compute = [&]
    {
        if (BaseDistances && Query.Num() >= 64)
        {
            return BaseDistances->SampleGrid(Query, Transform, [&](const FVoxelDoubleVectorBuffer& Points)
            {
                return SampleDistances(Query.Query, Points);
            });
        }
        return SampleDistances(Query.Query, FVoxelStampUtilities::ComputePositions(Query, Transform));
    };
    // VPP's sparse pass can request only part of a mesh tile. Keep those
    // subregions with full tiles (16 MiB maximum), separate from frequent
    // small queries (64 MiB maximum).
    if (BaseDistances && Query.Query.LOD == 0 && Query.Num() >= 512 && Query.Num() <= 65536)
    {
        const auto Tile = BaseDistances->Get(Query, Transform, Compute);
        FVoxelStampUtilities::ApplyDistances(*this, Query, Transform, *Tile);
    }
    else
    {
        FVoxelStampUtilities::ApplyDistances(*this, Query, Transform, Compute());
    }
}

void FCLPlanetStampRuntime::Apply(const FVoxelVolumeSparseQuery& Query, const FVoxelVolumeTransform& Transform) const
{
    const bool Surfaces=AffectSurfaceType()&&Query.bQuerySurfaceTypes&&RecipePlan&&RecipePlan->Surfaces;
    const bool Rock=AffectMetadata()&&RockMetadata&&Query.MetadatasToQuery.Contains(RockMetadata);
    const bool Metadata=AffectMetadata()&&Query.MetadatasToQuery.Num()>0&&RuntimeMetadata->ShouldCompute(Query);
    if(!AffectShape()&&!Surfaces&&!Metadata&&!Rock)return;
    const auto Positions=FVoxelStampUtilities::ComputePositions(Query,Transform);FVoxelFloatBuffer Alphas;
    // Exterior probes for deposit thickness can dominate newly exposed
    // vertices. Keep VPP buffers on this thread and evaluate only immutable
    // scene data on workers. Reassemble results in the original point order.
    const auto SampleMaterials = [&](TConstArrayView<FVector> Body, TArray<FCLMaterialSample>& Materials)
    {
        const auto Sample = [&](TConstArrayView<FVector> Points, TArray<FCLMaterialSample>& Out)
        {
            FString Error;
            const bool bSampled = Scene->SampleMaterials({Points}, Out, Error, Surfaces);
            checkf(bSampled, TEXT("Material composition failed: %s"), *Error);
            return bSampled;
        };
        if (!BaseDistances || Body.Num() < 512 || Body.Num() > 65536)
        {
            return Sample(Body, Materials);
        }

        constexpr int32 BatchSize = 256;
        const int32 NumBatches = FMath::DivideAndRoundUp(Body.Num(), BatchSize);
        TArray<TArray<FCLMaterialSample>> Batches;
        Batches.SetNum(NumBatches);
        ParallelFor(TEXT("Landform terrain surfaces"), NumBatches, 1, [&](int32 Batch)
        {
            const int32 Start = Batch * BatchSize;
            Sample(Body.Slice(Start, FMath::Min(BatchSize, Body.Num() - Start)), Batches[Batch]);
        }, Query.Query.LOD == 0 ? EParallelForFlags::BackgroundPriority : EParallelForFlags::None);
        Materials.Reserve(Body.Num());
        for (auto& Batch : Batches)
        {
            if (Batch.IsEmpty()) return false;
            Materials.Append(MoveTemp(Batch));
        }
        return Materials.Num() == Body.Num();
    };
    if (BaseDistances && Surfaces && Query.Query.LOD == 0 && Positions.Num() >= 32 && Positions.Num() <= 65536)
    {
        using FVertex = FCLBaseDistanceCache::FVertex;
        TArray<FVertex> Samples;
        const bool bValid = BaseDistances->SampleVertices(Positions, Samples, [&](const FVoxelDoubleVectorBuffer& Points, TArrayView<FVertex> Out)
        {
            const auto Distances = SampleDistances(Query.Query, Points);
            TArray<FVector> Body;
            Body.Reserve(Points.Num());
            for (int32 I = 0; I < Points.Num(); ++I)
            {
                Body.Add(SamplingFrame.NativeToBodyMeters(Points[I]));
            }
            TArray<FCLMaterialSample> Materials;
            if (!SampleMaterials(Body, Materials)) return false;
            const auto Types = NativeMaterialTypes(Materials, *RecipePlan->Surfaces);
            for (int32 I = 0; I < Points.Num(); ++I)
            {
                Out[I] = {Types[I], Materials[I].Properties, Distances[I]};
            }
            return true;
        });
        if (!bValid) return;
        FVoxelFloatBuffer Distances;
        FVoxelSurfaceTypeBlendBuffer Types;
        FVoxelLinearColorBuffer Properties;
        Distances.Allocate(Samples.Num());
        Types.Allocate(Samples.Num());
        if (Rock) Properties.Allocate(Samples.Num());
        for (int32 I = 0; I < Samples.Num(); ++I)
        {
            Distances.Set(I, Samples[I].Distance);
            Types.Set(I, Samples[I].Surface);
            if (Rock) Properties.Set(I, Samples[I].Rock);
        }
        FVoxelStampUtilities::ApplyDistances(*this, Query, Transform, Distances, AffectShape(), &Alphas);
        FVoxelStampUtilities::ApplySurfaceTypes(Query, Types, Alphas);
        if (Metadata) FVoxelStampUtilities::ApplyMetadatas(Query, *RuntimeMetadata, {}, Alphas);
        if (Rock) RockMetadata.IndirectBlend(Query.Indirection, Properties, Alphas, Query.IndirectMetadata.FindChecked(RockMetadata));
        return;
    }
    FVoxelStampUtilities::ApplyDistances(*this,Query,Transform,SampleDistances(Query.Query,Positions),AffectShape(),(Surfaces||Metadata||Rock)?&Alphas:nullptr);
    TArray<FCLMaterialSample> Materials;
    if(Scene&&(Surfaces||Rock))
    {
        TArray<FVector3d> Body;Body.Reserve(Positions.Num());
        for(int32 I=0;I<Positions.Num();++I){const FVector P=SamplingFrame.NativeToBodyMeters(Positions[I]);Body.Add(Stamp.bSectionPreview?SectionToBodyMeters(P,Stamp.SectionReferenceRadiusMeters):P);}
        if (!SampleMaterials(Body, Materials)) return;
    }
    if(Surfaces)FVoxelStampUtilities::ApplySurfaceTypes(Query,Scene?NativeMaterialTypes(Materials,*RecipePlan->Surfaces):SampleSurfaceTypes(Query.Query,Positions),Alphas);
    if(Metadata)FVoxelStampUtilities::ApplyMetadatas(Query,*RuntimeMetadata,{},Alphas);
    if(Rock)
    {
        FVoxelLinearColorBuffer Values;Values.Allocate(Positions.Num());
        for(int32 I=0;I<Positions.Num();++I)
        {
            FVector P=SamplingFrame.NativeToBodyMeters(Positions[I]);if(Stamp.bSectionPreview)P=SectionToBodyMeters(P,Stamp.SectionReferenceRadiusMeters);
            Values.Set(I,Scene?Materials[I].Properties:RecipePlan->Rock->Properties(RecipePlan->RockPositionMeters(P)));
        }
        RockMetadata.IndirectBlend(Query.Indirection,Values,Alphas,Query.IndirectMetadata.FindChecked(RockMetadata));
    }
}

FVoxelSurfaceTypeBlendBuffer FCLPlanetStampRuntime::SampleSurfaceTypes(const FVoxelQuery& Query,const FVoxelDoubleVectorBuffer& Positions) const
{
    FVoxelSurfaceTypeBlendBuffer Out;Out.Allocate(Positions.Num());
    if(!RecipePlan||!RecipePlan->Surfaces){for(int32 I=0;I<Positions.Num();++I)Out.Set(I,FVoxelSurfaceTypeBlend());return Out;}
    if (Scene)
    {
        TArray<FVector3d> Body;Body.Reserve(Positions.Num());
        for(int32 I=0;I<Positions.Num();++I){const FVector P=SamplingFrame.NativeToBodyMeters(Positions[I]);Body.Add(Stamp.bSectionPreview?SectionToBodyMeters(P,Stamp.SectionReferenceRadiusMeters):P);}
        TArray<FCLMaterialSample> Samples;FString Error;
        const bool Sampled=Scene->SampleMaterials({Body},Samples,Error);checkf(Sampled,TEXT("Compiled material query failed: %s"),*Error);if(!Sampled)return Out;
        return NativeMaterialTypes(Samples,*RecipePlan->Surfaces);
    }
    TArray<FVector> D;D.SetNumUninitialized(Positions.Num());for(int32 I=0;I<D.Num();++I)D[I]=Positions[I].GetSafeNormal();
    TArray<FCLSurfaceWeights> Weights;
    if(Sources.IsEmpty())RecipePlan->SampleSurfaceWeights(D,Weights);
    else
    {
        Weights.SetNumZeroed(D.Num());
        for(int32 Start=0;Start<D.Num();Start+=512)
        {
            const int32 N=FMath::Min(512,D.Num()-Start);FVoxelDoubleVectorBuffer Probe;Probe.Allocate(N*5);
            for(int32 I=0;I<N;++I){const FVector P=D[Start+I],X=FVector::CrossProduct(P,FMath::Abs(P.Z)<.8?FVector::ZAxisVector:FVector::XAxisVector).GetSafeNormal(),Y=FVector::CrossProduct(P,X);Probe.Set(5*I,P);Probe.Set(5*I+1,(P+X*.0001).GetSafeNormal());Probe.Set(5*I+2,(P-X*.0001).GetSafeNormal());Probe.Set(5*I+3,(P+Y*.0001).GetSafeNormal());Probe.Set(5*I+4,(P-Y*.0001).GetSafeNormal());}
            const auto H=SampleExteriorHeights(Query,Probe);
            for(int32 I=0;I<N;++I){const int32 K=I*5;auto Point=[&](int32 J){return Probe[K+J]*(Stamp.Radius+H[K+J]);};const auto Normal=FVector::CrossProduct(Point(1)-Point(2),Point(3)-Point(4)).GetSafeNormal();const double Slope=FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(FMath::Abs(FVector::DotProduct(Normal,D[Start+I])),0.,1.)));Weights[Start+I]=RecipePlan->SurfaceWeightsAt(D[Start+I],H[K]/100.,Slope);}
        }
    }
    FVoxelSurfaceTypeBlendBuilder Builder;
    for(int32 I=0;I<Weights.Num();++I)
    {
        Builder.Reset();for(int32 J=0;J<RecipePlan->Surfaces->NativeTypes.Num();++J)if(Weights[I].Values[J]>0)Builder.AddLayer(RecipePlan->Surfaces->NativeTypes[J],Weights[I].Values[J]);
        FVoxelSurfaceTypeBlend Blend;Builder.Build(Blend);Out.Set(I,Blend);
    }return Out;
}
