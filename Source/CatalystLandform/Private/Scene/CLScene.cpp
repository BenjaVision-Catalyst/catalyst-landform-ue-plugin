#include "Scene/CLScene.h"
#include "Model/CLSpatialCave.h"
#include "VoxelMinimal.h"
#include "Model/CLPlanetRecipe.h"
#include "Model/CLSphericalPatches.h"

namespace
{
constexpr int32 SampleBatchSize = 512;

bool ValidateQuery(const FCLSceneQuery& Query, FString& Error)
{
    Error.Reset();
    if (!FMath::IsFinite(Query.FootprintMeters) || Query.FootprintMeters != 0)
    {
        Error = TEXT("Scene supports point queries only; filtered footprints are not qualified");
        return false;
    }
    return true;
}

bool IsFinitePosition(const FVector3d& P)
{
    return !P.ContainsNaN() && FMath::IsFinite(P.SizeSquared());
}
}

FCLScene::FCLScene(TSharedPtr<const FCLCompiledPlanetRecipe> InPlan) : RadialPlan(MoveTemp(InPlan)) {}

TSharedPtr<const FCLScene> FCLScene::FromPlanet(TSharedPtr<const FCLCompiledPlanetRecipe> Plan,FString& Error)
{
    Error.Reset();
    if (!Plan || !FMath::IsFinite(Plan->RadiusMeters) || Plan->RadiusMeters <= 0 ||
        Plan->Coordinates == ECLTerrainCoordinates::LocalPatch || FCLSphericalPatches::IsFace(Plan->SurfacePatch))
    {
        Error = TEXT("Planet scene requires a compiled whole spherical planet, not a local or face-scoped plan");
        return nullptr;
    }
    TSharedPtr<FCLScene> Scene=MakeShareable(new FCLScene(MoveTemp(Plan)));
    if(Scene->RadialPlan->Rock&&Scene->RadialPlan->Rock->bNeedsRegions&&!Scene->BuildRockSettings(Error))return nullptr;
    return Scene;
}

double FCLScene::OuterRadiusMeters() const { return RadialPlan->RadiusMeters; }
bool FCLScene::IsHeightOnly() const { return !RadialPlan->BaseVolume&&!RadialPlan->Volumes&&!(RadialPlan->Caves&&RadialPlan->Caves->Cutters); }

FBox3d FCLScene::SolidBoundsMeters() const
{
    const double Extent = OuterRadiusMeters();
    return FBox3d(FVector3d(-Extent), FVector3d(Extent));
}

bool FCLScene::SampleShape(const FCLSceneQuery& Query, TArray<FCLSceneShapeSample>& Out, FString& Error) const
{
    Out.Reset();
    if (!ValidateQuery(Query, Error)) return false;
    Out.SetNum(Query.PositionsMeters.Num());
    for (int32 Start = 0; Start < Out.Num(); Start += SampleBatchSize)
    {
        const int32 Count = FMath::Min(SampleBatchSize, Out.Num() - Start);
        TArray<FVector> Positions;
        Positions.Reserve(Count);
        for (int32 I = 0; I < Count; ++I)
        {
            const FVector3d& P = Query.PositionsMeters[Start + I];
            Positions.Add(IsFinitePosition(P) ? P : FVector3d::ZeroVector);
        }
        TArray<double> Heights;
        TArray<double> Fields;
        if(RadialPlan->Caves&&RadialPlan->Caves->Spatial)
        {RadialPlan->Caves->Spatial->SamplePlanet(*RadialPlan,Positions,Fields);Heights.Init(0,Count);}
        else
        {
            RadialPlan->SampleHeightsMeters(Positions, Heights);
            RadialPlan->SampleRadialFields(Positions, Heights, Fields);
        }
        for (int32 I = 0; I < Count; ++I)
        {
            const FVector3d& P = Query.PositionsMeters[Start + I];
            auto& Sample = Out[Start + I];
            if (!IsFinitePosition(P) || !FMath::IsFinite(Heights[I])) continue;
            Sample.FieldMeters = Fields[I];
            Sample.State = ECLSceneSampleState::Known;
        }
        if(RadialPlan->Caves&&RadialPlan->Caves->Cutters&&!RadialPlan->Caves->Spatial)RadialPlan->Caves->Cutters->ComposeBatch(Positions,Fields);
        if(RadialPlan->Volumes||RadialPlan->Caves)
        {
            if(RadialPlan->Volumes&&!(RadialPlan->Caves&&RadialPlan->Caves->Spatial))RadialPlan->Volumes->ComposeBatch(Positions,Fields);
            for(int32 I=0;I<Count;++I)if(Out[Start+I].State==ECLSceneSampleState::Known)Out[Start+I].FieldMeters=Fields[I];
        }
    }
    return true;
}

