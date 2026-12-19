#include "Model/CLTerrainType.h"
#include "CLModelJson.h"
#include "JsonObjectConverter.h"
#include "Serialization/JsonSerializer.h"
#include "Validation/CFValidationTypes.h"

#if WITH_EDITOR
void UCLTerrainTypeAsset::PostEditChangeProperty(FPropertyChangedEvent& Event)
{ if(TerrainType.VolcanicArc.IsActive())TerrainType.SchemaVersion=FMath::Max(14,TerrainType.SchemaVersion); if(TerrainType.Transform.IsActive())TerrainType.SchemaVersion=FMath::Max(13,TerrainType.SchemaVersion); if(TerrainType.Rift.IsActive())TerrainType.SchemaVersion=FMath::Max(TerrainType.Rift.AlgorithmVersion>=3?12:TerrainType.Rift.AlgorithmVersion==2?11:10,TerrainType.SchemaVersion); if(TerrainType.PlacementSuitability.Province.IsActive())TerrainType.SchemaVersion=FMath::Max(9,TerrainType.SchemaVersion); if(TerrainType.SurfaceStack.IsActive())TerrainType.SchemaVersion=FMath::Max(8,TerrainType.SchemaVersion); if(TerrainType.PlacementSuitability.bUsePreferences)TerrainType.SchemaVersion=FMath::Max(7,TerrainType.SchemaVersion);Super::PostEditChangeProperty(Event); if (!(Event.ChangeType & EPropertyChangeType::Interactive)) OnTerrainChanged.Broadcast(); }
void UCLTerrainTypeAsset::PostEditUndo()
{ Super::PostEditUndo(); OnTerrainChanged.Broadcast(); }
#endif

