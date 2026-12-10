#pragma once

#include "Model/CLRiftLandform.h"
#include "Model/CLTransformLandform.h"
#include "Model/CLVolcanicArcLandform.h"
#include "CoreMinimal.h"
#include "Model/CFModelAsset.h"
#include "Model/CLRadialGuides.h"
#include "Model/CLSurfaceDistribution.h"
#include "Model/CLStampDistribution.h"
#include "Model/CLPlanetStructure.h"
#include "Model/CLTectonics.h"
#include "Model/CLContinents.h"
#include "Model/CLLandformSuitability.h"
#include "Model/CLSurfaceLayers.h"
#include "Surface/CLSurfaceCompiler.h"
#include "Scene/CLVolumes.h"
#include "Model/CLBaseVolume.h"
#include "Model/CLMeasuredTerrain.h"
#include "Model/CLRockLayer.h"
#include "Model/CLMaterialLayers.h"
#include "Model/CLWatershed.h"
#include "Model/CLCaves.h"
#include "CLPlanetRecipe.generated.h"

/** Resolved metre heights for compiler output and legacy schema migration. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLHeightGuide
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FName Name;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Height", Units="m")) double HeightMeters = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FLinearColor Color = FLinearColor(.2, .65, 1);
};

UENUM(BlueprintType)
enum class ECLTerrainCoordinates : uint8 { Sphere, LocalPatch, SphericalSurface };

/** Assembly placement, owned by a planet. Local terrain itself has no spherical dimensions. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLTerrainPatch
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector Anchor = FVector::ZAxisVector;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector TangentX = FVector::XAxisVector;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Patch half width", Units="m")) double HalfWidthMeters = 750;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Patch transition", Units="m")) double TransitionMeters = 100;
};

UENUM(BlueprintType)
enum class ECLNoiseShape : uint8 { Smooth, Ridged };
UENUM(BlueprintType)
enum class ECLNoiseBlend : uint8 { Override, Add, Max, Min };
UENUM(BlueprintType)
enum class ECLNoiseScale : uint8 { Meters UMETA(DisplayName="Absolute distance"), PlanetRadius };

UENUM(BlueprintType)
enum class ECLTerrainOperation : uint8 { Noise, Terrace, StampDistribution };

/** Pointwise shaping of the preceding terrain. Heights are resolved through planet guides. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLTerraceSettings
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FCLHeightReference StepHeight;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FCLHeightReference Origin;
    /** Fraction of each step used for its smooth transition; zero gives hard cliffs. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(ClampMin="0", ClampMax="1")) double Softness = .28;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(ClampMin="0", ClampMax="1")) double Strength = 1;
    FCLTerraceSettings()
    {
        StepHeight.Mode = ECLHeightReferenceMode::IntervalDelta;
        StepHeight.Guide = TEXT("SurfaceMin"); StepHeight.UpperGuide = TEXT("SurfaceMax"); StepHeight.Fraction = .12;
        Origin.Guide = TEXT("SurfaceMin");
    }
};

/** Ordered generation operation. Algorithm 1 uses UE Perlin; 2 uses VPP Perlin 3D. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLNoiseLayer
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FName Name;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) bool bEnabled = true;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::StampDistribution", EditConditionHides)) FCLStampDistributionSettings Distribution;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) ECLTerrainOperation Operation = ECLTerrainOperation::Noise;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Terrace", EditConditionHides)) FCLTerraceSettings Terrace;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) int32 Seed = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) ECLNoiseShape Shape = ECLNoiseShape::Smooth;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) ECLNoiseBlend Blend = ECLNoiseBlend::Override;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) FCLHeightReference Minimum;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) FCLHeightReference Maximum;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides)) ECLNoiseScale Scale = ECLNoiseScale::Meters;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Wavelength", Units="m", ClampMin="0.1", EditCondition="Operation == ECLTerrainOperation::Noise && Scale == ECLNoiseScale::Meters", EditConditionHides)) double WavelengthMeters = 50;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(ClampMin="0.000001", EditCondition="Operation == ECLTerrainOperation::Noise && Scale == ECLNoiseScale::PlanetRadius", EditConditionHides)) double WavelengthRadiusFraction = .5;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides, ClampMin="1", ClampMax="8")) int32 Octaves = 3;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Operation == ECLTerrainOperation::Noise", EditConditionHides, ClampMin="0", ClampMax="1")) double Persistence = .5;
};

UENUM(BlueprintType)
enum class ECLTerrainRegionShape : uint8 { Band, Disc, HalfPlane };

/** Planet-owned influence in the assembly chart, in metres. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLTerrainRegionMask
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) ECLTerrainRegionShape Shape = ECLTerrainRegionShape::Band;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Centre", Units="m")) FVector2D CenterMeters = FVector2D::ZeroVector;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Heading", Units="deg")) double HeadingDegrees = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Half width / radius", Units="m")) double HalfWidthMeters = 150;
    /** Full transition width, centred on the nominal boundary. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Transition width", Units="m")) double TransitionMeters = 200;
    bool Validate(FString& Error) const;
    double Weight(const FVector2D& Meters) const;
};

/** Great-circle influences, independent of any patch's local frame. Distances use the neutral radius. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLSphericalRegionMask
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) ECLTerrainRegionShape Shape = ECLTerrainRegionShape::Band;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector Axis = FVector::YAxisVector;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FVector Center = FVector::ZAxisVector;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Offset", Units="m")) double OffsetMeters = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Half width / radius", Units="m")) double HalfWidthMeters = 90;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Transition width", Units="m")) double TransitionMeters = 100;
    bool Validate(double Radius,FString& Error) const;
    double Weight(const FVector& UnitDirection,double Radius) const;
};

/** Portable applied Landform snapshot selected for generated regions. Editor links live on the asset. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLLandformPaletteEntry
{
    GENERATED_BODY()
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly) FGuid Id;
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly) FString Name;
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly) FString Description;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) bool bEnabled=true;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(ClampMin="0",ClampMax="1")) double Character=.5;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) int32 Seed=0;
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly) int32 AlgorithmVersion=2;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLLandformSuitability Suitability;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLRiftLandform Rift;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLTransformLandform Transform;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLVolcanicArcLandform VolcanicArc;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) TArray<FCLNoiseLayer> NoiseLayers;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLSurfaceStack SurfaceStack;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(TitleProperty="Unit.Name")) TArray<FCLLandformDeposit> Deposits;
};
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLRegionAssignmentOverride
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FGuid RegionId;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FGuid LandformId;
};
/** Planet-owned, versioned spherical cellular generation and palette assignment. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLRegionGenerationSettings
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere,BlueprintReadWrite) bool bEnabled=false;
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly) int32 AlgorithmVersion=1;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(ClampMin="8",ClampMax="128")) int32 RegionCount=24;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) int32 Seed=73;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(ClampMin="0",ClampMax="1")) double StructureGuidance=.8;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(ClampMin="0.05",ClampMax="1")) double BlendFraction=.55;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(ClampMin="0",ClampMax="1")) double ReliefStrength=1;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) TArray<FCLLandformPaletteEntry> Palette;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) TArray<FCLRegionAssignmentOverride> Overrides;
};

/** Applied terrain snapshot. Guides and projection are supplied only by the parent planet. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLTerrainRegion
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FGuid Id;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FString Name = TEXT("Terrain region");
    UPROPERTY(EditAnywhere, BlueprintReadWrite) bool bEnabled = true;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Priority = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 SeedOffset = 0;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) bool bPlacedLandform=false;
    UPROPERTY(EditAnywhere, BlueprintReadWrite,meta=(EditCondition="bPlacedLandform",EditConditionHides)) FCLLandformPlacement Placement;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) bool bSphericalMask = false;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="!bSphericalMask && !bPlacedLandform", EditConditionHides)) FCLTerrainRegionMask Mask;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="bSphericalMask && !bPlacedLandform", EditConditionHides)) FCLSphericalRegionMask SphericalMask;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLSurfaceDistributionSettings ElevationDistribution;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) FGuid TerrainTypeId;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) FString TerrainTypeName;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) int32 AlgorithmVersion = 2;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) TArray<FCLNoiseLayer> NoiseLayers;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) FCLSurfaceStack SurfaceStack;
    UPROPERTY(EditAnywhere,BlueprintReadWrite,meta=(TitleProperty="Unit.Name")) TArray<FCLLandformDeposit> Deposits;
};

USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLPlanetRecipe
{
    GENERATED_BODY()
    static constexpr int32 LegacyVolumeSchema = 24;
    void MigrateLegacyBaseVolume();
    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 SchemaVersion = 11;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 AlgorithmVersion = 2;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FString Name = TEXT("Rolling plains");
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Radius", Units="m", ClampMin="10")) double RadiusMeters = 100;
    /** Initial solid sphere before ordered operations; fraction of outer radius. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(ClampMin="0.001", ClampMax="1")) double BaseSurfaceNormalized = 1;
    UPROPERTY() double ReferenceRadiusMeters_DEPRECATED = 100;
    /** One axial turn, in simulation seconds. Shared by weather and solar presentation. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(Units="s", ClampMin="60", ClampMax="315576000")) double RotationPeriodSeconds = 86400;
    double RotationSpeedDegreesPerSecond()const{return 360. / RotationPeriodSeconds;}
    void SetRotationSpeedDegreesPerSecond(double Speed){if(FMath::IsFinite(Speed)&&Speed>0)RotationPeriodSeconds=FMath::Clamp(360./Speed,60.,315576000.);}
    UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Seed = 1729;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) ECLTerrainCoordinates Coordinates = ECLTerrainCoordinates::Sphere;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(EditCondition="Coordinates == ECLTerrainCoordinates::LocalPatch", EditConditionHides)) FCLTerrainPatch TerrainPatch;
    /** Resolved planet-global values. The asset retains the authoring set reference. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite) FCLRadialGuideSet RadialGuides;
    /** Read old binary recipes once, then migrate to normalized RadialGuides. */
    UPROPERTY() TArray<FCLHeightGuide> HeightGuides_DEPRECATED;
    void MigrateLegacyGuides();
    void RenameGuideReferences(FName Old, FName New);
    /** Explicit edit-time conversion; loading a pinned legacy recipe never changes it. */
    void SeparateGeologyLayers();
    void UseGuidedGeology();
    /** Applied source identity; NoiseLayers remains the authoritative self-contained snapshot. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, AdvancedDisplay) FGuid TerrainTypeId;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly) FString TerrainTypeName;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, meta=(DisplayName="Terrain layers")) TArray<FCLNoiseLayer> NoiseLayers;
    UPROPERTY(EditAnywhere, BlueprintReadWrite) TArray<FCLTerrainRegion> TerrainRegions;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLTectonicPreset Tectonics;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLContinentalLayer Continents;
    /** Manual broad uplift/basin layout, separate from reusable Landform definitions. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite) TArray<FCLPlanetFeature> BaseStructure;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLRegionGenerationSettings RegionGeneration;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLSurfaceStack SurfaceStack;
    /** Schema 19: source-backed physical terrain; resource closure is resolved before native activation. */
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLMeasuredTerrainReference MeasuredTerrain;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLRockLayer Rock;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLWatershedSettings Watershed;
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLCaveSettings Caves;
    /** Schema 21: opt-in area-calibrated base-surface elevation distribution. */
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLSurfaceDistributionSettings ElevationDistribution;
    /** Schema 18: body-space solid edits after base terrain height fitting. */
    UPROPERTY(EditAnywhere,BlueprintReadWrite) FCLVolumeSettings Volumes;
    /** Older authored terrain keeps its original base until volume is enabled. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume") bool bUseBaseVolume = false;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume") FCLBaseVolumeSettings BaseVolume;
};

class UCLTerrainTypeAsset;
class FCLNativeNoiseKernel;
class FCLCompiledStampDistribution;
class UCLStampLibraryAsset;
class FCLCompiledRegionGeneration;

/** Worker-safe output. Opaque source owners retain lifetimes without reading live authoring state. */
class FCLNativeFigureKernel;