bool FCLScene::SampleCaveVoid(const FCLSceneQuery& Query,TArray<FCLSceneShapeSample>& Out,FString& Error,const FCLCompiledCaveVolume* SelectedCutters)const
{
    Out.Reset();if(!ValidateQuery(Query,Error))return false;Out.SetNum(Query.PositionsMeters.Num());
    for(int32 Start=0;Start<Out.Num();Start+=SampleBatchSize)
    {
        const int32 Count=FMath::Min(SampleBatchSize,Out.Num()-Start);TArray<FVector> Positions;
        for(int32 I=0;I<Count;++I)Positions.Add(IsFinitePosition(Query.PositionsMeters[Start+I])?Query.PositionsMeters[Start+I]:FVector::ZeroVector);
        TArray<double> Air;Air.Init(FVoxelUtilities::NaNf(),Count);
        const auto* AirCutters=SelectedCutters?SelectedCutters:(RadialPlan->Caves?RadialPlan->Caves->Cutters.Get():nullptr);
        if(AirCutters)AirCutters->ComposeBatch(Positions,Air);else Air.Init(-1.,Count);
        TArray<double> H,Natural;
        const bool BoundedSurface=RadialPlan->SurfaceRange.IsValid()||(RadialPlan->WatershedSurface&&RadialPlan->WatershedSurface->SurfaceRange.IsValid());
        if(AirCutters&&!RadialPlan->BaseVolume&&!RadialPlan->Volumes&&BoundedSurface)
        {
            constexpr double ExteriorMargin=2.;
            // Outside the generated void, -Air is already a positive exclusion
            // bound. Terrain clipping cannot create a cave there; evaluating
            // planet geology for those empty-space queries only adds work.
            // A continuous positive cap joins that bound to terrain clipping.
            // Every negative value and the actual cave/surface zero set remain
            // unchanged, without a positive-field jump at an exterior portal.
            // The same native sphere node bounds the original solid.
            // The calibrated surface and conditioned valleys are bounded below
            // by MinimumHeightMeters. A larger-radius natural sphere can only
            // decrease this field, so it cannot beat -Air at these points.
            H.Init(RadialPlan->MinimumHeightMeters,Count);RadialPlan->SampleRadialFields(Positions,H,Natural);
            TArray<FVector> Needed;TArray<int32> Indices;
            for(int32 I=0;I<Count;++I)
            {
                if(Air[I]<-ExteriorMargin){Natural[I]=-Air[I];continue;}
                if(Natural[I]>-Air[I]){Needed.Add(Positions[I]);Indices.Add(I);}
            }
            if(!Needed.IsEmpty())
            {
                TArray<double> Height,Field;RadialPlan->SampleHeightsMeters(Needed,Height);RadialPlan->SampleRadialFields(Needed,Height,Field);
                for(int32 I=0;I<Indices.Num();++I)Natural[Indices[I]]=Field[I];
            }
            for(int32 I=0;I<Count;++I)if(IsFinitePosition(Query.PositionsMeters[Start+I])){Out[Start+I].State=ECLSceneSampleState::Known;Out[Start+I].FieldMeters=FMath::Max(-Air[I],FMath::Min(Natural[I],Air[I]+ExteriorMargin));}
            continue;
        }
        RadialPlan->SampleHeightsMeters(Positions,H);RadialPlan->SampleRadialFields(Positions,H,Natural);
        auto Cut=Natural;

        if(RadialPlan->Caves&&RadialPlan->Caves->Cutters)RadialPlan->Caves->Cutters->ComposeBatch(Positions,Cut);
        auto Final=Cut;if(RadialPlan->Volumes)RadialPlan->Volumes->ComposeBatch(Positions,Final);
        for(int32 I=0;I<Count;++I)
        {
            auto& S=Out[Start+I];if(!IsFinitePosition(Query.PositionsMeters[Start+I]))continue;
            S.State=ECLSceneSampleState::Known;
            // Intersection of original solid, generated cave air and final air.
            // This closes entrance cutters at the real surface, respects backfill,
            // and excludes unrelated authored excavations outside the cave network.
            S.FieldMeters=FMath::Max3(Natural[I],-Air[I],-Final[I]);
        }
    }
    return true;
}