bool FCLTerrainType::Validate(FString& Error) const
{
    if ((SchemaVersion < 1 || SchemaVersion > 14) || (AlgorithmVersion != 1 && AlgorithmVersion != 2) ||
        (SchemaVersion == 1 && AlgorithmVersion != 1) || !Id.IsValid() || Name.TrimStartAndEnd().IsEmpty())
    { Error = TEXT("Terrain type requires schema 1..14, a supported algorithm, a valid ID and a nonempty name"); return false; }
    if (SchemaVersion < 3 && NoiseLayers.ContainsByPredicate([](const auto& L) { return L.Operation != ECLTerrainOperation::Noise; }))
    { Error = TEXT("Terracing requires terrain type schema 3"); return false; }
    if(SchemaVersion<4 && NoiseLayers.ContainsByPredicate([](const auto& L){return L.Operation==ECLTerrainOperation::StampDistribution;}))
    {Error=TEXT("Stamp distributions require terrain schema 4");return false;}
    if (uint8(Coordinates) > uint8(ECLTerrainCoordinates::SphericalSurface) || (Coordinates != ECLTerrainCoordinates::Sphere && SchemaVersion < 5))
    { Error = TEXT("Local terrain coordinates require terrain schema 5"); return false; }
    if (SchemaVersion < 5 && NoiseLayers.ContainsByPredicate([](const auto& L){return L.Operation==ECLTerrainOperation::StampDistribution && L.Distribution.ReliefMode==ECLStampReliefMode::GuideInterval;}))
    { Error = TEXT("Guide-based stamp relief requires terrain schema 5"); return false; }
    if(Coordinates==ECLTerrainCoordinates::SphericalSurface && SchemaVersion<6){Error=TEXT("Spherical surface terrain requires schema 6");return false;}
    if(!Transform.Validate(Error)||!Rift.Validate(Error)||!VolcanicArc.Validate(Error))return false;
    if(VolcanicArc.IsActive()&&(SchemaVersion<14||Transform.IsActive()||Rift.IsActive()||PlacementSuitability.Province.Type!=ECLProvinceType::VolcanicArc||PlacementSuitability.Province.bPlaceholder||Coordinates!=ECLTerrainCoordinates::SphericalSurface||SurfaceStack.IsActive())){Error=TEXT("Volcanic arc requires schema 14, its non-placeholder province and additive local relief");return false;}
    if(VolcanicArc.IsActive()){FCLRiftLandform Additive;Additive.AlgorithmVersion=3;if(!Additive.ValidateNoise(NoiseLayers,Error))return false;}
    if(Transform.IsActive()&&(SchemaVersion<13||Rift.IsActive()||PlacementSuitability.Province.Type!=ECLProvinceType::TransformBelt||PlacementSuitability.Province.bPlaceholder||Coordinates!=ECLTerrainCoordinates::SphericalSurface||SurfaceStack.IsActive())){Error=TEXT("Transform requires schema 13, a non-placeholder Transform Belt and no replacement stack or Rift");return false;}
    if(Transform.IsActive()){FCLRiftLandform Additive;Additive.AlgorithmVersion=3;if(!Additive.ValidateNoise(NoiseLayers,Error))return false;}
    if(Rift.IsActive()&&(SchemaVersion<10||PlacementSuitability.Province.Type!=ECLProvinceType::ContinentalRift||PlacementSuitability.Province.bPlaceholder||Coordinates!=ECLTerrainCoordinates::SphericalSurface||SurfaceStack.IsActive())){Error=TEXT("Physical rift Landforms require schema 10, a non-placeholder Continental Rift definition and no replacement noise/material stack");return false;}
    if(Rift.AlgorithmVersion==2&&SchemaVersion<11){Error=TEXT("Rift profile 2 requires terrain schema 11");return false;}
    if(Rift.AlgorithmVersion==3&&SchemaVersion<12){Error=TEXT("Curated Rift profile 3 requires terrain schema 12");return false;}
    if(!Rift.ValidateNoise(NoiseLayers,Error))return false;
    if(!FCLLandformDeposit::ValidateList(Deposits,Error))return false;
    if(!Deposits.IsEmpty()&&(Coordinates!=ECLTerrainCoordinates::SphericalSurface||PlacementSuitability.Province.bPlaceholder)){Error=TEXT("Deposits require a spherical implemented landform");return false;}
    if(!SurfaceStack.Validate(Error))return false;
    if(SurfaceStack.IsActive()&&SchemaVersion<8){Error=TEXT("Surface rules require terrain schema 8");return false;}
    if(!PlacementSuitability.Validate(Error))return false;
    if(PlacementSuitability.bUsePreferences && SchemaVersion<7){Error=TEXT("Placement preferences require terrain schema 7");return false;}
    if(PlacementSuitability.Province.IsActive()&&SchemaVersion<9){Error=TEXT("Province Landforms require terrain schema 9");return false;}
    if(PlacementSuitability.Province.bPlaceholder&&(!NoiseLayers.IsEmpty()||SurfaceStack.IsActive())){Error=TEXT("Province placeholders retain base terrain and materials; define their relief before adding generation operations");return false;}
    return FCLPlanetCompiler::ValidateNoiseLayers(NoiseLayers, Error);
}
bool FCLTerrainType::ApplyTo(FCLPlanetRecipe& Recipe, FString& Error, const FBox2D* LocalRegion) const
{
    if (!Validate(Error)) return false;
    if(!Deposits.IsEmpty()){Error=TEXT("Deposits require a placed or generated Landform in Planet");return false;}
    if(PlacementSuitability.Province.IsActive()){Error=TEXT("Province Landforms overlay base geology through the regional palette; they cannot replace the planet's base terrain");return false;}
    FCLPlanetRecipe Candidate = Recipe;
    Candidate.SchemaVersion = FMath::Max(9,Candidate.SchemaVersion); Candidate.Coordinates = Coordinates; Candidate.AlgorithmVersion = AlgorithmVersion; Candidate.TerrainTypeId = Id; Candidate.TerrainTypeName = Name;
    Candidate.NoiseLayers = NoiseLayers;Candidate.SurfaceStack=SurfaceStack;if(SurfaceStack.IsActive())Candidate.SchemaVersion=FMath::Max(13,Candidate.SchemaVersion);
    const auto* First = NoiseLayers.FindByPredicate([](const auto& Layer) { return Layer.bEnabled; });
    if (Candidate.BaseSurfaceNormalized == 1 && (Coordinates != ECLTerrainCoordinates::Sphere || !First || First->Operation != ECLTerrainOperation::Noise || First->Blend != ECLNoiseBlend::Override))
    {
        // Stamps and additive/shaping stacks need a neutral input with headroom.
        // Resolve it into the recipe so muting an absolute base layer does not
        // move the remaining noise to the sky. Explicit non-default bases survive.
        const auto* Lower = Candidate.RadialGuides.Guides.FindByPredicate([](const auto& Guide) { return Guide.Name == TEXT("SurfaceMin"); });
        const auto* Upper = Candidate.RadialGuides.Guides.FindByPredicate([](const auto& Guide) { return Guide.Name == TEXT("SurfaceMax"); });
        if (Lower && Upper) Candidate.BaseSurfaceNormalized = (Lower->NormalizedHeight + Upper->NormalizedHeight) * .5;
    }
    if (!FCLPlanetCompiler::Compile(Candidate, Error, nullptr, LocalRegion)) return false;
    Recipe = MoveTemp(Candidate); return true;
}
bool UCLTerrainTypeAsset::ApplyToRecipe(UCLPlanetRecipeAsset* Asset, FString& Error) const
{
    if (!Asset) { Error = TEXT("A contextual planet recipe is required"); return false; }
    FCLPlanetRecipe Candidate = Asset->Recipe;
    if (!TerrainType.ApplyTo(Candidate, Error)) return false;
    Asset->Modify(); Asset->Recipe = MoveTemp(Candidate);
#if WITH_EDITOR
    Asset->PostEditChange(); Asset->MarkPackageDirty();
#endif
    return true;
}
bool FCLTerrainType::ApplyToRegion(FCLPlanetRecipe& Recipe, const FGuid& RegionId, FString& Error) const
{
    if(!Validate(Error))return false;
    if(PlacementSuitability.Province.IsActive()){Error=TEXT("Province Landforms require geology-based generated-region placement");return false;}
    if(Coordinates==ECLTerrainCoordinates::Sphere || Recipe.Coordinates!=Coordinates)
    {Error=TEXT("Region assembly requires a local terrain definition and local planet patch");return false;}
    auto Candidate=Recipe;auto* Region=Candidate.TerrainRegions.FindByPredicate([&](const auto& R){return R.Id==RegionId;});
    if(!Region){Error=TEXT("Terrain region was not found");return false;}
    Region->bSphericalMask=Coordinates==ECLTerrainCoordinates::SphericalSurface;
    Region->TerrainTypeId=Id;Region->TerrainTypeName=Name;Region->AlgorithmVersion=AlgorithmVersion;Region->NoiseLayers=NoiseLayers;Region->SurfaceStack=SurfaceStack;Region->Deposits=Deposits;
    if(!Deposits.IsEmpty()){Candidate.SchemaVersion=FMath::Max(13,Candidate.SchemaVersion);if(!Candidate.SurfaceStack.IsActive())Candidate.SurfaceStack=FCLSurfaceStack::MakeDefault();}
    if(SurfaceStack.IsActive()){Candidate.SchemaVersion=FMath::Max(13,Candidate.SchemaVersion);if(!Candidate.SurfaceStack.IsActive()){Candidate.SurfaceStack.DefaultSurfaceId=SurfaceStack.DefaultSurfaceId;Candidate.SurfaceStack.DefaultSurfaceRevision=SurfaceStack.DefaultSurfaceRevision;}}
    Candidate.SchemaVersion=FMath::Max(9,Candidate.SchemaVersion);
    if(!FCLPlanetCompiler::Compile(Candidate,Error))return false;
    Recipe=MoveTemp(Candidate);return true;
}
bool UCLTerrainTypeAsset::ApplyToRegion(UCLPlanetRecipeAsset* Asset, FGuid RegionId, FString& Error) const
{
    if(!Asset){Error=TEXT("A planet recipe is required");return false;}
    auto Candidate=Asset->Recipe;if(!TerrainType.ApplyToRegion(Candidate,RegionId,Error))return false;
    Asset->Modify();Asset->Recipe=MoveTemp(Candidate);Asset->LandformSources.Add(RegionId,const_cast<UCLTerrainTypeAsset*>(this));
#if WITH_EDITOR
    Asset->PostEditChange();Asset->MarkPackageDirty();
#endif
    return true;
}
void UCLTerrainTypeAsset::PostLoad()
{
    Super::PostLoad();
    if (TerrainType.SchemaVersion >= 1 && TerrainType.SchemaVersion < 4) TerrainType.SchemaVersion = 4;
    Version.SchemaVersion = TerrainType.SchemaVersion;
}
void UCLTerrainTypeAsset::PostDuplicate(EDuplicateMode::Type DuplicateMode)
{
    Super::PostDuplicate(DuplicateMode);
    if (DuplicateMode == EDuplicateMode::Normal) TerrainType.Id = FGuid::NewGuid();
}
FString UCLTerrainTypeAsset::GetSummaryText() const
{ if(TerrainType.Rift.IsActive())return FString::Printf(TEXT("%s: Rift Character %d"),*TerrainType.Name,FMath::RoundToInt32(TerrainType.Rift.Character*100)); return FString::Printf(TEXT("%s: %d noise layers; planet guides supplied by context"), *TerrainType.Name, TerrainType.NoiseLayers.Num()); }
bool UCLTerrainTypeAsset::ValidatePayload(FString& Error) const { return TerrainType.Validate(Error); }
void UCLTerrainTypeAsset::CollectValidationMessages(TArray<FCFValidationMessage>& Messages) const
{
    Super::CollectValidationMessages(Messages); FString Error;
    if (!ValidatePayload(Error)) Messages.Add(FCFValidationMessage::Make(ECFValidationSeverity::Error, TEXT("CL.TerrainType.Invalid"),
        FText::FromString(Error), FText(), TEXT("/TerrainType")));
}
bool UCLTerrainTypeAsset::ImportTerrainTypeJson(const FString& Json, FString& Error)
{
    Error.Reset();
    if (Json.Len() > 256 * 1024) { Error = TEXT("Terrain type JSON exceeds 256 KiB"); return false; }
    TSharedPtr<FJsonObject> Object;
    if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Object) || !Object)
    { Error = TEXT("Invalid terrain type JSON object"); return false; }
    if (!CLModelJson::CheckFields(*Object, *FCLTerrainType::StaticStruct(), Error, TEXT("TerrainType"))) return false;
    double Schema = 0;
    if (!Object->TryGetNumberField(TEXT("schemaVersion"), Schema) || (Schema != 1 && Schema != 2 && Schema != 3 && Schema != 4 && Schema != 5 && Schema != 6 && Schema != 7 && Schema != 8 && Schema != 9 && Schema != 10 && Schema != 11 && Schema != 12 && Schema != 13 && Schema != 14))
    { Error = TEXT("Terrain type requires schemaVersion 1..14"); return false; }
    FCLTerrainType Candidate; FText Reason;
    if (!FJsonObjectConverter::JsonObjectToUStruct(Object.ToSharedRef(), &Candidate, 0, 0, false, &Reason))
    { Error = Reason.ToString(); return false; }
    if (!Candidate.Validate(Error)) return false;
    Candidate.SchemaVersion = Candidate.VolcanicArc.IsActive()?14:Candidate.Transform.IsActive()?13:Candidate.Rift.IsActive()?(Candidate.Rift.AlgorithmVersion>=3?12:Candidate.Rift.AlgorithmVersion==2?11:10):Candidate.PlacementSuitability.Province.IsActive()?9:Candidate.SurfaceStack.IsActive()?8:Candidate.PlacementSuitability.bUsePreferences?7:Candidate.Coordinates==ECLTerrainCoordinates::SphericalSurface?6:5;
    Modify(); TerrainType = MoveTemp(Candidate);
#if WITH_EDITOR
    PostEditChange(); MarkPackageDirty();
#endif
    return true;
}