struct CATALYSTLANDFORM_API FCLCompiledPlanetRecipe
{
    struct FLayer
    {
        TSharedPtr<const FCLCompiledStampDistribution> Distribution;
        ECLTerrainOperation Operation = ECLTerrainOperation::Noise;
        double StepHeight = 1, Origin = 0, Softness = 0, Strength = 1;
        double TerraceHeight(double Height) const;
        FVector Offset;
        ECLNoiseShape Shape;
        ECLNoiseBlend Blend;
        double Minimum, Maximum, Wavelength, Persistence;
        int32 Octaves;
        int32 Seed = 0;
    };
    /** Captured native kernel only: no graph assets or UObject access on workers. */
    TSharedPtr<const FCLNativeNoiseKernel> NativePerlin;
    TSharedPtr<const FCLCompiledRock> Rock;
    TSharedPtr<const FCLCompiledCaves> Caves;
    /** Natural bedrock is XYZ; displaced cave blocks retain their source coordinate. */
    FVector RockPositionMeters(const FVector& P)const {return Caves&&Caves->Cutters?Caves->Cutters->GeologicalPosition(P):P;}
    TSharedPtr<const FCLCompiledWatershed> Watershed;
    TSharedPtr<const FCLCompiledPlanetRecipe> WatershedSurface;
    double RadiusMeters = 100;
    ECLTerrainCoordinates Coordinates = ECLTerrainCoordinates::Sphere;
    FCLTerrainPatch TerrainPatch;
    /** -1 is the six-patch router; -2 is the bounded whole-field reference oracle. */
    int32 SurfacePatch = INDEX_NONE;
    TArray<TSharedPtr<const FCLCompiledPlanetRecipe>> SurfacePatches;
    /** Curated provinces add metre relief after the base landscape has been mapped. */
    TSharedPtr<const FCLCompiledPlanetRecipe> ProvinceSurface;
    /** Manual instances add source-relative metre relief after geological calibration. */
    TSharedPtr<const FCLCompiledPlanetRecipe> PlacedSurface;
    TSharedPtr<const FCLCompiledPlanetRecipe> UnmappedSurface;
    TSharedPtr<const struct FCLSurfaceRange> SurfaceRange;
    FBox2D EvaluationRegion;
    FVector TerrainDirection(const FVector2D& Meters) const;
    bool TerrainPosition(const FVector& Direction, FVector2D& Meters) const;
    /** Direct metric field, independent of assembly curvature and its boundary transition. */
    void SampleLocalHeightsMeters(TConstArrayView<FVector> Positions, TArray<double>& Heights) const;
    bool bDeferRadialBounds=false;
    double BaseHeightMeters = 0;
    double MinimumHeightMeters = 0, MaximumHeightMeters = 0;
    TArray<FCLHeightGuide> Guides;
    TArray<FLayer> Layers;
    struct FRegion
    {
        FGuid Id;
        bool bPlacedLandform=false;
        double ReliefDatumMeters=0;
        FCLCompiledLandformPlacement Placement;
        double Weight(const FVector& Direction,double Radius) const {return bPlacedLandform?Placement.Weight(Direction):SphericalMask.Weight(Direction,Radius);}
        FVector SourceDirection(const FVector& Direction) const {return bPlacedLandform?Placement.Orientation.UnrotateVector(Direction):Direction;}
        FCLTerrainRegionMask Mask;
        FCLSphericalRegionMask SphericalMask;
        TSharedPtr<const FCLCompiledPlanetRecipe> Field;
    };
    /** Sorted by explicit priority then persistent ID. No UObject state on workers. */
    TArray<FRegion> Regions;
    TSharedPtr<const FCLCompiledRegionGeneration> GeneratedRegions;
    TSharedPtr<const FCLCompiledSurfaceLibrary> Surfaces;
    TSharedPtr<const FCLCompiledMaterialLayers> MaterialLayers;
    TSharedPtr<const FCLCompiledVolumes> Volumes;
    TSharedPtr<const FCLCompiledBaseVolume> BaseVolume;
    bool bBaseOnlyPreview = false;
    double SampleVolumeField(const FVector& Position, double LayerHeight) const;
    void ResolveExteriorHeights(TConstArrayView<FVector> Directions, TArrayView<double> Heights) const;
    void SampleExteriorHeightsMeters(TConstArrayView<FVector> Directions, TArray<double>& Heights) const;
    /** Accepted input values for native stamp hashing and authoring activation. */
    TSharedPtr<const FCLPlanetRecipe> SourceRecipe;
    TSharedPtr<const FCLNativeFigureKernel> NativeFigure;
    TSharedPtr<const FCLCompiledMeasuredTerrain> MeasuredTerrain;
    void SampleRadialFields(TConstArrayView<FVector> Positions,TConstArrayView<double> Heights,TArray<double>& Fields) const;
    FCLCompiledSurfaceStack SurfaceStack;
    FCLSurfaceWeights SurfaceWeightsAt(const FVector& Direction,double HeightMeters,double SlopeDegrees) const;
    void SampleSurfaceWeights(TConstArrayView<FVector> Directions,TArray<FCLSurfaceWeights>& Out) const;
    TArray<FCLCompiledPlanetFeature> BaseStructure;
    TSharedPtr<const FCLCompiledTectonics> Tectonics;
    TSharedPtr<const FCLCompiledContinents> Continents;
    int32 GetDistributedStampCount() const;
    /** Diagnostic coverage of distributed stamp footprints and their fade weights. */
    void GetStampCoverage(const FVector& Direction,int32& Count,double& MinimumWeight) const;
    void GetStampPlacements(TArray<FCLResolvedStampPlacement>& Placements) const;
    double SampleHeightMeters(const FVector& LocalDirection) const;
    /** Batched native generation, with bounded scratch memory; results are metre offsets. */
    void SampleHeightsMeters(TConstArrayView<FVector> LocalDirections, TArray<double>& Heights) const;
private:
    void ApplyBaseStructure(TConstArrayView<FVector> Directions,TArray<double>& Heights) const;
    void BlendRegionHeights(TConstArrayView<FVector> Positions,TArray<double>& Heights,bool bLocal) const;
    void EvaluateHeightsMeters(TConstArrayView<FVector> Positions, TArray<double>& Heights, bool bLocal) const;
};