// Loose Rock material is anchored to the generated exterior, never a live cut.
bool FCLScene::BuildRockSettings(FString& Error)
{
    // Analyse the uncut exterior once. Never condition terrain or feed material choices back into drainage.
    FCLWatershedSettings Analysis;
    Analysis.ValleyWidthMeters=1000;
    RockDrainage=FCLCompiledWatershed::Compile(Analysis,*RadialPlan,Error,false);
    if(!RockDrainage)return false;
    const auto& Cells=RockDrainage->GetCells();
    const double Sea=RadialPlan->Guides.FindByPredicate([](const auto& G){return G.Name==TEXT("OceanHeight");})->HeightMeters;
    RockSettings.Init(1,Cells.Num());
    for(int32 I=0;I<Cells.Num();++I)
    {
        const auto& C=Cells[I];
        if(C.bOcean||C.bLake)continue;
        const double Elevation=C.HeightMeters-Sea;
        double MaxGrade=0;
        bool Channel=false,Basin=false;
        for(int32 J:C.Neighbours)
        {
            const auto& N=Cells[J];
            const double Run=(C.Direction-N.Direction).Length()*RockDrainage->ReferenceRadiusMeters;
            MaxGrade=FMath::Max(MaxGrade,FMath::Abs(C.HeightMeters-N.HeightMeters)/Run);
            Channel|=N.AccumulatedAreaSquareMeters>=Analysis.ChannelAreaSquareMeters&&!N.bOcean;
            Basin|=N.bLake;
        }
        auto Allow=[&](ECLRockSetting Setting){RockSettings[I]|=1u<<uint8(Setting);};
        if(MaxGrade<.55)Allow(ECLRockSetting::GentleLand);
        const bool Terrace=MaxGrade<.75&&(Channel||Elevation<90);
        if(Terrace)Allow(ECLRockSetting::Terrace);
        // Bars and beaches share stock with inland sheets and the foot of rocky slopes.
        const bool LowRunoff=!Channel&&C.AccumulatedAreaSquareMeters<Analysis.ChannelAreaSquareMeters;
        if(Terrace||(LowRunoff&&MaxGrade<.35))Allow(ECLRockSetting::SandSheet);
        if(Terrace||(MaxGrade>=.35&&MaxGrade<.8))Allow(ECLRockSetting::GravelBed);
        if(MaxGrade<.75&&Elevation<35)Allow(ECLRockSetting::Shore);
        if(Basin&&C.AccumulatedAreaSquareMeters<Analysis.ChannelAreaSquareMeters)Allow(ECLRockSetting::BasinMargin);
        if(Elevation>70&&MaxGrade<.8)Allow(ECLRockSetting::Upland);
    }
    return true;
}

