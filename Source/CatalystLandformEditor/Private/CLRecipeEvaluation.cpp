#include "CLRecipeEvaluation.h"
#include "CLWatershedDebug.h"
#include "Model/CLCaves.h"
#include "Model/CLSurfaceRange.h"
#include "Containers/Ticker.h"
#include "Model/CLSphericalPatches.h"
#include "UObject/UObjectGlobals.h"
double CLMeasureGroundArea(const FCLCompiledPlanetRecipe& Plan,const FCLCompileProgress* Control)
{
    constexpr int32 N=64,Row=N+1;TArray<FVector> D;D.Reserve(6*Row*Row);
    for(int32 F=0;F<6;++F)for(int32 Y=0;Y<=N;++Y)for(int32 X=0;X<=N;++X)
        D.Add(FCLSphericalPatches::Direction(F,FVector2D(2.*X/N-1,2.*Y/N-1)));
    TArray<FVector> P;P.SetNum(D.Num());
    for(int32 Start=0;Start<D.Num();Start+=512)
    {
        if(Control&&Control->Cancelled.load())return 0;
        const int32 Count=FMath::Min(512,D.Num()-Start);TArray<double> H;Plan.SampleHeightsMeters(MakeArrayView(D.GetData()+Start,Count),H);
        for(int32 I=0;I<Count;++I)P[Start+I]=D[Start+I]*FMath::Max(0.,Plan.RadiusMeters+H[I]);
    }
    double Area=0;
    auto Triangle=[&](int32 A,int32 B,int32 C)
    {
        const double Flat=FVector::CrossProduct(D[B]-D[A],D[C]-D[A]).Length()*.5;
        const double Solid=2*FMath::Atan2(FMath::Abs(FVector::DotProduct(D[A],FVector::CrossProduct(D[B],D[C]))),1+FVector::DotProduct(D[A],D[B])+FVector::DotProduct(D[B],D[C])+FVector::DotProduct(D[C],D[A]));
        Area+=FVector::CrossProduct(P[B]-P[A],P[C]-P[A]).Length()*.5*Solid/Flat;
    };
    for(int32 F=0;F<6;++F)for(int32 Y=0;Y<N;++Y)for(int32 X=0;X<N;++X)
    {const int32 A=F*Row*Row+Y*Row+X;Triangle(A,A+Row,A+1);Triangle(A+1,A+Row,A+Row+1);}
    return Area;
}
namespace
{
struct FLiveEvaluation{UE::Tasks::TTask<TSharedPtr<FCLRecipeEvaluationResult>> Task;TSharedRef<FCLCompileProgress> Control;};
TArray<FLiveEvaluation> LiveEvaluations;
FTSTicker::FDelegateHandle RetirementTicker;
FDelegateHandle ModifiedHandle,ChangedHandle;uint64 NativeInputEpoch=0;
void InvalidateNativeInputs(UObject* Object){if(Object&&!Object->IsA<UCLPlanetRecipeAsset>())++NativeInputEpoch;}
void RetireCompleted(){check(IsInGameThread());LiveEvaluations.RemoveAll([](const auto& R){return R.Task.IsCompleted();});}

void Measure(FCLRecipeEvaluationResult& R,const TSharedRef<FCLCompileProgress>& Control)
{
    R.GroundAreaSquareMeters=CLMeasureGroundArea(*R.Plan,&Control.Get());
    const auto P=R.Plan;R.ElevationReadout=TEXT("Enable distribution to measure area fractions");
    if(P->SurfaceRange&&R.Recipe.SchemaVersion>=21)
    {
        TArray<FVector> D;for(int32 I=0;I<8192;++I){const double Z=1-2*(I+.5)/8192,A=(I+.719)*2.399963229728653;D.Add(FVector(FMath::Cos(A)*FMath::Sqrt(1-Z*Z),FMath::Sin(A)*FMath::Sqrt(1-Z*Z),Z));}
        TArray<double> H;P->SampleHeightsMeters(D,H);const auto& Range=*P->SurfaceRange;for(auto& V:H)V=FMath::Clamp((V-Range.TargetMin)/(Range.TargetMax-Range.TargetMin),0.,1.);H.Sort();
        const auto S=R.Recipe.ElevationDistribution;int32 Low=0,High=0;for(double V:H){Low+=V<=S.EndBandHeightPercent/100;High+=V>=1-S.EndBandHeightPercent/100;}
        R.Elevation.Add({0,0});for(int32 I=0;I<=128;++I){const int32 K=FMath::Min(H.Num()-1,I*(H.Num()-1)/128);R.Elevation.Add({H[K],double(K+1)/H.Num()});}R.Elevation.Add({1,1});
        R.ElevationReadout=FString::Printf(TEXT("Measured area · low %.1f%% · high %.1f%% · median %.0f%% height"),100.*Low/H.Num(),100.*High/H.Num(),100*H[H.Num()/2]);
    }
    if(Control->Cancelled.load())return;
    R.Beds=P->Rock?P->Rock->ThicknessStatistics():FCLRockBedStatistics();R.TargetBeds.Init(0,FCLRockBedStatistics::BinCount);
    if(R.Beds.Count){const auto S=R.Recipe.Rock.BedDistribution;const auto C=S.QuantileCurve();for(int32 I=0;I<8192;++I){const double T=C.Eval((I+.5f)/8192);const int32 B=FMath::Clamp(int32((T-S.MinimumMeters)/(S.MaximumMeters-S.MinimumMeters)*FCLRockBedStatistics::BinCount),0,FCLRockBedStatistics::BinCount-1);R.TargetBeds[B]+=1./8192;}}
}
}
TSharedPtr<const FCLPreparedPlanetCompile> FCLRecipeEvaluation::Prepare(const FCLPlanetRecipe& R,FString& E,const FBox2D* Region,FGuid SoloPreviewLandform)
{
    const double Start=FPlatformTime::Seconds();const uint64 Epoch=NativeInputEpoch;auto P=FCLPlanetCompiler::PrepareBackground(R,E,Region,INDEX_NONE,NativeEpoch==Epoch?NativeCache.Get():nullptr,SoloPreviewLandform);if(P){NativeCache=P;NativeEpoch=Epoch;}LastPreparationMs=(FPlatformTime::Seconds()-Start)*1000;MaximumPreparationMs=FMath::Max(MaximumPreparationMs,LastPreparationMs);return P;
}
uint64 FCLRecipeEvaluation::Request(FCLPlanetRecipe R,TSharedPtr<const FCLPreparedPlanetCompile> P,bool SurfaceFirst)
{
    check(IsInGameThread());++Serial;if(Progress)Progress->Cancelled=true;
    if(WaitingSurface){WaitingSurface.Reset();Active.Reset();Progress.Reset();}
    const bool StageSurface=SurfaceFirst&&R.Caves.bEnabled;
    Pending=FRequest{Serial,MoveTemp(R),MoveTemp(P),StageSurface};return Serial;
}
void FCLRecipeEvaluation::Cancel(){++Serial;Pending.Reset();if(Progress)Progress->Cancelled=true;if(WaitingSurface){WaitingSurface.Reset();Active.Reset();Progress.Reset();}}
void FCLRecipeEvaluation::ResumeAfterSurface(uint64 PublishedSerial)
{
    check(IsInGameThread());if(PublishedSerial!=Serial||!WaitingSurface)return;
    auto Surface=MoveTemp(WaitingSurface);Launch(MoveTemp(Surface));
}
TSharedPtr<FCLRecipeEvaluationResult> FCLRecipeEvaluation::Pump()
{
    check(IsInGameThread());RetireCompleted();TSharedPtr<FCLRecipeEvaluationResult> Result;
    if(Active.IsSet()&&!WaitingSurface&&Task.IsValid()&&Task.IsCompleted())
    {
        auto Done=Task.GetResult();Task={};
        if(Done->Serial==Serial)
        {
            Result=Done;
            if(Done->SurfaceOnly&&Done->Plan)WaitingSurface=Done;
        }
        else ++Discarded;
        if(!WaitingSurface){Active.Reset();Progress.Reset();}
    }
    if(!Active.IsSet()&&Pending.IsSet())
    {
        Active=MoveTemp(Pending);Pending.Reset();Progress=MakeShared<FCLCompileProgress>();Launch();
    }
    return Result;
}
void FCLRecipeEvaluation::Launch(TSharedPtr<FCLRecipeEvaluationResult> Surface)
{
        const auto Input=Active.GetValue();const auto Control=Progress.ToSharedRef();++Started;
        Task=UE::Tasks::Launch(UE_SOURCE_LOCATION,[Input,Control,Surface]()->TSharedPtr<FCLRecipeEvaluationResult>
        {
            const double Start=FPlatformTime::Seconds();auto R=MakeShared<FCLRecipeEvaluationResult>();R->Serial=Input.Serial;R->Recipe=Input.Recipe;R->WorkerThread=!IsInGameThread();
            R->SurfaceOnly=Input.SurfaceFirst&&!Surface;
            if(Input.Prepared)R->Plan=Surface?
                FCLPlanetCompiler::CompleteCavesBackground(*Input.Prepared,*Surface->Plan,Control,R->Error):
                FCLPlanetCompiler::CompleteBackground(*Input.Prepared,Control,R->Error,R->SurfaceOnly);
            else R->Error=TEXT("Native input preparation failed");
            if(R->Plan&&!R->Plan->BaseVolume&&!R->SurfaceOnly&&!Control->Cancelled.load())Measure(*R,Control);
            if(R->Plan&&!R->SurfaceOnly&&R->Plan->Watershed&&!Control->Cancelled.load())
            {Control->Stage=ECLCompileStage::Presentation;Control->Work=0;R->WatershedDebug=FCLWatershedPresentationGeometry::Build(*R->Plan,&Control.Get());}
            R->Seconds=FPlatformTime::Seconds()-Start;return R;
        },UE::Tasks::ETaskPriority::BackgroundNormal);
        LiveEvaluations.Add({Task,Control});
}

