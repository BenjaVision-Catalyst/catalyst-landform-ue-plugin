#pragma once

#include "CoreMinimal.h"
#include "VoxelWorld.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "CLPlanetStamp.h"
#include "CLPlanet.generated.h"

// Caller supplies one signed distance and its extrema over a rotated box.
// Both functions take planet body coordinates in centimetres. Positive
// samples may be removed. Only a fully positive cell can release material.
struct FCLTerrainClip
{
    TFunction<double(FVector)> Distance;
    TFunction<FVector2D(FVector,FQuat,FVector)> BoxRange;
};

// Measured inside the requested box only. Locations and dimensions are
// body metres. A clipped course contributes its actual physical volume.
struct FCLRecoveredMaterial
{
    FName SurfaceId;
    int32 SurfaceRevision = 0;
    FVector CellCenterMeters;
    double CubicMeters = 0.;
    int32 CellIndex = 0;
    // Geology identifies recovered stock. Surface bindings are presentation only.
    FGuid UnitId;
    FGuid StratumId;
    FGuid DepositId;
};

struct FCLTerrainRecovery
{
    int32 EditIndex = 0;
    TArray<FCLRecoveredMaterial> Materials;
};

// Signed distances in native excavation coordinates. Only cells changed by the
// latest accepted subtraction are retained. A page uses 1024 linear field slots.
struct FCLTerrainPage
{
    FIntVector Region;
    int32 Page = 0;
    TMap<int32, int32> Samples;
};

// Discarding an uncommitted edit leaves stamps and recovery unchanged.
struct FCLTerrainPreparation
{
    TArray<FCLTerrainPage> Pages;
    TFunction<bool()> Commit;
};

class FCLGroundSurfaceSampler;
struct FCLTerrainEditState;
class UVoxelStampComponent;
class UVoxelVolumeLayer;
class UArrowComponent;
class UTexture2D;
class UTexture;
class USplineComponent;

UCLASS()
class CATALYSTLANDFORM_API UCLHeightmapLibrary : public UBlueprintFunctionLibrary
{
    GENERATED_BODY()
public:
    /** Editor authoring helper for VPP source settings that Python cannot access. */
    UFUNCTION(BlueprintCallable, Category="Landform|Heightmap")
    static bool ConfigureTextureSource(UVoxelHeightmap* Heightmap, UTexture2D* Texture,
        float ScaleXY, float ScaleZ, float OffsetZ, bool bUseBicubic = true);

    UFUNCTION(BlueprintCallable, Category="Landform|Heightmap")
    static FIntPoint GetSourceResolution(UVoxelHeightmap* Heightmap);
};

UCLASS(BlueprintType)
class CATALYSTLANDFORM_API ACLPlanet : public AVoxelWorld
{
    GENERATED_BODY()
public:
    ACLPlanet();
    /** Runtime subtraction. Clients replay geometry only. Only the authority may request recovery. The box is in body metres, with full edge lengths.
     * Optional planes use body centimetres. Only their positive half spaces may be excavated.
     * True means queued. Collision and the exposed material must be queried again. */
    bool RemoveTerrainBox(const FVector& CenterMeters, const FVector& SizeMeters, const FQuat& Rotation,
        FCLTerrainRecovery* Recovery = nullptr, FIntPoint Columns = FIntPoint(1, 1),
        const FCLTerrainClip* Clip = nullptr, FCLTerrainPreparation* Preparation = nullptr);
    /** World-space boxes use half extents in cm. Read-only, never returns an edit index. */
    bool PreviewTerrainRecovery(TConstArrayView<FTransform> Boxes, FCLTerrainRecovery& Preview) const;
    int32 GetTerrainEditCount() const;
    FString ExcavationLayout() const;
    TConstArrayView<FCLTerrainPage> LastTerrainChange() const;
    bool RestoreTerrainPage(const FCLTerrainPage& Page);
    void DiscardUnpublishedTerrainRestore();
    bool FinishTerrainRestore(int32 Count);
    int32 GetExcavationRegionCount() const;
    bool IsTerrainEditPending() const { return PendingTerrainEdits > 0; }
    UFUNCTION(BlueprintPure, Category="Landform|Editing")
    int32 GetPendingTerrainEdits() const { return PendingTerrainEdits; }
    /** Derived live appearance inputs; never serialized into the planet recipe. */
    UPROPERTY(Transient,BlueprintReadOnly,Category="Presentation") TMap<FName,TObjectPtr<UTexture>> PresentationTextures;
    /** Client render composition survives accepted live terrain updates. */
    UPROPERTY(Transient) TObjectPtr<UVoxelMegaMaterial> LivePresentationMaterial;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Planet", meta=(DisplayName="Radius", Units="m", ClampMin="10"))
    double RadiusMeters = 100;