TArray<FCLRockSite> FCLScene::RockSites(TConstArrayView<FVector> Positions) const
{
    const auto& Plan=*RadialPlan;
    TArray<FVector> Directions;
    Directions.Reserve(Positions.Num());
    for(const FVector& P:Positions)Directions.Add(IsFinitePosition(P)&&!P.IsNearlyZero()?P.GetSafeNormal():FVector::UpVector);
    TArray<double> Depths;
    Plan.SampleExteriorHeightsMeters(Directions,Depths);
    TArray<FCLRockSite> Sites;
    Sites.SetNum(Depths.Num());
    for(int32 I=0;I<Depths.Num();++I)
    {
        Sites[I].Depth=Depths[I]+Plan.RadiusMeters-Positions[I].Length();
        if(!RockDrainage)continue;
        const int32 Cell=RockDrainage->FindCell(Directions[I]);
        if(RockSettings.IsValidIndex(Cell))Sites[I].Settings=RockSettings[Cell];
    }
    return Sites;
}

bool FCLScene::SampleGeology(const FCLSceneQuery& Query,TArray<FCLRockSample>& Out,FString& Error)const
{
    Out.Reset();if(!ValidateQuery(Query,Error))return false;Out.SetNum(Query.PositionsMeters.Num());
    if(!RadialPlan->Rock)return true;
    TArray<FCLRockSite> Sites;
    if(RadialPlan->Rock->bNeedsColumn)Sites=RockSites(Query.PositionsMeters);
    for(int32 I=0;I<Out.Num();++I)Out[I]=RadialPlan->Rock->SampleMaterial(
        RadialPlan->RockPositionMeters(Query.PositionsMeters[I]),nullptr,Sites.IsEmpty()?FCLRockSite{}:Sites[I]);
    return true;
}