struct FCLPreparedPlanetCompile;
struct FCLCompileProgress;
class CATALYSTLANDFORM_API FCLPlanetCompiler
{
public:
    /** Editor operations validate syntax/native inputs while derived fields remain deferred. */
    static bool WithAuthoringValidation(TFunctionRef<bool()> Operation);
    /** Resolve native client assets/PCG on the game thread; defer derived field work. */
    static TSharedPtr<const FCLPreparedPlanetCompile> PrepareBackground(const FCLPlanetRecipe&,FString&,const FBox2D* LocalRegion=nullptr,int32 SurfacePatch=INDEX_NONE,const FCLPreparedPlanetCompile* Previous=nullptr,FGuid SoloPreviewLandform=FGuid());
    /** Pure field completion over captured immutable plans. Called on a UE task worker. */
    /** SurfaceOnly is an editor checkpoint; SourceRecipe retains enabled caves. */
    static TSharedPtr<const FCLCompiledPlanetRecipe> CompleteBackground(const FCLPreparedPlanetCompile&,const TSharedRef<FCLCompileProgress>&,FString&,bool SurfaceOnly=false);
    /** Finish that checkpoint without rebuilding its surface or native inputs. */
    static TSharedPtr<const FCLCompiledPlanetRecipe> CompleteCavesBackground(const FCLPreparedPlanetCompile&,const FCLCompiledPlanetRecipe& Surface,const TSharedRef<FCLCompileProgress>&,FString&);
    /** Returns no plan on error; callers may retain their last successful plan. */
    static TSharedPtr<const FCLCompiledPlanetRecipe> Compile(const FCLPlanetRecipe& Recipe, FString& Error, UCLStampLibraryAsset* StampLibrary = nullptr, const FBox2D* LocalRegion = nullptr, int32 SurfacePatch = INDEX_NONE,UCLSurfaceLibraryAsset* SurfaceLibraryOverride=nullptr);
    static TSharedPtr<const FCLCompiledPlanetRecipe> CompileUnmapped(const FCLPlanetRecipe& Recipe,FString& Error,UCLStampLibraryAsset* StampLibrary,const FBox2D* LocalRegion,int32 SurfacePatch,UCLSurfaceLibraryAsset* SurfaceLibraryOverride=nullptr);
    static FCLPlanetRecipe RollingPlains();
    static FCLPlanetRecipe BasePlanet();
    static TSharedPtr<const FCLCompiledPlanetRecipe> CompileBasePreview(FCLPlanetRecipe Recipe, FString& Error);
    static FCLPlanetRecipe TectonicBase();
    static FCLPlanetRecipe ContinentalBase();
    /** Validate operation syntax without requiring a planet's guide values. */
    static bool ValidateNoiseLayers(const TArray<FCLNoiseLayer>& Layers, FString& Error);
};

