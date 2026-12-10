#if WITH_DEV_AUTOMATION_TESTS
#include "CLWatershedDebug.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "Model/CLWatershed.h"
#include "Misc/AutomationTest.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
FCLPlanetRecipe CLWatershedDebugRecipe(FString& Error)
{
    FString J;FFileHelper::LoadFileToString(J,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/Watershed.json")));
    TStrongObjectPtr<UCLPlanetRecipeAsset> A(NewObject<UCLPlanetRecipeAsset>());if(!A->ImportRecipeJson(J,Error))return {};
    auto R=A->Recipe;R.ElevationDistribution.bEnabled=false;R.NoiseLayers.Reset();R.BaseStructure.Reset();R.BaseSurfaceNormalized=.7;R.RadiusMeters=1000;
    for(auto& G:R.RadialGuides.Guides)if(G.Name==TEXT("SurfaceMin"))G.NormalizedHeight=.4;else if(G.Name==TEXT("SurfaceMax"))G.NormalizedHeight=.8;else if(G.Name==TEXT("OceanHeight"))G.NormalizedHeight=.6;
    FCLPlanetFeature Ocean;Ocean.Id=FGuid(8,0,0,1);Ocean.Name=TEXT("Connected ocean");Ocean.LocationDegrees=FVector2D(90,0);Ocean.HalfExtentDegrees=FVector2D(60,60);Ocean.Relief.Fraction=-.5;
    auto Lake=Ocean;Lake.Id=FGuid(8,0,0,2);Lake.Name=TEXT("Inland basin");Lake.LocationDegrees=FVector2D(-90,0);Lake.HalfExtentDegrees=FVector2D(16,16);Lake.Relief.Fraction=-.625;
    auto Shelf=Ocean;Shelf.Id=FGuid(8,0,0,3);Shelf.Name=TEXT("Uplifted shelf");Shelf.LocationDegrees=FVector2D(0,90);Shelf.HalfExtentDegrees=FVector2D(40,40);Shelf.Relief.Fraction=.2;
    auto Second=Lake;Second.Id=FGuid(8,0,0,4);Second.Name=TEXT("Uplifted inland basin");Second.LocationDegrees=Shelf.LocationDegrees;
    R.BaseStructure={Ocean,Lake,Shelf,Second};return R;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLWatershedDebugGeometryTest,"Catalyst.Landform.Watershed.DebugGeometry",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLWatershedDebugGeometryTest::RunTest(const FString&)
{
    FString Error;auto R=CLWatershedDebugRecipe(Error);if(!Error.IsEmpty()){AddError(Error);return false;}
    const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P){AddError(Error);return false;}
    const auto D=FCLWatershedPresentationGeometry::Build(*P);if(!TestTrue(TEXT("Accepted drainage produces debug geometry"),D.IsValid()))return false;
    const auto ReadOnly=FCLCompiledWatershed::Compile(R.Watershed,*P,Error,false);
    if(!TestTrue(TEXT("Read-only watershed analysis resolves wet cells"),ReadOnly.IsValid()&&ReadOnly->OceanCells>0))return false;
    TestEqual(TEXT("Read-only analysis conditions no terrain"),ReadOnly->ConditionedReaches,0);
    TestEqual(TEXT("Read-only sampling preserves source height"),ReadOnly->MapHeight(FVector::ZAxisVector,-25.),-25.);
    const auto Play=FCLWatershedPresentationGeometry::Build(*P,nullptr,false);
    if(!TestTrue(TEXT("Gameplay uses the same accepted geometry"),Play.IsValid()))return false;
    TestEqual(TEXT("Gameplay gets the same surface triangles"),Play->Water.TriangleCount(),D->Water.TriangleCount());
    TestEqual(TEXT("Gameplay gets the same refined shores"),Play->Shores.Num(),D->Shores.Num());
    TestTrue(TEXT("Gameplay skips editor drainage lines"),Play->Paths.IsEmpty());
    const auto Covered=FCLWatershedPresentationGeometry::Build(*P,nullptr,false,true);
    if(!TestTrue(TEXT("Render coverage retains the accepted watershed"),Covered.IsValid()&&Covered->Source==D->Source))return false;
    const auto Area=[](const UE::Geometry::FDynamicMesh3& Mesh)
    {
        double Sum=0.;
        for(int32 Triangle:Mesh.TriangleIndicesItr())
        {
            const auto Face=Mesh.GetTriangle(Triangle);
            const auto A=Mesh.GetVertex(Face.A);
            Sum+=FVector::CrossProduct(Mesh.GetVertex(Face.B)-A,Mesh.GetVertex(Face.C)-A).Length()*.5;
        }
        return Sum;
    };
    TestTrue(TEXT("Render coverage extends past the traced shoreline"),Area(Covered->Water)>Area(D->Water));
    TestEqual(TEXT("Render coverage preserves the number of water bodies"),Covered->Bodies.Num(),D->Bodies.Num());
    for(int32 I=0;I<Covered->Bodies.Num();++I)
        TestEqual(TEXT("Render coverage preserves basin water levels"),Covered->Bodies[I].HeightMeters,D->Bodies[I].HeightMeters);
    for(int32 Vertex:Covered->Water.VertexIndicesItr())
    {
        const double Height=Covered->Water.GetVertex(Vertex).Length()-P->RadiusMeters;
        if(!TestTrue(TEXT("Covered vertex remains at a basin waterline"),
            Covered->Bodies.ContainsByPredicate([Height](const auto& Body){return FMath::IsNearlyEqual(Height,Body.HeightMeters,1.e-6);})))return false;
    }
    for(const auto& WaterBody:Play->Bodies)if(WaterBody.Triangles>0)
        TestTrue(TEXT("A rendered water body has a wet interior sample"),WaterBody.MaximumDepthMeters>0&&WaterBody.InteriorDirection.IsNormalized());
    TestTrue(TEXT("Native mesh is topologically valid"),D->Water.CheckValidity({},UE::Geometry::EValidityCheckFailMode::ReturnOnly));
    TestTrue(TEXT("Ocean and lakes have filled surfaces and shore boundaries"),D->Bodies.Num()>=3&&D->Bodies[0].Triangles>0&&D->Shores.Num()>0);
    TSet<int64> Levels;int32 LakeTriangles=0;for(int32 I=1;I<D->Bodies.Num();++I)if(D->Bodies[I].Triangles){Levels.Add(FMath::RoundToInt64(D->Bodies[I].HeightMeters*1000));LakeTriangles+=D->Bodies[I].Triangles;}
    TestTrue(TEXT("Distinct inland basins retain distinct levels"),Levels.Num()>=2&&LakeTriangles>0);
    double RadiusError=0,ShoreError=0;TArray<FVector> Directions;
    for(int32 V:D->Water.VertexIndicesItr())
    {
        const FVector Pnt=D->Water.GetVertex(V);double Best=DBL_MAX;for(const auto& B:D->Bodies)Best=FMath::Min(Best,FMath::Abs(Pnt.Size()-P->RadiusMeters-B.HeightMeters));RadiusError=FMath::Max(RadiusError,Best);
        TestFalse(TEXT("Water vertices are finite"),Pnt.ContainsNaN());
    }
    TestTrue(TEXT("Water surfaces follow body radial levels"),RadiusError<1.e-8);
    for(const auto& S:D->Shores)Directions.Append({S.A.GetSafeNormal(),S.B.GetSafeNormal()});
    TArray<double> Heights;P->SampleHeightsMeters(Directions,Heights);
    for(int32 I=0;I<D->Shores.Num();++I)for(int32 K=0;K<2;++K)ShoreError=FMath::Max(ShoreError,FMath::Abs(Heights[2*I+K]-D->Bodies[D->Shores[I].Body].HeightMeters));
    TestTrue(TEXT("Shore boundaries meet final native terrain within 0.5 m in the bounded fixture"),ShoreError<.5);
    const auto& C=P->Watershed->GetCells();TSet<uint64> Edges;int32 Count=0;double DrapeError=0;
    for(const auto& Path:D->Paths)
    {
        TestEqual(TEXT("Native spline retains every draped edge sample"),Path.Curve.Points.Num(),1+4*(Path.Cells.Num()-1));
        for(int32 I=1;I<Path.Cells.Num();++I){const int32 A=Path.Cells[I-1],B=Path.Cells[I];TestEqual(TEXT("Spline follows the final receiver"),C[A].Receiver,B);const uint64 Key=uint64(A)<<32|uint32(B);TestFalse(TEXT("Routing edges are never duplicated at junctions"),Edges.Contains(Key));Edges.Add(Key);++Count;}
        Directions.Reset();for(const auto& V:Path.Curve.Points){Directions.Add(V.OutVal.GetSafeNormal());TestEqual(TEXT("Native linear interpolation cannot overshoot across ridges"),V.InterpMode,CIM_Linear);}
        P->SampleHeightsMeters(Directions,Heights);for(int32 I=0;I<Heights.Num();++I)DrapeError=FMath::Max(DrapeError,FMath::Abs(Path.Curve.Points[I].OutVal.Size()-P->RadiusMeters-Heights[I]-.05));
    }
    TestEqual(TEXT("Spline chains cover every selected drainage edge exactly once"),Count,D->RoutingEdges);TestTrue(TEXT("River paths sample the native surface"),DrapeError<1.e-7);
    FCLCompileProgress Cancel;Cancel.Cancelled=true;TestFalse(TEXT("Superseded debug work cancels"),FCLWatershedPresentationGeometry::Build(*P,&Cancel).IsValid());
    auto Dry=R;Dry.Watershed.bEnabled=false;const auto Off=FCLPlanetCompiler::Compile(Dry,Error);TestTrue(TEXT("Disabled Watershed creates no debug water"),Off&&!FCLWatershedPresentationGeometry::Build(*Off));
    auto Constant=R;Constant.BaseStructure.Reset();Constant.BaseSurfaceNormalized=.5;
    const auto Ocean=FCLPlanetCompiler::Compile(Constant,Error);const auto OceanDebug=Ocean?FCLWatershedPresentationGeometry::Build(*Ocean):nullptr;
    TestTrue(TEXT("All-ocean debug is closed and contains no invented shores or rivers"),OceanDebug&&OceanDebug->Bodies[0].Triangles>0&&OceanDebug->Shores.IsEmpty()&&OceanDebug->Paths.IsEmpty()&&OceanDebug->Water.CheckValidity({},UE::Geometry::EValidityCheckFailMode::ReturnOnly));
    Constant.BaseSurfaceNormalized=.99;const auto Land=FCLPlanetCompiler::Compile(Constant,Error);const auto LandDebug=Land?FCLWatershedPresentationGeometry::Build(*Land):nullptr;
    TestTrue(TEXT("All-land closed-terminal profiles invent no water surface"),LandDebug&&LandDebug->Water.TriangleCount()==0&&LandDebug->Shores.IsEmpty());
    AddInfo(FString::Printf(TEXT("%d water triangles; %d bodies; %d shore segments; %d paths / %d edges; shore error %.6f m; %.3f s"),D->Water.TriangleCount(),D->Bodies.Num(),D->Shores.Num(),D->Paths.Num(),Count,ShoreError,D->Seconds));return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLWatershedVolumeTest, "Catalyst.Landform.Watershed.VolumeWater",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCLWatershedVolumeTest::RunTest(const FString&)
{
    FString Error;
    auto Recipe = CLWatershedDebugRecipe(Error);
    if (!Error.IsEmpty()) { AddError(Error); return false; }
    Recipe.bUseBaseVolume = true;
    Recipe.BaseVolume.ApplyCharacter(.62);
    Recipe.Watershed.AnalysisSubdivisions = 4;
    Recipe.Watershed.ValleyWidthMeters = 200.;
    const auto Plan = FCLPlanetCompiler::Compile(Recipe, Error);
    if (!Plan) { AddError(Error); return false; }

    const auto Water = FCLWatershedPresentationGeometry::Build(*Plan, nullptr, false, true);
    if (!TestTrue(TEXT("The volume has water on its accepted exterior"), Water.IsValid() && Water->Water.TriangleCount() > 0))
        return false;
    TestEqual(TEXT("Water extraction leaves terrain conditioning alone"), Water->Source->ConditionedReaches, 0);
    TestTrue(TEXT("Preview water is bound to the accepted terrain"), Water->TerrainWatershed == Plan->Watershed);
    const auto* Sea = Plan->Guides.FindByPredicate([](const auto& Guide) { return Guide.Name == TEXT("OceanHeight"); });
    TestEqual(TEXT("The ocean retains the authored level"), Water->Bodies[0].HeightMeters, Sea->HeightMeters);

    const auto& Cells = Water->Source->GetCells();
    TArray<FVector> Directions;
    for (const auto& Cell : Cells) Directions.Add(Cell.Direction);
    TArray<double> ExteriorHeights, LayerHeights;
    Plan->SampleExteriorHeightsMeters(Directions, ExteriorHeights);
    Plan->SampleHeightsMeters(Directions, LayerHeights);
    int32 Changed = 0;
    double WorstError = 0.;
    for (int32 Index = 0; Index < Cells.Num(); ++Index)
    {
        Changed += FMath::Abs(ExteriorHeights[Index] - LayerHeights[Index]) > 1.;
        WorstError = FMath::Max(WorstError, FMath::Abs(Cells[Index].HeightMeters - ExteriorHeights[Index]));
    }
    TestTrue(TEXT("The fixture distinguishes volume relief from layer elevations"), Changed > 0);
    TestTrue(TEXT("Water classifies the sampled volume exterior"), WorstError < 1.e-6);
    const auto Clipped = FCLWatershedPresentationGeometry::Build(*Plan, nullptr, false, false);
    if (!TestNotNull(TEXT("The clipped volume water mesh builds"), Clipped.Get())) return false;
    TestEqual(TEXT("Volume banks stay clipped to their physical shoreline"), Water->Water.TriangleCount(), Clipped->Water.TriangleCount());
    return true;
}
#endif
