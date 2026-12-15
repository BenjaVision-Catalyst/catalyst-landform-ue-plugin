#include "CLPlanet.h"
#include "Engine/World.h"
#include "Shape/VoxelCubeShape.h"
#include "Shape/VoxelShapeStamp.h"
#include "VoxelStampActor.h"
#include "VoxelLayer.h"
#include "VoxelStampComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogCLTerrainEditing, Log, All);

bool ACLPlanet::RemoveTerrainBox(const FVector& CenterMeters, const FVector& SizeMeters, const FQuat& Rotation)
{
    if (!IsInGameThread() || !GetWorld() || !GetWorld()->IsGameWorld() || GetNetMode() != NM_Standalone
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
    const FVector Center = Native.TransformPosition(Frame.BodyToNativeCentimeters(CenterMeters));
    const FQuat Orientation = Native.GetRotation() * Frame.BodyFromLocal.Inverse() * Rotation;
    // The native shape stays on the same layer as the generator. VPP samples the
    // difference at world resolution and invalidates mesh and collision locally.
    FVoxelShapeStamp Stamp;
    TVoxelInstancedStruct<FVoxelCubeShape> Box(FVoxelCubeShape::StaticStruct());
    Box->Size = SizeMeters * 100.;
    Stamp.Shape = Box;
    Stamp.Layer = TerrainLayer ? TerrainLayer.Get() : UVoxelVolumeLayer::Default();
    Stamp.BlendMode = EVoxelVolumeBlendMode::Subtractive;
    Stamp.Behavior = EVoxelStampBehavior::AffectShape;
    Stamp.Smoothness = 0;
    Stamp.Priority = 1000000;

    FActorSpawnParameters Params;
    Params.Owner = this;
    Params.ObjectFlags |= RF_Transient;
    auto* Edit = GetWorld()->SpawnActor<AVoxelStampActor>(AVoxelStampActor::StaticClass(),
        FTransform(Orientation, Center), Params);
    if (!Edit)
    {
        return false;
    }
    Edit->SetStamp(Stamp);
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