UCLASS(BlueprintType)
class CATALYSTLANDFORM_API UCLPlanetRecipeAsset : public UCFModelAsset
{
    GENERATED_BODY()
public:
    UCLPlanetRecipeAsset();
    /** Optional plugin-owned authoring assets. Soft paths survive an absent provider. */
    UPROPERTY(VisibleAnywhere, Category="Landform|Extensions") TMap<FName,FSoftObjectPath> AuthoringExtensions;
    /** Client-side walking presentation, outside the portable terrain payload. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Landform|Walking", meta=(AllowedClasses="/Script/Voxel.VoxelMegaMaterial")) FSoftObjectPath WalkingMaterial;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Landform|Walking") FTransform WalkingFrame;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Landform|Walking", meta=(ClampMin="1",Units="cm")) double WalkingVoxelSize=50;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Landform|Recipe") FCLPlanetRecipe Recipe;
    /** Authoring reference. Null means an imported/legacy self-contained recipe. */
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Landform|Radial Guides") TObjectPtr<UCLRadialGuideLibraryAsset> RadialGuideLibrary;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Landform|Radial Guides") FGuid RadialGuideSetId;
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly,Category="Landform|Sources") TMap<FGuid,TObjectPtr<UCLTerrainTypeAsset>> PaletteSources;
    UFUNCTION(BlueprintCallable,Category="Landform|Sources") bool AddPaletteSource(UCLTerrainTypeAsset* Source,FString& Error);
    UFUNCTION(BlueprintCallable,Category="Landform|Sources") bool RefreshPaletteSource(FGuid Id,FString& Error);
    /** Optional authoring links; portable recipes retain applied snapshots only. */
    UPROPERTY(VisibleAnywhere,BlueprintReadOnly,Category="Landform|Sources") TMap<FGuid,TObjectPtr<UCLTerrainTypeAsset>> LandformSources;
    UFUNCTION(BlueprintCallable,Category="Landform|Sources") bool SetLandformSource(FGuid RegionId,UCLTerrainTypeAsset* Source,FString& Error);
    UFUNCTION(BlueprintCallable,Category="Landform|Sources") bool RefreshLandformSource(FGuid RegionId,FString& Error);
    UFUNCTION(BlueprintCallable, Category="Landform|Radial Guides") bool SetRadialGuideSet(UCLRadialGuideLibraryAsset* Library, FGuid Id, FString& Error);
    bool SynchronizeRadialGuides(FString& Error);
    virtual FString GetSummaryText() const override;
    virtual void Serialize(FArchive& Ar) override;
    virtual void PostLoad() override;
    /** Transactional local import; Foundation's legacy importer mutates before validating. */
    UFUNCTION(BlueprintCallable, Category="Landform|Recipe") bool ImportRecipeJson(const FString& Json, FString& Error);
    /** Same transactional import, returning the accepted immutable preflight for immediate activation. */
    bool ImportRecipeJsonPrepared(const FString& Json,FString& Error,TSharedPtr<const FCLCompiledPlanetRecipe>& Plan);