    /** Zero presents physical size; a positive display radius uses native stamp scaling.
     * This is actor presentation, never a change to the recipe or its physical units. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Presentation",meta=(Units="m",ClampMin="0"))
    double DisplayRadiusMeters=0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Planet")
    TObjectPtr<UVoxelStampComponent> TerrainStamp;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Planet|Recipe")
    TObjectPtr<UCLPlanetRecipeAsset> RecipeAsset;

    /** Native stamp layer. Null retains VPP default-layer compatibility.
     * The VoxelWorld LayerStack must include this layer; use separate stacks/layers for separate bodies. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Planet|Recipe")
    TObjectPtr<UVoxelVolumeLayer> TerrainLayer;
    /** Native coverage is an activation choice; the portable recipe stays canonical. */
    UPROPERTY(Transient) FCLSceneWindow SamplingWindow;
    FVector BodyCenterWorld() const {return GetActorTransform().TransformPosition(SamplingWindow.bEnabled?SamplingWindow.Frame().BodyToNativeCentimeters(FVector::ZeroVector):FVector::ZeroVector);}
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Transient, Category="Planet|Recipe")
    FString RecipeStatus;

    UFUNCTION(CallInEditor, BlueprintCallable, Category="Planet")
    virtual void RebuildTerrain();

    /** Validate a complete portable recipe and resolve client materials before replacing this actor's input.
     * Success accepts generation; VPP rendering/collision readiness is asynchronous. Call on the game thread. */
    UFUNCTION(BlueprintCallable, Category="Planet|Recipe")
    bool ApplyRecipeJson(const FString& Json, FString& Error);

    UFUNCTION(BlueprintCallable, Category="Planet")
    bool SampleRadialHeights(const TArray<FVector>& LocalDirections, TArray<double>& Heights) const;

    UFUNCTION(BlueprintCallable, Category="Planet")
    int32 GetNativeStampCount() const;

    /** Final composed, exposed support surface; unsupported rays are explicitly marked. Body-space metres. */
    UFUNCTION(BlueprintCallable, Category="Landform|PCG")
    bool SampleGroundSurface(const TArray<FVector>& LocalDirections,TArray<FVector>& PositionsMeters,TArray<FVector>& Normals,TArray<bool>& Supported,FString& Error)const;


    UFUNCTION(BlueprintCallable, Category="Planet|Recipe")
    TArray<FCLResolvedStampPlacement> GetDistributedStampPlacements() const;

    uint32 GetFootprintMask(const FVector& LocalDirection) const;
    const TSharedPtr<const FCLPlanetStampRuntime>& GetSamplingRuntime() const { return SamplingRuntime; }
    /** Identity of the last accepted terrain input and canonical actor frame. */
    UFUNCTION(BlueprintPure, Category="Landform|PCG")
    const FString& GetSurfaceGenerationKey() const { return SurfaceGenerationKey; }
    virtual void OnConstruction(const FTransform& Transform) override;
    virtual void PostRegisterAllComponents() override;
    virtual void BeginPlay() override;

private:
    bool PublishTerrainChange(double Start);
    TSharedPtr<FCLTerrainEditState> TerrainEdits;
    int32 PendingTerrainEdits = 0;
    bool bRestoreTerrainWaitForPCG = false;
    TSharedPtr<const FCLCompiledPlanetRecipe> ApplyingRecipePlan;
    bool bRebuilding = false;
    bool bDisplayScaleApplied = false;
    bool bRuntimeRecipeApplied = false;
    TSharedPtr<const FCLPlanetStampRuntime> SamplingRuntime;
    FString SurfaceGenerationKey;
    TSharedPtr<const FCLGroundSurfaceSampler> GroundSampler;
#if WITH_EDITOR
    TWeakObjectPtr<UCLPlanetRecipeAsset> BoundRecipe;
    FDelegateHandle RecipeChangedHandle;
#endif
};

/** Move on the sphere, rotate about local Z, scale XY footprint/Z relief. */
UCLASS(BlueprintType)
class CATALYSTLANDFORM_API ACLSphericalHeightmapStamp : public AActor
{
    GENERATED_BODY()
public:
    ACLSphericalHeightmapStamp();
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp")
    TObjectPtr<ACLPlanet> Planet;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp")
    TObjectPtr<UVoxelHeightmap> Heightmap;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp")
    EVoxelHeightBlendMode BlendMode = EVoxelHeightBlendMode::Max;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp")
    int32 Priority = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp", meta=(Units="cm", ClampMin="0"))
    float Smoothness = 150;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp", meta=(DisplayName="Height offset", Units="m"))
    double HeightOffsetMeters = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp", meta=(DisplayName="Edge falloff", Units="m", ClampMin="0.01"))
    double EdgeFalloffMeters = 8;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Spherical Stamp")
    bool bEnabled = true;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Preview")
    FColor FootprintColor = FColor(255, 180, 60);
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Preview")
    bool bShowFootprint = true;
    UPROPERTY(Transient, BlueprintReadWrite, Category="Preview")
    bool bShowFootprintInGame = false;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Transient, Category="Spherical Stamp")
    FString ValidationMessage;
    UPROPERTY(VisibleAnywhere, Category="Spherical Stamp")
    FGuid StampId;

    UFUNCTION(CallInEditor, BlueprintCallable, Category="Spherical Stamp")
    void RefreshStamp();

    void SnapToSurface();
    void UpdateFootprint();
    bool BuildPlacement(FCLSphericalHeightmapPlacement& Placement);
    virtual void OnConstruction(const FTransform& Transform) override;
    virtual void PostRegisterAllComponents() override;
    virtual void Destroyed() override;
    virtual void Tick(float DeltaSeconds) override;
    virtual bool ShouldTickIfViewportsOnly() const override { return true; }
#if WITH_EDITOR
    virtual void PostEditMove(bool bFinished) override;
    virtual void PostEditUndo() override;
    virtual void PostDuplicate(EDuplicateMode::Type Mode) override;
#endif

private:
    UPROPERTY() TObjectPtr<UArrowComponent> Arrow;
    TArray<FVector> FootprintPoints;
#if WITH_EDITORONLY_DATA
    UPROPERTY(Transient) TObjectPtr<USplineComponent> EditorFootprint;
#endif
#if WITH_EDITOR
    TWeakObjectPtr<UVoxelHeightmap> BoundHeightmap;
    FDelegateHandle HeightmapChangedHandle;
    void BindHeightmap();
#endif
};
