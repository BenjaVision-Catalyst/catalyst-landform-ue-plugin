#include "Model/CLPlanetRecipe.h"
#include "Scene/CLScene.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "Async/ParallelFor.h"
#include "Serialization/JsonSerializer.h"

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLFirstPlanetAccessTest,"Catalyst.Landform.Rock.FirstPlanetAccess",
    EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLFirstPlanetAccessTest::RunTest(const FString&)
{
    FString Path,Error;
    if(!FParse::Value(FCommandLine::Get(),TEXT("CLRockTestPlanet="),Path))
    {
        AddInfo(TEXT("Supply -CLRockTestPlanet to survey a saved FirstPlanet recipe"));
        return true;
    }
    auto* Asset=LoadObject<UCLPlanetRecipeAsset>(nullptr,*Path);
    if(!TestNotNull(TEXT("FirstPlanet"),Asset))return false;
    const auto& Recipe=Asset->Recipe;
    for(FName Reserved:{FName("Scheelite"),FName("Rutile"),FName("Bastnaesite")})
        TestFalse(TEXT("Offworld unit"),Recipe.Rock.Units.ContainsByPredicate([&](const auto& U){return U.Name==Reserved;}));
    FString Data;
    TArray<TSharedPtr<FJsonValue>> Rows;
    if(!FFileHelper::LoadFileToString(Data,*(FPaths::ProjectConfigDir()/TEXT("Materials.json")))||
       !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Data),Rows)||Rows.IsEmpty())
    {
        AddError(TEXT("Missing project material catalogue"));
        return false;
    }
    if(!TestEqual(TEXT("Mineable units"),Recipe.Rock.Units.Num(),Rows.Num()))return false;
    for(const auto& Row:Rows)
    {
        FGuid Id;
        const auto Fields=Row->AsObject();
        if(!Fields||!FGuid::Parse(Fields->GetStringField(TEXT("Id")),Id))return false;
        const FName Name(*Fields->GetStringField(TEXT("Name")));
        TestTrue(*FString::Printf(TEXT("Saved unit %s"),*Name.ToString()),
            Recipe.Rock.Units.ContainsByPredicate([&](const auto& U){return U.Name==Name&&U.Id==Id;}));
    }
    for(const auto& Unit:Recipe.Rock.Units)
    {
        const auto* Rule=Recipe.Rock.Occurrences.FindByPredicate([&](const auto& R){return R.Material==Unit.Name;});
        if(Unit.Name==TEXT("Sand"))TestTrue(TEXT("Sand sheets"),Rule&&Rule->Setting==ECLRockSetting::SandSheet);
        if(Unit.Name==TEXT("Gravel"))TestTrue(TEXT("Gravel beds"),Rule&&Rule->Setting==ECLRockSetting::GravelBed);
    }
    for(FName Required:{FName("Sand"),FName("Gravel"),FName("QuartzSand")})
        TestTrue(TEXT("Loose resource in saved planet"),Recipe.Rock.Units.ContainsByPredicate([&](const auto& U){return U.Name==Required;}));
    const auto Plan=FCLPlanetCompiler::Compile(Recipe,Error);
    auto Scene=Plan?FCLScene::FromPlanet(Plan,Error):nullptr;
    if(!Scene||!Plan->Rock){AddError(Error);return false;}
    const auto* Ocean=Plan->Guides.FindByPredicate([](const auto& G){return G.Name==TEXT("OceanHeight");});
    if(!TestNotNull(TEXT("Ocean guide"),Ocean))return false;
    const double Sea=Plan->RadiusMeters+Ocean->HeightMeters;
    // Authored shore direction is a measurement origin only.
    const FVector Shore(-.11956768647582178,.1707603531112109,.9780309147241483);
    const FVector East=FVector::CrossProduct(FVector::UpVector,Shore).GetSafeNormal();
    const FVector North=FVector::CrossProduct(Shore,East);
    TMap<FName,FVector> First;
    TSet<FName> Separate;
    FString Report=TEXT("i,x,y,z,elevation,d025,d075,d225,d275,d525,d575,d925,d975\n");
    constexpr int32 Side=321,Global=131072;
    constexpr double Depths[]={.25,.75,2.25,2.75,5.25,5.75,9.25,9.75};
    struct FBatch
    {
        FString Rows,Failure;
        TArray<TPair<FName,FVector>> Hits;
    };
    TArray<FBatch> Batches;
    Batches.SetNum(FMath::DivideAndRoundUp(Side*Side+Global,512));
    ParallelFor(Batches.Num(),[&](int32 Index)
    {
        const int32 Start=Index*512;
        auto& Batch=Batches[Index];
        TArray<FVector> Rays;
        for(int32 I=Start;I<FMath::Min(Start+512,Side*Side+Global);++I)
        {
            if(I<Side*Side)
            {
                const FVector Offset=(East*(I%Side-Side/2)+North*(I/Side-Side/2))*5.;
                const double Arc=Offset.Length()/(Sea+80.);
                Rays.Add(Shore*FMath::Cos(Arc)+Offset.GetSafeNormal()*FMath::Sin(Arc));
            }
            else
            {
                const int32 J=I-Side*Side;
                const double Z=1.-2.*(J+.5)/Global,A=J*2.399963229728653,R=FMath::Sqrt(1.-Z*Z);
                Rays.Add(FVector(R*FMath::Cos(A),R*FMath::Sin(A),Z));
            }
        }
        TArray<double> Heights;
        Plan->SampleExteriorHeightsMeters(Rays,Heights);
        TArray<FVector> Points;
        for(int32 I=0;I<Rays.Num();++I)
            if(Heights[I]>Ocean->HeightMeters)
                for(double D:Depths)Points.Add(Rays[I]*(Plan->RadiusMeters+Heights[I]-D));
        TArray<FCLSceneShapeSample> Shape;
        TArray<FCLMaterialSample> Samples;
        if(!Points.IsEmpty()&&(!Scene->SampleShape({Points},Shape,Batch.Failure)||
           !Scene->SampleMaterials({Points},Samples,Batch.Failure)))
        {
            if(Batch.Failure.IsEmpty())Batch.Failure=TEXT("Rock survey query failed");
            return;
        }
        int32 K=0;
        for(int32 I=0;I<Rays.Num();++I)
        {
            const FVector P=Rays[I]*(Plan->RadiusMeters+Heights[I]);
            Batch.Rows+=FString::Printf(TEXT("%d,%.4f,%.4f,%.4f,%.4f"),Start+I,P.X,P.Y,P.Z,Heights[I]-Ocean->HeightMeters);
            FName Previous;
            for(int32 J=0;J<UE_ARRAY_COUNT(Depths);++J)
            {
                const double D=Depths[J];
                FName Name;
                if(Heights[I]>Ocean->HeightMeters)
                {
                    const auto& M=Samples[K].Material;
                    if(Shape[K].State==ECLSceneSampleState::Known&&Shape[K].FieldMeters<0&&
                       M.bValid&&M.Origin==ECLMaterialOrigin::Rock&&Heights[I]-Ocean->HeightMeters>D)Name=M.Name;
                    ++K;
                }
                Batch.Rows+=TEXT(",");
                if(!Name.IsNone())Batch.Rows+=Name.ToString();
                if(J%2&&!Name.IsNone()&&Name==Previous)Batch.Hits.Emplace(Name,P);
                Previous=Name;
            }
            Batch.Rows+=TEXT("\n");
        }
    });
    for(const auto& Batch:Batches)
    {
        if(!Batch.Failure.IsEmpty()){AddError(Batch.Failure);return false;}
        Report+=Batch.Rows;
        for(const auto& Hit:Batch.Hits)
        {
            if(!First.Contains(Hit.Key))First.Add(Hit.Key,Hit.Value);
            if(FVector::Distance(First[Hit.Key],Hit.Value)>100.)Separate.Add(Hit.Key);
        }
    }
    for(const auto& U:Recipe.Rock.Units)
        TestTrue(*FString::Printf(TEXT("Two dry solid faces >100 m apart for %s"),*U.Name.ToString()),Separate.Contains(U.Name));
    return FFileHelper::SaveStringToFile(Report,*(FPaths::ProjectSavedDir()/TEXT("FirstPlanetRock.csv")),FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}
#endif