#if WITH_EDITOR
    FSimpleMulticastDelegate OnRecipeChanged;
    virtual void PostEditChangeProperty(FPropertyChangedEvent& Event) override;
    virtual void PostEditUndo() override;
#endif
protected:
    virtual FString GetPluginNameForPaths() const override { return TEXT("CatalystLandform"); }
    virtual int32 GetSchemaVersion() const override { return Recipe.SchemaVersion; }
    virtual UScriptStruct* GetPayloadScriptStruct() const override { return FCLPlanetRecipe::StaticStruct(); }
    virtual void* GetPayloadMemory() override { FString Error; SynchronizeRadialGuides(Error); return &Recipe; }
    virtual const void* GetPayloadMemory() const override { FString Error; const_cast<UCLPlanetRecipeAsset*>(this)->SynchronizeRadialGuides(Error); return &Recipe; }
    virtual bool ValidatePayload(FString& Error) const override;
    virtual void CollectValidationMessages(TArray<FCFValidationMessage>& Messages) const override;
private:
#if WITH_EDITOR
    TWeakObjectPtr<UCLRadialGuideLibraryAsset> BoundGuideLibrary;
    FDelegateHandle GuideLibraryChanged;
    void BindGuideLibrary();
    void GuideSetChanged();
#endif
};