void FCLRecipeEvaluation::Startup()
{
    ModifiedHandle=FCoreUObjectDelegates::OnObjectModified.AddStatic(&InvalidateNativeInputs);
    ChangedHandle=FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([](UObject* O,FPropertyChangedEvent&){InvalidateNativeInputs(O);});
    RetirementTicker=FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float){RetireCompleted();return true;}),.25f);
}
void FCLRecipeEvaluation::Shutdown()
{
    FCoreUObjectDelegates::OnObjectModified.Remove(ModifiedHandle);FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(ChangedHandle);
    FTSTicker::GetCoreTicker().RemoveTicker(RetirementTicker);RetirementTicker.Reset();
    check(IsInGameThread());for(const auto& R:LiveEvaluations)R.Control->Cancelled=true;
    for(const auto& R:LiveEvaluations)R.Task.Wait();LiveEvaluations.Reset();
}
#if WITH_DEV_AUTOMATION_TESTS
int32 FCLRecipeEvaluation::OutstandingTasks(){return LiveEvaluations.Num();}
#endif

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Interfaces/IPluginManager.h"
#include "UObject/StrongObjectPtr.h"
#include "Stamps/CLStampLibrary.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLNativeInputReuseTest,"Catalyst.Landform.Background.NativeInputInvalidation",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLNativeInputReuseTest::RunTest(const FString&)
{
    FString J,Error;FFileHelper::LoadFileToString(J,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/GeneratedRegions.json")));
    TStrongObjectPtr<UCLPlanetRecipeAsset> Asset(NewObject<UCLPlanetRecipeAsset>());if(!Asset->ImportRecipeJson(J,Error)){AddError(Error);return false;}
    FCLRecipeEvaluation Evaluation;const auto First=Evaluation.Prepare(Asset->Recipe,Error);if(!First){AddError(Error);return false;}const double InitialMs=Evaluation.LastPreparationMs;
    const auto Reused=Evaluation.Prepare(Asset->Recipe,Error);if(!Reused){AddError(Error);return false;}const double ReusedMs=Evaluation.LastPreparationMs;
    TestTrue(TEXT("Unchanged native inputs are reused"),FCLCompileProgress::ReusedNativeInputs(*Reused)>0);
    Asset->PostEditChange();const auto OwnEdit=Evaluation.Prepare(Asset->Recipe,Error);if(!OwnEdit){AddError(Error);return false;}
    TestTrue(TEXT("Recipe notification alone does not invalidate matching native inputs"),FCLCompileProgress::ReusedNativeInputs(*OwnEdit)>0);
    // Broad invalidation covers native libraries/heightmaps/materials even when
    // their path/revision stays unchanged; the host assets need no mutation.
    TStrongObjectPtr<UCLStampLibraryAsset> Source(NewObject<UCLStampLibraryAsset>());Source->Modify();const auto Invalidated=Evaluation.Prepare(Asset->Recipe,Error);if(!Invalidated){AddError(Error);return false;}
    TestEqual(TEXT("An external object modification invalidates native input reuse"),FCLCompileProgress::ReusedNativeInputs(*Invalidated),0);
    auto Changed=Asset->Recipe;++Changed.Seed;const auto Upstream=Evaluation.Prepare(Changed,Error);if(!Upstream){AddError(Error);return false;}
    TestEqual(TEXT("Changed upstream recipe inputs cannot reuse old native fields"),FCLCompileProgress::ReusedNativeInputs(*Upstream),0);
    const FString Dir=FPaths::ProjectSavedDir()/TEXT("Verification/background");IFileManager::Get().MakeDirectory(*Dir,true);FFileHelper::SaveStringToFile(FString::Printf(TEXT("{\"initialMs\":%.6f,\"reusedMs\":%.6f,\"reusedInputs\":%d,\"invalidatedInputs\":%d,\"upstreamChangedInputs\":%d}\n"),InitialMs,ReusedMs,FCLCompileProgress::ReusedNativeInputs(*Reused),FCLCompileProgress::ReusedNativeInputs(*Invalidated),FCLCompileProgress::ReusedNativeInputs(*Upstream)),*(Dir/TEXT("native-input-cache.json")));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLSurfaceCheckpointTest,"Catalyst.Landform.Background.SurfaceCheckpoint",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLSurfaceCheckpointTest::RunTest(const FString&)
{
    auto* Review=LoadObject<UCLPlanetRecipeAsset>(nullptr,TEXT("/Game/LandformDesigner/Provinces/DA_ContinentalRiftFamilyReview"));
    if(!TestNotNull(TEXT("Current authored review exists"),Review))return false;
    auto Recipe=Review->Recipe;FString Error;FCLRecipeEvaluation E;auto Input=E.Prepare(Recipe,Error);if(!Input){AddError(Error);return false;}
    auto Wait=[&](){TSharedPtr<FCLRecipeEvaluationResult> R;const double Start=FPlatformTime::Seconds();while(!R&&E.IsBusy()&&FPlatformTime::Seconds()-Start<60){R=E.Pump();FPlatformProcess::SleepNoStats(.001f);}return R;};
    const auto Serial=E.Request(Recipe,Input,true);auto Surface=Wait();if(!Surface||!Surface->Plan){AddError(Surface?Surface->Error:TEXT("Surface checkpoint timed out"));return false;}
    TestTrue(TEXT("Checkpoint returns before caves and diagnostic work"),Surface->SurfaceOnly&&!Surface->Plan->Caves&&!Surface->WatershedDebug&&Surface->Elevation.IsEmpty());
    TestTrue(TEXT("Checkpoint retains the enabled authored cave settings"),Surface->Plan->SourceRecipe&&FCLPlanetRecipe::StaticStruct()->CompareScriptStruct(&Recipe,Surface->Plan->SourceRecipe.Get(),0));
    const auto Started=E.Started;for(int32 I=0;I<10;++I)E.Pump();TestEqual(TEXT("Caves wait for native surface acknowledgment"),E.Started,Started);
    E.ResumeAfterSurface(Serial-1);TestTrue(TEXT("Stale acknowledgment cannot start caves"),E.AwaitingSurface());
    E.ResumeAfterSurface(Serial);auto Full=Wait();if(!Full||!Full->Plan){AddError(Full?Full->Error:TEXT("Cave continuation timed out"));return false;}
    auto Normal=FCLPlanetCompiler::CompleteBackground(*Input,MakeShared<FCLCompileProgress>(),Error);if(!Normal){AddError(Error);return false;}
    TestTrue(TEXT("Cave continuation retains enabled caves"),Full->Plan->Caves&&Full->Plan->Caves->Spatial&&Full->Plan->Caves->Networks>0);
    TestEqual(TEXT("Staged and ordinary compiler have identical networks"),Full->Plan->Caves->Networks,Normal->Caves->Networks);
    TestEqual(TEXT("Staged and ordinary compiler have identical segments"),Full->Plan->Caves->Segments.Num(),Normal->Caves->Segments.Num());
    for(int32 I=0;I<Normal->Caves->Segments.Num();++I){const auto& A=Normal->Caves->Segments[I];const auto& B=Full->Plan->Caves->Segments[I];TestTrue(TEXT("Staging preserves deterministic cave placement"),A.A==B.A&&A.B==B.B&&A.Radius==B.Radius&&A.Network==B.Network);}
    for(const auto& Node:Normal->Caves->Nodes)for(const FVector Offset:{FVector::ZeroVector,FVector(25,0,0),FVector(-25,0,0),FVector(0,25,0),FVector(0,-25,0),FVector(0,0,15),FVector(0,0,-15)})
    {const FVector P=Node.Position+Offset;TestEqual(TEXT("Staging preserves the actual cave cutter field"),Full->Plan->Caves->Cutters->Compose(P,0),Normal->Caves->Cutters->Compose(P,0));}
    for(int32 I=0;I<256;++I){const double Z=1-2*(I+.5)/256,Angle=I*2.399963229728653;const FVector D(FMath::Cos(Angle)*FMath::Sqrt(1-Z*Z),FMath::Sin(Angle)*FMath::Sqrt(1-Z*Z),Z);TestEqual(TEXT("Surface heights are unchanged by staging"),Surface->Plan->SampleHeightMeters(D),Normal->SampleHeightMeters(D));TestEqual(TEXT("Continuation reuses exactly the published surface"),Full->Plan->SampleHeightMeters(D),Surface->Plan->SampleHeightMeters(D));}
    const auto CancelSerial=E.Request(Recipe,Input,true);Surface=Wait();if(!Surface){AddError(TEXT("Second checkpoint timed out"));return false;}E.Cancel();E.ResumeAfterSurface(CancelSerial);TestFalse(TEXT("Cancel while waiting releases the checkpoint"),E.IsBusy());
    E.Request(Recipe,Input,true);Surface=Wait();if(!Surface){AddError(TEXT("Third checkpoint timed out"));return false;}
    auto LatestRecipe=Recipe;++LatestRecipe.Caves.Seed;auto LatestInput=E.Prepare(LatestRecipe,Error);if(!LatestInput){AddError(Error);return false;}
    E.Request(LatestRecipe,LatestInput,true);Surface=Wait();if(!Surface){AddError(TEXT("Replacement checkpoint timed out"));return false;}
    TestEqual(TEXT("Replacement fences the previous checkpoint"),Surface->Recipe.Caves.Seed,LatestRecipe.Caves.Seed);
    E.ResumeAfterSurface(Surface->Serial);E.Cancel();Wait();TestFalse(TEXT("Cancel in cave job drains without publication"),E.IsBusy());return !HasAnyErrors();
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGroundAreaRotationTest,"Catalyst.Landform.PlanetBuilder.GroundAreaAndRotation",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGroundAreaRotationTest::RunTest(const FString&)
{
    auto R=FCLPlanetCompiler::BasePlanet();R.RadiusMeters=1000;R.BaseSurfaceNormalized=.5;R.Rock.bEnabled=false;R.Continents.bEnabled=false;R.Tectonics.bEnabled=false;R.RegionGeneration=FCLRegionGenerationSettings();R.Watershed.bEnabled=false;R.ElevationDistribution.bEnabled=false;R.NoiseLayers.Reset();R.BaseStructure.Reset();R.TerrainRegions.Reset();
    FString Error;auto P=FCLPlanetCompiler::Compile(R,Error);if(!TestTrue(TEXT("Ground measurement fixture compiles"),P.IsValid())){AddError(Error);return false;}
    const double Area=CLMeasureGroundArea(*P);TestTrue(TEXT("Surface area uses composed ground, not sky"),FMath::IsNearlyEqual(Area,4*UE_DOUBLE_PI*500*500,1.e-4));
    auto Relief=R;FCLNoiseLayer N;N.Name=TEXT("Ground relief");N.Minimum.OffsetMeters=-460;N.Maximum.OffsetMeters=-420;N.WavelengthMeters=200;Relief.NoiseLayers.Add(N);P=FCLPlanetCompiler::Compile(Relief,Error);
    if(TestTrue(TEXT("Relief compiles"),P.IsValid()))TestTrue(TEXT("Actual sampled relief changes the measured area"),CLMeasureGroundArea(*P)>Area*1.1);
    R.SetRotationSpeedDegreesPerSecond(.01);TestEqual(TEXT("Speed sets one-turn time"),R.RotationPeriodSeconds,36000.);R.RotationPeriodSeconds=7200;TestEqual(TEXT("Time updates displayed speed"),R.RotationSpeedDegreesPerSecond(),.05);
    auto* A=NewObject<UCLPlanetRecipeAsset>();A->Recipe=R;FString Json;A->ExportJsonString(Json,Error);auto* C=NewObject<UCLPlanetRecipeAsset>();TestTrue(TEXT("Rotation survives JSON import/export"),C->ImportRecipeJson(Json,Error)&&C->Recipe.RotationPeriodSeconds==7200);
    R.RotationPeriodSeconds=0;TestFalse(TEXT("Invalid rotation is rejected"),FCLPlanetCompiler::Compile(R,Error).IsValid());return true;
}
#endif