bool FCLScene::SampleBaseSurfaces(const FCLSceneQuery& Query, TArray<FCLSceneSurfaceSample>& Out, FString& Error) const
{
    Out.Reset();
    if (!ValidateQuery(Query, Error)) return false;
    check(!RadialPlan->Rock);
    if(RadialPlan->BaseVolume||RadialPlan->Volumes)
    {
        Out.SetNum(Query.PositionsMeters.Num());
        for(int32 Start=0;Start<Out.Num();Start+=SampleBatchSize)
        {
            const int32 Count=FMath::Min(SampleBatchSize,Out.Num()-Start);TArray<FVector3d> Probes;
            // Native float fields need a 5 cm derivative baseline to avoid
            // amplifying micrometre distance rounding into material-weight drift.
            constexpr double E=.05;
            for(int32 I=0;I<Count;++I)
            {
                const auto& P=Query.PositionsMeters[Start+I];
                for(const FVector3d Axis:{FVector3d(E,0,0),FVector3d(0,E,0),FVector3d(0,0,E)}){Probes.Add(P+Axis);Probes.Add(P-Axis);}
            }
            TArray<FCLSceneShapeSample> Shape;if(!SampleShape({Probes},Shape,Error)){Out.Reset();return false;}
            for(int32 I=0;I<Count;++I)
            {
                const auto& P=Query.PositionsMeters[Start+I];auto& Sample=Out[Start+I];
                if(!IsFinitePosition(P)){Sample.State=ECLSceneSampleState::InvalidQuery;continue;}
                if(!RadialPlan->Surfaces||P.IsNearlyZero())continue;
                const int32 K=I*6;const FVector3d N=FVector3d(Shape[K].FieldMeters-Shape[K+1].FieldMeters,Shape[K+2].FieldMeters-Shape[K+3].FieldMeters,Shape[K+4].FieldMeters-Shape[K+5].FieldMeters).GetSafeNormal();
                const double Radius=P.Length(),Height=Radius-RadialPlan->RadiusMeters;
                const double Slope=FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(FVector3d::DotProduct(N,P/Radius),0.,1.)));
                auto W=RadialPlan->SurfaceWeightsAt(P/Radius,Height,Slope);
                if (RadialPlan->Volumes) for(const auto& U:RadialPlan->Volumes->Units)
                {
                    auto Ramp=[](double X){const double T=FMath::Clamp(X,0.,1.);return T*T*(3-2*T);};
                    const double Alpha=U.Feather>0?Ramp((Radius-U.Low)/U.Feather)*Ramp((U.High-Radius)/U.Feather):double(Radius>=U.Low&&Radius<=U.High);
                    for(double& V:W.Values)V*=1-Alpha;W.Values[U.SurfaceIndex]+=Alpha;
                }
                Sample.State=ECLSceneSampleState::Known;
                for(int32 J=0;J<RadialPlan->Surfaces->Ids.Num();++J)if(W.Values[J]>0)
                    Sample.Weights.Add({RadialPlan->Surfaces->Ids[J],RadialPlan->Surfaces->Revisions[J],W.Values[J]});
            }
        }
        return true;
    }
    Out.SetNum(Query.PositionsMeters.Num());
    for (int32 Start = 0; Start < Out.Num(); Start += SampleBatchSize)
    {
        const int32 Count = FMath::Min(SampleBatchSize, Out.Num() - Start);
        TArray<FVector> Directions;
        Directions.Reserve(Count);
        for (int32 I = 0; I < Count; ++I)
        {
            const FVector3d& P = Query.PositionsMeters[Start + I];
            Directions.Add(IsFinitePosition(P) ? P.GetSafeNormal() : FVector3d::ZeroVector);
        }
        TArray<FCLSurfaceWeights> Weights;
        if (RadialPlan->Surfaces) RadialPlan->SampleSurfaceWeights(Directions, Weights);
        for (int32 I = 0; I < Count; ++I)
        {
            const FVector3d& P = Query.PositionsMeters[Start + I];
            auto& Sample = Out[Start + I];
            if (!IsFinitePosition(P)) { Sample.State = ECLSceneSampleState::InvalidQuery; continue; }
            // Exterior attribution is undefined at the body centre. Absence of a
            // material contribution never means the shape is missing or air.
            if (!RadialPlan->Surfaces || P.IsNearlyZero()) continue;
            Sample.State = ECLSceneSampleState::Known;
            for (int32 K = 0; K < RadialPlan->Surfaces->Ids.Num(); ++K)
            {
                const double Weight = Weights[I].Values[K];
                if (Weight > 0) Sample.Weights.Add({RadialPlan->Surfaces->Ids[K], RadialPlan->Surfaces->Revisions[K], Weight});
            }
        }
    }
    return true;
}


bool FCLScene::SampleMaterials(const FCLSceneQuery& Query,TArray<FCLMaterialSample>& Out,FString& Error,bool SurfaceTypes)const
{
    Out.Reset();if(!ValidateQuery(Query,Error))return false;Out.SetNum(Query.PositionsMeters.Num());
    TArray<FCLSceneSurfaceSample> Base;
    TArray<FCLRockSite> Sites;
    if(RadialPlan->Rock&&RadialPlan->Rock->bNeedsColumn)Sites=RockSites(Query.PositionsMeters);
    const bool bUseBaseSurfaces = SurfaceTypes && !RadialPlan->Rock;
    if(bUseBaseSurfaces&&!SampleBaseSurfaces(Query,Base,Error)){Out.Reset();return false;}
    for(int32 I=0;I<Out.Num();++I)
    {
        const auto& P=Query.PositionsMeters[I];auto& S=Out[I];
        if(!IsFinitePosition(P)){S.State=ECLSceneSampleState::InvalidQuery;continue;}
        if(P.Length()>OuterRadiusMeters()){S.State=ECLSceneSampleState::OutsideDomain;continue;}
        S.State=bUseBaseSurfaces?Base[I].State:(RadialPlan->Rock||RadialPlan->Surfaces?ECLSceneSampleState::Known:ECLSceneSampleState::NoContribution);
        if(bUseBaseSurfaces)for(const auto& W:Base[I].Weights)S.Surfaces.Values[RadialPlan->Surfaces->Find(W.Id,W.Revision)]=W.Weight;
        if(RadialPlan->Rock)
        {
            // Resolve the bed once for both rendering and physical properties.
            // Keep prepared cave surfaces when available.
            const bool bPrepared = Sites.IsEmpty() && SurfaceTypes && RadialPlan->Caves && RadialPlan->Caves->Spatial
                && RadialPlan->Caves->Spatial->TryPreparedSurfaces(P, S.Surfaces);
            S.Substrate = RadialPlan->Rock->SampleMaterial(RadialPlan->RockPositionMeters(P),
                SurfaceTypes && !bPrepared ? &S.Surfaces : nullptr,Sites.IsEmpty()?FCLRockSite{}:Sites[I]);
            S.Material = S.Substrate;
            if(S.Substrate.bValid)S.Properties=FLinearColor(S.Substrate.MiningResistance,S.Substrate.Erodibility,1,0);
        }
    }
    if(RadialPlan->MaterialLayers)RadialPlan->MaterialLayers->Apply(*RadialPlan,Query.PositionsMeters,Out);
    const bool PaintedVolumes=SurfaceTypes&&RadialPlan->Volumes&&RadialPlan->Volumes->Operations.ContainsByPredicate([](const auto& O){return O.SurfaceIndex!=INDEX_NONE;});
    for(int32 I=0;I<Out.Num();++I)
    {
        auto& S=Out[I];if(S.State!=ECLSceneSampleState::Known)continue;
        if(PaintedVolumes)
        {
            const auto& P=Query.PositionsMeters[I];const double H=RadialPlan->SampleHeightMeters(P);TArray<double> Field;
            RadialPlan->SampleRadialFields(MakeArrayView(&P,1),MakeArrayView(&H,1),Field);
            if(RadialPlan->Caves&&RadialPlan->Caves->Cutters)Field[0]=RadialPlan->Caves->Cutters->Compose(P,Field[0]);
            RadialPlan->Volumes->Compose(P,Field[0],&S.Surfaces);
        }
        if(SurfaceTypes&&RadialPlan->Surfaces)
        {
            int32 Dominant=INDEX_NONE;for(int32 K=0;K<RadialPlan->Surfaces->Ids.Num();++K)
                if(S.Surfaces.Values[K]>0&&(Dominant==INDEX_NONE||S.Surfaces.Values[K]>S.Surfaces.Values[Dominant]))Dominant=K;
            if(Dominant!=INDEX_NONE){S.Material.VisibleSurfaceId=RadialPlan->Surfaces->Ids[Dominant];S.Material.VisibleSurfaceRevision=RadialPlan->Surfaces->Revisions[Dominant];}
        }
    }
    return true;
}
bool FCLScene::SampleSurfaces(const FCLSceneQuery& Query,TArray<FCLSceneSurfaceSample>& Out,FString& Error)const
{
    TArray<FCLMaterialSample> Samples;if(!SampleMaterials(Query,Samples,Error)){Out.Reset();return false;}
    Out.SetNum(Samples.Num());
    for(int32 I=0;I<Samples.Num();++I)
    {
        auto& S=Out[I];S.State=Samples[I].State;S.Weights.Reset();if(!RadialPlan->Surfaces)continue;
        for(int32 K=0;K<RadialPlan->Surfaces->Ids.Num();++K)if(Samples[I].Surfaces.Values[K]>0)
            S.Weights.Add({RadialPlan->Surfaces->Ids[K],RadialPlan->Surfaces->Revisions[K],Samples[I].Surfaces.Values[K]});
    }
    return true;
}
