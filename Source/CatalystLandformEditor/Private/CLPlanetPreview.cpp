#include "CLPlanetPreview.h"
#include "Model/CLTerrainType.h"
#include "PlanetBuilder/CLPlanetBuilderExtensions.h"
#include "CLWatershedDebug.h"
#include "Scene/CLScene.h"
#include "Misc/ScopeExit.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "CLPreviewMesh.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "Math/Float16.h"
#include "CLSurfacePreview.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "ShaderCompiler.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#endif


#include "Model/CLSphericalPatches.h"
#include "PreviewScene.h"
#include "CLNativePreview.h"
#include "EditorViewportClient.h"
#include "Editor.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/TextRenderComponent.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Surface/VoxelSurfaceTypeAsset.h"
#include "Engine/TextureCube.h"
#include "Async/Async.h"
#include "InputKeyEventArgs.h"
#include "CLPlanetNavigation.h"
#include "SceneManagement.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "UObject/StrongObjectPtr.h"
#include "UnrealWidget.h"
#include "EdMode.h"
#include "EditorModeRegistry.h"
#include "AssetEditorModeManager.h"
#include "SceneView.h"
#include "CanvasItem.h"
#include "CanvasTypes.h"
#include "Engine/Engine.h"
#include "DynamicMeshBuilder.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionEyeAdaptationInverse.h"

#if WITH_DEV_AUTOMATION_TESTS
FCLGlobeBuffers FCLGlobeBuffers::Build(const FCLCompiledPlanetRecipe& Plan,int32 Resolution,const TAtomic<bool>* Stop)
{
    auto Aborted=[] {FCLGlobeBuffers Result;Result.bCancelled=true;return Result;};
    if(Stop&&Stop->Load())return Aborted();
    FCLGlobeBuffers B;B.Surfaces=Plan.Surfaces;const int32 N=FMath::Clamp(Resolution,8,PreviewResolution),Row=N+1,Count=6*Row*Row;
    B.Vertices.Reserve(Count);B.Normals.Reserve(Count);B.SourceDirections.Reserve(Count);
    B.UV.Reserve(Count);B.Colors.Reserve(Count);B.Tangents.Reserve(Count);B.Triangles.Reserve(6*N*N*6);
    const int32 Batch=Plan.Surfaces?512:SampleVertexBatch;
    TArray<FVector> Samples;Samples.Reserve(Batch*5);
    auto Emit=[&]
    {
        if(Stop&&Stop->Load())return false;
        if(Samples.IsEmpty())return true;
        TArray<double> H;Plan.SampleHeightsMeters(Samples,H);
        auto Point=[&](int32 I){return Samples[I]*((Plan.RadiusMeters+H[I])/Plan.RadiusMeters*100000);};
        for(int32 K=0;K<Samples.Num();K+=5)
        {
            B.Vertices.Add(Point(K));FVector Normal=CLSurfaceNormal(Samples,H,Plan.RadiusMeters,K);
            if(FVector::DotProduct(Normal,Samples[K])<0)Normal*=-1;B.Normals.Add(Normal);
            const double Slope=FVector::DotProduct(Normal,Samples[K]);B.Colors.Add(FMath::Lerp(FLinearColor(.38,.36,.32),FLinearColor(.34,.43,.28),FMath::Clamp((Slope-.6)/.4,0.,1.)));
            if(Plan.Surfaces)
            {
                const double Degrees=FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(Slope,0.,1.)));const auto W=Plan.SurfaceWeightsAt(Samples[K],H[K],Degrees);
                const FVector Source=Samples[K]*(Plan.RadiusMeters+H[K])*100;B.Colors.Last()=CLPackSurfaceWeights(W);
                B.UV.Add(FVector2D(Source.X,Source.Y));B.UV1.Add(FVector2D(Source.Z,1));B.UV2.Add(FVector2D(W.Values[4],W.Values[5]));B.UV3.Add(FVector2D(W.Values[6],W.Values[7]));
            }
            else B.UV.Add(FVector2D::ZeroVector);B.Tangents.Add(FProcMeshTangent(FVector::VectorPlaneProject(FVector::XAxisVector,Normal).GetSafeNormal(),false));
        }
        Samples.Reset();
        return true;
    };
    for(int32 Face=0;Face<6;++Face)for(int32 Y=0;Y<=N;++Y)for(int32 X=0;X<=N;++X)
    {
        const FVector D=FCLSphericalPatches::Direction(Face,FVector2D(2.*X/N-1,2.*Y/N-1));B.SourceDirections.Add(D);
        CLSurfaceProbe(D,Samples);
        if(Samples.Num()==Batch*5&&!Emit())return Aborted();
    }
    if(!Emit())return Aborted();
    B.DisplayRadius=(Plan.RadiusMeters+Plan.MaximumHeightMeters)/Plan.RadiusMeters*100000;
    for(int32 Face=0;Face<6;++Face)for(int32 Y=0;Y<N;++Y)for(int32 X=0;X<N;++X)
    {
        if(X==0&&Stop&&Stop->Load())return Aborted();
        const int32 A=Face*Row*Row+Y*Row+X;B.Triangles.Append({A,A+Row,A+1,A+1,A+Row,A+Row+1});
    }
    if(Plan.GeneratedRegions)
    {
        B.RegionBoundaries=Plan.GeneratedRegions->Boundaries;TArray<FVector> D;
        for(const auto& Edge:B.RegionBoundaries)D.Append({Edge.A,Edge.B});for(const auto& Cell:Plan.GeneratedRegions->Cells)D.Add(Cell.Centre);
        TArray<FVector> Positions;Positions.SetNumUninitialized(D.Num());
        for(int32 Start=0;Start<D.Num();Start+=SampleVertexBatch)
        {if(Stop&&Stop->Load())return Aborted();const int32 Size=FMath::Min(SampleVertexBatch,D.Num()-Start);TArray<double> H;Plan.SampleHeightsMeters(MakeArrayView(D.GetData()+Start,Size),H);for(int32 I=0;I<Size;++I)Positions[Start+I]=D[Start+I]*((Plan.RadiusMeters+H[I])/Plan.RadiusMeters*100000+100);}
        for(int32 I=0;I<B.RegionBoundaries.Num();++I){B.RegionBoundaries[I].A=Positions[2*I];B.RegionBoundaries[I].B=Positions[2*I+1];}
        for(int32 I=2*B.RegionBoundaries.Num();I<Positions.Num();++I)B.RegionCentres.Add(Positions[I]);
    }
    return B;
}
#endif

namespace
{
const FEditorModeID GlobePlacementModeId(TEXT("CLGlobeSurfacePlacement"));
// A private preview mode filters Unreal's own widget to the degrees of freedom
// supported by a surface-bound placement. No level actors or global mode changes.
class FCLGlobeSurfaceMode : public FEdMode
{
public:
    virtual bool UsesTransformWidget() const override { return true; }
    virtual bool UsesTransformWidget(UE::Widget::EWidgetMode) const override { return true; }
    virtual bool ShouldDrawWidget() const override { return true; }
    virtual EAxisList::Type GetWidgetAxisToDraw(UE::Widget::EWidgetMode M) const override
    { return M==UE::Widget::WM_Rotate?EAxisList::Z:EAxisList::XY; }
};
}
void CLRegisterGlobePlacementMode(){FEditorModeRegistry::Get().RegisterMode<FCLGlobeSurfaceMode>(GlobePlacementModeId);}
void CLUnregisterGlobePlacementMode(){FEditorModeRegistry::Get().UnregisterMode(GlobePlacementModeId);}
class FCLGlobeScene : public FPreviewScene
{
    UDirectionalLightComponent* Fill=nullptr;
    UDirectionalLightComponent* Rim=nullptr;
public:
    FCLGlobeScene():FPreviewScene(ConstructionValues())
    {
        SetSkyCubemap(LoadObject<UTextureCube>(nullptr,TEXT("/Engine/MapTemplates/Sky/SunsetAmbientCubemap.SunsetAmbientCubemap")));SetSkyBrightness(.25);
        DirectionalLight->SetMobility(EComponentMobility::Movable);DirectionalLight->SetForwardShadingPriority(1);DirectionalLight->SetIntensity(2.2);DirectionalLight->SetLightSourceAngle(4);
        auto AddLight=[&](float Intensity,FLinearColor Color){auto* L=NewObject<UDirectionalLightComponent>(GetTransientPackage());L->SetMobility(EComponentMobility::Movable);L->SetIntensity(Intensity);L->SetLightColor(Color);L->SetCastShadows(false);AddComponent(L,FTransform::Identity);return L;};
        Fill=AddLight(.7,FLinearColor(.65,.8,1));Rim=AddLight(1.1,FLinearColor(.58,.79,1));
    }
    void SetCaveInspection(bool Enabled)
    {const float K=Enabled?.025f:1.f;DirectionalLight->SetIntensity(2.2f*K);Fill->SetIntensity(.7f*K);Rim->SetIntensity(1.1f*K);SetSkyBrightness(.25f*K);}
    TOptional<FVector> SunDirection;
    void AimLights(const FRotator& Rotation)
    {
        if(SunDirection.IsSet())
        {
            const FVector Sun=SunDirection->GetSafeNormal();DirectionalLight->SetWorldRotation((-Sun).Rotation());
            DirectionalLight->SetCastShadows(true);
            DirectionalLight->SetIntensity(3.2);Fill->SetWorldRotation(Sun.Rotation());Fill->SetIntensity(1.15);
            Rim->SetIntensity(0);SetSkyBrightness(.45);return;
        }
        DirectionalLight->SetCastShadows(true);SetCaveInspection(false);
        const FRotationMatrix Axes(Rotation);const FVector Back=-Axes.GetUnitAxis(EAxis::X),Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);
        auto Aim=[](UDirectionalLightComponent* L,FVector ToSource){L->SetWorldRotation((-ToSource).Rotation());};
        Aim(DirectionalLight,Back*.8-Right*.7+Up*.7);Aim(Fill,Back*.5+Right+Up*.25);Aim(Rim,-Back*.8+Up*.9);
    }
};
// The scene guide and view ink share identical analytic line vertices/shading.
struct FCLGeographicMeshBuilder
{
    UE::Geometry::FDynamicMesh3 Mesh;
    FCLGeographicMeshBuilder(){Mesh.EnableAttributes();Mesh.Attributes()->EnablePrimaryColors();Mesh.Attributes()->SetNumUVLayers(3);}
    int32 AddVertex(const FDynamicMeshVertex& V)
    {
        const int32 Id=Mesh.AppendVertex(FVector(V.Position));auto* A=Mesh.Attributes();A->PrimaryNormals()->AppendElement(FVector3f::ZAxisVector);
        A->PrimaryColors()->AppendElement(FVector4f(V.Color.R/255.f,V.Color.G/255.f,V.Color.B/255.f,V.Color.A/255.f));
        for(int32 I=0;I<3;++I)A->GetUVLayer(I)->AppendElement(V.TextureCoordinate[I]);return Id;
    }
    void AddTriangle(int32 A,int32 B,int32 C)
    {
        const UE::Geometry::FIndex3i T(A,B,C);const int32 Id=Mesh.AppendTriangle(T);if(Id<0)return;
        auto* Attributes=Mesh.Attributes();Attributes->PrimaryNormals()->SetTriangle(Id,T);Attributes->PrimaryColors()->SetTriangle(Id,T);
        for(int32 I=0;I<3;++I)Attributes->GetUVLayer(I)->SetTriangle(Id,T);
    }
};
class FCLGlobeClient : public FEditorViewportClient
{
public:
    TStrongObjectPtr<UMaterial> LineMaterial,ForegroundLineMaterial;
    TUniquePtr<FDynamicMeshBuilder> LineMeshes[2];
    FCLGeographicMeshBuilder* GeographicSink=nullptr;
    struct FOutlinedStroke{FVector A,B;FLinearColor Color;uint8 Group;float Width,Outline;};
    TArray<FOutlinedStroke> OutlinedStrokes;
    const FSceneView* LineView=nullptr;
#if WITH_DEV_AUTOMATION_TESTS
    bool bSmoothLines=true;
#endif
    void InitializeLineMaterial()
    {
        auto* M=NewObject<UMaterial>(GetTransientPackage());LineMaterial.Reset(M);
        M->SetShadingModel(MSM_Unlit);M->BlendMode=BLEND_Translucent;M->TwoSided=true;
        // Dynamic view meshes participate in the main translucency pass.
        M->TranslucencyPass=MTP_BeforeDOF;M->bEnableResponsiveAA=true;
        auto* Color=NewObject<UMaterialExpressionVertexColor>(M);
        auto* Ink=NewObject<UMaterialExpressionEyeAdaptationInverse>(M);Ink->LightValueInput.Connect(0,Color);
        auto* UV=NewObject<UMaterialExpressionTextureCoordinate>(M);
        auto* Params=NewObject<UMaterialExpressionTextureCoordinate>(M);Params->CoordinateIndex=1;
        auto* Style=NewObject<UMaterialExpressionTextureCoordinate>(M);Style->CoordinateIndex=2;
        auto* Coverage=NewObject<UMaterialExpressionCustom>(M);Coverage->OutputType=CMOT_Float1;Coverage->Inputs.Reset();
        Coverage->Code=TEXT("float2 q=float2(UV.x-clamp(UV.x,0.0,Line.x),UV.y); return Style.y>0.5?1.0:saturate(Line.y+0.5-length(q));");
        FCustomInput A;A.InputName=TEXT("UV");A.Input.Connect(0,UV);Coverage->Inputs.Add(A);
        FCustomInput B;B.InputName=TEXT("Line");B.Input.Connect(0,Params);Coverage->Inputs.Add(B);
        FCustomInput S;S.InputName=TEXT("Style");S.Input.Connect(0,Style);Coverage->Inputs.Add(S);
        auto* Opacity=NewObject<UMaterialExpressionMultiply>(M);Opacity->A.Connect(0,Coverage);Opacity->B.Connect(4,Color);
        const TArray<UMaterialExpression*> Expressions={Color,Ink,UV,Params,Style,Coverage,Opacity};for(auto* E:Expressions)M->GetExpressionCollection().AddExpression(E);
        M->GetEditorOnlyData()->EmissiveColor.Connect(0,Ink);M->GetEditorOnlyData()->Opacity.Connect(0,Opacity);M->PostEditChange();
        auto* Foreground=DuplicateObject<UMaterial>(M,GetTransientPackage());ForegroundLineMaterial.Reset(Foreground);
        Foreground->bDisableDepthTest=true;Foreground->PostEditChange();
    }
    void DrawSmoothLine(FPrimitiveDrawInterface* PDI,FVector A,FVector B,FLinearColor Color,uint8 Group,float Width=1,float=0,bool=true,float OutlinePixels=0)
    {
#if WITH_DEV_AUTOMATION_TESTS
        if(!bSmoothLines&&!GeographicSink){PDI->DrawLine(A,B,Color,Group,Width,0,true);return;}
#endif
        const auto* Material=Group==SDPG_Foreground?ForegroundLineMaterial.Get():LineMaterial.Get();
        if(!LineView||!Material||Material->IsCompiling())return;
        if(OutlinePixels>0)
        {
            if(OutlinedStrokes.Num()<20480)OutlinedStrokes.Add({A,B,Color,Group,Width,OutlinePixels});
            return;
        }
        const auto CA=LineView->WorldToScreen(A),CB=LineView->WorldToScreen(B);if(CA.W<=0||CB.W<=0)return;
        const FVector2D Size(LineView->UnscaledViewRect.Size());const FVector2D Delta((CB.X/CB.W-CA.X/CA.W)*Size.X*.5,-(CB.Y/CB.W-CA.Y/CA.W)*Size.Y*.5);
        const double Length=Delta.Length();if(Length<1.e-5)return;const FVector2D D=Delta/Length;
        const FRotationMatrix Axes(GetViewRotation());const FVector Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);
        const FVector Along=Right*D.X-Up*D.Y,Side=-Right*D.Y-Up*D.X;
        const double PixelA=2*CA.W/(LineView->ViewMatrices.GetProjectionMatrix().M[0][0]*Size.X),PixelB=2*CB.W/(LineView->ViewMatrices.GetProjectionMatrix().M[0][0]*Size.X);
        const float Half=FMath::Clamp(Width,.5f,4.f)*FMath::Max(.5f,GetDPIScale())*.5f;const double Pad=Half+.5;
        const int32 Layer=Group==SDPG_Foreground?1:0;if(!GeographicSink&&!LineMeshes[Layer])LineMeshes[Layer]=MakeUnique<FDynamicMeshBuilder>(GetScene()->GetFeatureLevel(),3,0,false);
        const FColor Ink=Color.ToFColor(false);
        const FVector P[]={A+(-Along-Side)*PixelA*Pad,A+(-Along+Side)*PixelA*Pad,B+(Along-Side)*PixelB*Pad,B+(Along+Side)*PixelB*Pad};
        const FVector2f UV[]={FVector2f(-Pad,-Pad),FVector2f(-Pad,Pad),FVector2f(Length+Pad,-Pad),FVector2f(Length+Pad,Pad)};int32 Id[4];
        auto Append=[&](auto& Mesh)
        {
            for(int32 I=0;I<4;++I){FDynamicMeshVertex V(FVector3f(P[I]),UV[I],Ink);V.TextureCoordinate[1]=FVector2f(Length,Half);V.TextureCoordinate[2]=FVector2f::ZeroVector;Id[I]=Mesh.AddVertex(V);}
            Mesh.AddTriangle(Id[0],Id[1],Id[2]);Mesh.AddTriangle(Id[2],Id[1],Id[3]);
        };
        if(GeographicSink)Append(*GeographicSink);else Append(*LineMeshes[Layer]);
    }
    void FlushOutlinedStrokes(FPrimitiveDrawInterface* PDI)
    {
        // Paint the complete backing first, then the complete coloured network.
        // A later segment or arrow can no longer cut a black rim into an earlier core.
        for(const auto& L:OutlinedStrokes)
        {
            FLinearColor Black=FLinearColor::Black;Black.A=L.Color.A;
            DrawSmoothLine(PDI,L.A,L.B,Black,L.Group,L.Width+2*FMath::Clamp(L.Outline,0.f,1.f));
        }
        for(const auto& L:OutlinedStrokes)DrawSmoothLine(PDI,L.A,L.B,L.Color,L.Group,L.Width);
        OutlinedStrokes.Reset();
    }
    FVector WalkDirection=FVector::ZAxisVector;
    bool bPlayerLocationVisible=true;
    float PlayerMarkerDpiScale=1;
    FCLPlanetNavigation Navigation;
    FCLGlobeScene* StudioScene=nullptr;
    TSharedPtr<const FCLCompiledPlanetRecipe> Plan;
    FCLNativePreview* NativePreview=nullptr;
    TSharedPtr<const FCLCompiledPlanetRecipe> DrawnSurfacePlan;
    uint64 SurfaceDrawFrame=0;
    bool bCaveOverlay=false;
#if WITH_DEV_AUTOMATION_TESTS
    bool bReferenceFixture=false;
#endif
    mutable TOptional<FVector> LastPickPoint;
    TArray<FCLGlobePlacementTarget> Targets;
    FCLGlobeSelection Selected;
    bool bInspectRegions=false,bGlobeGrid=true;
    struct FGeographicLine{TArray<FVector> Points;bool Major=false;};
    TArray<FGeographicLine> GeographicLines;
    FVector NorthPole=FVector::ZeroVector,SouthPole=FVector::ZeroVector;
    TSharedPtr<const FCLPlanetRecipe> GridRecipe;
    void UpdateGlobeGrid()
    {
        if(!Plan||(GridRecipe&&GridRecipe==Plan->SourceRecipe))return;GridRecipe=Plan->SourceRecipe;GeographicLines.Reset();
        if (Plan->bBaseOnlyPreview) return;
        TArray<FVector> D;
        auto Point=[](double Lat,double Lon){const double P=FMath::DegreesToRadians(Lat),A=FMath::DegreesToRadians(Lon);return FVector(FMath::Cos(P)*FMath::Cos(A),FMath::Cos(P)*FMath::Sin(A),FMath::Sin(P));};
        for(int32 Lat=-60;Lat<=60;Lat+=30){auto& L=GeographicLines.AddDefaulted_GetRef();L.Major=Lat==0;for(int32 Lon=0;Lon<=360;++Lon)D.Add(Point(Lat,Lon));L.Points.SetNum(361);}
        for(int32 Lon=0;Lon<180;Lon+=30){auto& L=GeographicLines.AddDefaulted_GetRef();for(int32 I=0;I<=360;++I){const double A=FMath::DegreesToRadians(double(I)),P=FMath::DegreesToRadians(double(Lon));D.Add(FVector(FMath::Cos(A)*FMath::Cos(P),FMath::Cos(A)*FMath::Sin(P),FMath::Sin(A)));}L.Points.SetNum(361);}
        D.Add(FVector::ZAxisVector);D.Add(-FVector::ZAxisVector);TArray<double> H;Plan->SampleExteriorHeightsMeters(D,H);
        int32 I=0;auto Place=[&]{const int32 K=I++;return D[K]*((Plan->RadiusMeters+H[K])/Plan->RadiusMeters*100000+120);};
        for(auto& L:GeographicLines)for(auto& P:L.Points)P=Place();NorthPole=Place();SouthPole=Place();
    }
    void DrawGlobeGrid(FPrimitiveDrawInterface* PDI)
    {
        if(!bGlobeGrid||!Plan||bCaveOverlay||GeographicLines.IsEmpty())return;
        for(const auto& L:GeographicLines)for(int32 I=1;I<L.Points.Num();++I)
            DrawSmoothLine(PDI,L.Points[I-1],L.Points[I],L.Major?FLinearColor(.95,.5,.07):FLinearColor(.04,.38,.65),SDPG_World,L.Major?2:1.2,0,true);
        for(const auto& P:{NorthPole,SouthPole})
        {
            if(P.IsNearlyZero())continue;const auto C=P.Z>0?FLinearColor(1,.58,.08):FLinearColor(.08,.65,1);
            if(GeographicSink&&LineView)
            {
                const auto Clip=LineView->WorldToScreen(P);const double Half=10*Clip.W/FMath::Max(1,LineView->UnscaledViewRect.Width());
                if(Clip.W>0)
                {
                    const FRotationMatrix Axes(GetViewRotation());const FVector X=Axes.GetUnitAxis(EAxis::Y)*Half,Y=Axes.GetUnitAxis(EAxis::Z)*Half;int32 Id[4];int32 I=0;
                    for(const auto& Corner:{P-X-Y,P+X-Y,P+X+Y,P-X+Y}){FDynamicMeshVertex V(FVector3f(Corner),FVector2f::ZeroVector,C.ToFColor(false));V.TextureCoordinate[1]=FVector2f::ZeroVector;V.TextureCoordinate[2]=FVector2f(0,1);Id[I++]=GeographicSink->AddVertex(V);}
                    GeographicSink->AddTriangle(Id[0],Id[1],Id[2]);GeographicSink->AddTriangle(Id[0],Id[2],Id[3]);
                }
            }
            DrawSmoothLine(PDI,P,P+P.GetSafeNormal()*2200,C,SDPG_World,2.5);
        }
    }
    FGuid SelectedRegion;
    TSet<FGuid> HighlightedLandforms;
    TArray<FCLGeneratedRegionBoundary> RegionBoundaries;
    TArray<FVector> RegionCentres;
    ECLGlobePlacementMode Mode=ECLGlobePlacementMode::Move;
    TOptional<FCLGlobePlacementTarget> Draft;
    struct FOutline {FCLGlobeSelection Key;TArray<FVector> Points;FVector Centre;};
    TArray<FOutline> Outlines;
    FVector PlacementOrigin=FVector::ZeroVector;
    const FCLGlobePlacementTarget* SelectedTarget() const
    {if(Draft.IsSet())return &Draft.GetValue();return Targets.FindByPredicate([&](const auto& T){return T.Key==Selected;});}
    void UpdatePlacementOverlay()
    {
        Outlines.Reset();
        const bool CanPlace = Plan && !Plan->bBaseOnlyPreview;
        ShowWidget(CanPlace && SelectedTarget()!=nullptr && !(bInspectRegions && Plan->GeneratedRegions));
        if(Viewport)Viewport->InvalidateHitProxy();
        if(!CanPlace)return;
        TArray<FVector> Directions;TArray<int32> Centres;
        for(const auto& Original:Targets)
        {
            const auto& T=Draft.IsSet()&&Draft->Key==Original.Key?Draft.GetValue():Original;
            FOutline O;O.Key=T.Key;Centres.Add(Directions.Num());Directions.Add(T.Frame.GetAxisZ());
            for(int32 I=0;I<=64;++I)
            {
                const double A=2*UE_DOUBLE_PI*I/64;FVector2D V(FMath::Cos(A),FMath::Sin(A));
                if(T.bRectangle)V/=V.GetAbs().GetMax();
                Directions.Add(T.Frame.RotateVector(FCLGlobePlacementEditing::Direction(V*T.HalfExtentDegrees*(UE_DOUBLE_PI/180))));
            }
            Outlines.Add(MoveTemp(O));
        }
        TArray<double> Heights;Plan->SampleExteriorHeightsMeters(Directions,Heights);
        auto Point=[&](int32 I){return Directions[I]*((Plan->RadiusMeters+Heights[I])/Plan->RadiusMeters*100000+140);};
        for(int32 I=0;I<Outlines.Num();++I){Outlines[I].Centre=Point(Centres[I]);if(Outlines[I].Key==Selected)PlacementOrigin=Outlines[I].Centre+Directions[Centres[I]]*80;for(int32 J=1;J<=65;++J)Outlines[I].Points.Add(Point(Centres[I]+J));}
    }
    virtual UE::Widget::EWidgetMode GetWidgetMode() const override
    {return Mode==ECLGlobePlacementMode::Move?UE::Widget::WM_Translate:Mode==ECLGlobePlacementMode::Rotate?UE::Widget::WM_Rotate:UE::Widget::WM_Scale;}
    virtual FVector GetWidgetLocation() const override
    {return SelectedTarget()&&Plan?PlacementOrigin:FVector::ZeroVector;}
    virtual FMatrix GetWidgetCoordSystem() const override
    {const auto* T=SelectedTarget();return T?FQuatRotationMatrix(T->Frame):FMatrix::Identity;}
    virtual ECoordSystem GetWidgetCoordSystemSpace() const override {return COORD_Local;}
    EAxisList::Type HitWidgetAxis(FVector2D Normalized) const
    {
        if(!Viewport||!SelectedTarget())return EAxisList::None;
        const auto Size=Viewport->GetSizeXY();const int32 X=FMath::FloorToInt(Normalized.X*Size.X),Y=FMath::FloorToInt(Normalized.Y*Size.Y);
        if(X<0||Y<0||X>=Size.X||Y>=Size.Y)return EAxisList::None;
        // Thin rotation arcs need the same usable click tolerance as the other
        // native handles. Search only actual HWidgetAxis proxies, nearest first.
        auto AxisAt=[&](int32 PX,int32 PY)
        {
            if(PX<0||PY<0||PX>=Size.X||PY>=Size.Y)return EAxisList::None;
            const auto* Proxy=Viewport->GetHitProxy(PX,PY);
            if(Proxy&&Proxy->IsA(HWidgetAxis::StaticGetType()))
            {const auto* H=static_cast<const HWidgetAxis*>(Proxy);if(!H->bDisabled)return H->Axis;}
            return EAxisList::None;
        };
        if(const auto A=AxisAt(X,Y);A!=EAxisList::None)return A;
        for(int32 R=1;R<=6;++R)for(int32 DY=-R;DY<=R;++DY)for(int32 DX=-R;DX<=R;++DX)
            if(FMath::Max(FMath::Abs(DX),FMath::Abs(DY))==R)if(const auto A=AxisAt(X+DX,Y+DY);A!=EAxisList::None)return A;
        return EAxisList::None;
    }
    void HoverAxis(EAxisList::Type Axis)
    {if(GetCurrentWidgetAxis()!=Axis){SetCurrentWidgetAxis(Axis);Invalidate(false,false);}}
    bool WidgetPoint(FVector2D Normalized,const FCLGlobePlacementTarget& Start,EAxisList::Type Axis,const FVector& Origin,FVector& Point) const
    {
        if(!bHasProjection)return false;
        FVector O,V;FSceneView::DeprojectScreenToWorld(FVector2D(ViewRect.Min)+Normalized*FVector2D(ViewRect.Size()),ViewRect,ViewProjection.Inverse(),O,V);V.Normalize();
        if(Mode!=ECLGlobePlacementMode::Rotate&&(Axis==EAxisList::X||Axis==EAxisList::Y))
        {
            const FVector A=Axis==EAxisList::X?Start.Frame.GetAxisX():Start.Frame.GetAxisY(),Q=O-Origin;
            const double D=FVector::DotProduct(A,V),Denom=1-D*D;if(Denom<1.e-5)return false;
            Point=Origin+A*((FVector::DotProduct(A,Q)-D*FVector::DotProduct(V,Q))/Denom);return true;
        }
        const FVector N=Start.Frame.GetAxisZ();const double Denom=FVector::DotProduct(V,N);if(FMath::Abs(Denom)<1.e-5)return false;
        const double T=FVector::DotProduct(Origin-O,N)/Denom;if(T<0)return false;Point=O+V*T;return !Point.ContainsNaN();
    }
    double WidgetWorldSize() const
    {
        const FVector4 Clip=ViewProjection.TransformFVector4(FVector4(GetWidgetLocation(),1));
        const double PixelsPerWorld=ViewProjection.GetColumn(0).Size()*ViewRect.Width()*.5/FMath::Max(1.,FMath::Abs(Clip.W));
        return 70/FMath::Max(1.e-6,PixelsPerWorld);
    }
    bool Project(const FVector& P,FVector2D& Pixel) const
    {return bHasProjection&&FVector::DotProduct(GetViewLocation()-P,P)>0&&FSceneView::ProjectWorldToScreen(P,ViewRect,ViewProjection,Pixel);}
    bool CursorDirection(FVector2D Normalized,FVector& Direction) const
    {
        LastPickPoint.Reset();
        if(!Plan||!bHasProjection)return false;FVector O,V;const FVector2D Pixel=FVector2D(ViewRect.Min)+Normalized*FVector2D(ViewRect.Size());
        FSceneView::DeprojectScreenToWorld(Pixel,ViewRect,ViewProjection.Inverse(),O,V);V.Normalize();
        if(NativePreview)
        {FVector P;LastPickPoint.Reset();if(!NativePreview||!NativePreview->PickGlobe(O,V,P))return false;LastPickPoint=P;Direction=P.GetSafeNormal();return true;}
#if WITH_DEV_AUTOMATION_TESTS
        // Development editors also compile automation; require the explicit
        // fixture opt-in, not merely the build flag. Product picking stays native.
        if(!bReferenceFixture)return false;
        const double Radius=(Plan->RadiusMeters+Plan->MaximumHeightMeters)/Plan->RadiusMeters*100000+200;
        const double B=FVector::DotProduct(O,V),C=O.SizeSquared()-Radius*Radius,Disc=B*B-C;if(Disc<0)return false;
        const double Lo=FMath::Max(0.,-B-FMath::Sqrt(Disc)),Hi=-B+FMath::Sqrt(Disc);if(Hi<=Lo)return false;
        constexpr int32 Steps=96;TArray<FVector> D;TArray<double> Radial;
        for(int32 I=0;I<=Steps;++I){const FVector P=O+V*FMath::Lerp(Lo,Hi,double(I)/Steps);D.Add(P.GetSafeNormal());Radial.Add(P.Size());}
        TArray<double> H;Plan->SampleHeightsMeters(D,H);int32 Hit=INDEX_NONE;
        for(int32 I=1;I<=Steps;++I)if(Radial[I]-(Plan->RadiusMeters+H[I])/Plan->RadiusMeters*100000<=0){Hit=I;break;}
        if(Hit==INDEX_NONE)return false;
        double A=FMath::Lerp(Lo,Hi,double(Hit-1)/Steps),Z=FMath::Lerp(Lo,Hi,double(Hit)/Steps);
        for(int32 I=0;I<14;++I){const double M=(A+Z)*.5;const FVector P=O+V*M;const double F=P.Size()-(Plan->RadiusMeters+Plan->SampleHeightMeters(P))/Plan->RadiusMeters*100000;if(F>0)A=M;else Z=M;}
        Direction=(O+V*((A+Z)*.5)).GetSafeNormal();return true;
#else
        return false;
#endif
    }
    FCLGlobeSelection PickTarget(FVector2D Normalized) const
    {
        const FVector2D Pixel=FVector2D(ViewRect.Min)+Normalized*FVector2D(ViewRect.Size());double Best=18*18;FCLGlobeSelection Result;
        for(const auto& O:Outlines){FVector2D P;if(Project(O.Centre,P)){const double E=(P-Pixel).SizeSquared();if(E<Best){Best=E;Result=O.Key;}}}
        if(Result.IsValid())return Result;
        FVector D;if(!CursorDirection(Normalized,D))return {};
        double Contribution=0,Remaining=1;
        for(int32 I=Targets.Num()-1;I>=0;--I)if(!Targets[I].Key.bStructure)
        {const double W=Targets[I].Weight(D),C=W*Remaining;Remaining*=1-W;if(C>Contribution){Contribution=C;Result=Targets[I].Key;}}
        if(Contribution>.01)return Result;
        for(const auto& T:Targets)if(T.Key.bStructure&&T.bRectangle&&T.Weight(D)>0)return T.Key;
        for(const auto& T:Targets)if(T.Key.bStructure&&T.Weight(D)>.01)return T.Key;
        return {};
    }
    TSharedPtr<const FCLPlanetBuilderOverlay> BuilderOverlay;
    TArray<FCLPlanetBuilderFlowAnimation> FlowAnimations;
    double LastFlowTick=FPlatformTime::Seconds();
    void DrawBuilderOverlay(const FSceneView* View,FPrimitiveDrawInterface* PDI)
    {
        bool SurfaceReady=NativePreview&&NativePreview->PublishedPlan()==Plan;
#if WITH_DEV_AUTOMATION_TESTS
        SurfaceReady|=bReferenceFixture; // Explicit isolated mesh oracle, never a production fallback.
#endif
        if(!Plan||Plan->bBaseOnlyPreview||!BuilderOverlay||!SurfaceReady)return;const double Scale=100000/Plan->RadiusMeters;
        for(int32 I=0;I<FMath::Min(16384,BuilderOverlay->Segments.Num());++I)
        {
            const auto& L=BuilderOverlay->Segments[I];const FVector A=L.A*Scale,B=L.B*Scale,Mid=(A+B)*.5;
            if(FVector::DotProduct(Mid.GetSafeNormal(),GetViewLocation()-Mid)>0)DrawSmoothLine(PDI,A,B,L.Color,SDPG_Foreground,FMath::Clamp(L.WidthPixels,.5f,4.f),0,true,L.OutlinePixels);
        }
        int32 Heads=0;
        for(const auto& Animation:FlowAnimations)
        {
            const auto& Flow=Animation.Flow;
            for(const auto& Head:Animation.Heads)
            {
                if(++Heads>2048)break;FLinearColor Ink=FLinearColor::White;Ink.A=Head.Opacity;
                FVector P,Tangent;if(!Flow.Sample(Head.DistanceMeters,P,Tangent))continue;
                P*=Scale;const FVector Normal=P.GetSafeNormal();if(FVector::DotProduct(Normal,GetViewLocation()-P)<=0)continue;
                if(Flow.SpeedMetersPerSecond<0)Tangent*=-1;
                const double Size=13*GetDPIScale()*FMath::Abs(View->WorldToScreen(P).W)/(View->ViewMatrices.GetProjectionMatrix().M[0][0]*FMath::Max(1,View->UnscaledViewRect.Width()));
                const FVector Side=FVector::CrossProduct(Normal,Tangent)*Size*.55,Tip=P+Normal*2,Base=Tip-Tangent*Size;
                DrawSmoothLine(PDI,Tip,Base+Side,Ink,SDPG_Foreground,2.7,0,true,.5f);
                DrawSmoothLine(PDI,Tip,Base-Side,Ink,SDPG_Foreground,2.7,0,true,.5f);
            }
        }
        FlushOutlinedStrokes(PDI);
        // Weather ink is a depth-independent scene layer above opaque unlit
        // swatches, including when the user moves the Overlay guide.
        if(ForegroundLineMaterial.IsValid()&&!ForegroundLineMaterial->IsCompiling()&&BuilderOverlay->MeshBodyMeters.Num()<=16384&&BuilderOverlay->MeshColors.Num()==BuilderOverlay->MeshBodyMeters.Num()&&BuilderOverlay->MeshIndices.Num()<=98304)
        {
            const auto& O=*BuilderOverlay;
            const int32 Begin=FMath::Clamp(O.ForegroundTriangleStart,0,O.MeshIndices.Num()/3),End=FMath::Clamp(Begin+O.ForegroundTriangleCount,Begin,O.MeshIndices.Num()/3);
            if(Begin<End)
            {
                if(!LineMeshes[1])LineMeshes[1]=MakeUnique<FDynamicMeshBuilder>(GetScene()->GetFeatureLevel(),3,0,false);
                auto& Mesh=*LineMeshes[1];TArray<int32> Remap;Remap.Init(INDEX_NONE,O.MeshBodyMeters.Num());
                auto Vertex=[&](int32 I)
                {
                    if(Remap[I]!=INDEX_NONE)return Remap[I];
                    FDynamicMeshVertex V(FVector3f(O.MeshBodyMeters[I]*Scale),FVector2f::ZeroVector,O.MeshColors[I].ToFColor(false));
                    V.TextureCoordinate[1]=FVector2f::ZeroVector;V.TextureCoordinate[2]=FVector2f(0,1);return Remap[I]=Mesh.AddVertex(V);
                };
                for(int32 T=Begin;T<End;++T)
                {
                    const int32 A=O.MeshIndices[3*T],B=O.MeshIndices[3*T+1],C=O.MeshIndices[3*T+2];
                    if(!Remap.IsValidIndex(A)||!Remap.IsValidIndex(B)||!Remap.IsValidIndex(C))continue;
                    const FVector Mid=(O.MeshBodyMeters[A]+O.MeshBodyMeters[B]+O.MeshBodyMeters[C])*Scale/3;
                    if(FVector::DotProduct(Mid.GetSafeNormal(),GetViewLocation()-Mid)<=0)continue;
                    Mesh.AddTriangle(Vertex(A),Vertex(C),Vertex(B));
                }
            }
        }
        const int32 N=FMath::Min(8192,FMath::Min(BuilderOverlay->BodyMeters.Num(),BuilderOverlay->Colors.Num()));
        for(int32 I=0;I<N;++I)
        {
            const FVector P=BuilderOverlay->BodyMeters[I]*Scale;
            if(FVector::DotProduct(P.GetSafeNormal(),GetViewLocation()-P)<=0)continue;
            if(I<BuilderOverlay->BodyVectorsMeters.Num()&&I%FMath::Max(1,(N+511)/512)==0)
            {
                const FVector V=BuilderOverlay->BodyVectorsMeters[I]*Scale;
                if(V.IsNearlyZero())continue;
                const FVector A=P+P.GetSafeNormal()*250,B=A+V,Side=FVector::CrossProduct(P.GetSafeNormal(),V.GetSafeNormal())*V.Length()*.2;
                DrawSmoothLine(PDI,A,B,FLinearColor::White,SDPG_World,1.5,0,true);
                DrawSmoothLine(PDI,B,B-V*.3+Side,FLinearColor::White,SDPG_World,1.5,0,true);
                DrawSmoothLine(PDI,B,B-V*.3-Side,FLinearColor::White,SDPG_World,1.5,0,true);
            }
        }
    }
    bool bWatershedOverlay=false;
    TSharedPtr<const FCLWatershedPresentationGeometry> WatershedDebug;
    TSharedPtr<const FCLCompiledPlanetRecipe> DebugPlan;
    int32 LastWatershedSegments=0;
    bool CanDrawWatershed()const
    {return bWatershedOverlay&&WatershedDebug&&NativePreview&&NativePreview->PublishedPlan()==DebugPlan;}
    void DrawWatersheds(FPrimitiveDrawInterface* PDI)
    {
        LastWatershedSegments=0;if(!CanDrawWatershed())return;
        const double Scale=100000/DebugPlan->RadiusMeters;
        auto Line=[&](FVector A,FVector B,FLinearColor Color,float Width)
        {
            A*=Scale;B*=Scale;const FVector Mid=(A+B)*.5;
            // Debug lines stay legible above native terrain discretisation. Cull
            // the back hemisphere; translucent water itself retains ordinary depth.
            if(FVector::DotProduct(Mid.GetSafeNormal(),GetViewLocation()-Mid)<=0)return;
            DrawSmoothLine(PDI,A,B,Color,SDPG_Foreground,Width,0,true);++LastWatershedSegments;
        };
        for(const auto& S:WatershedDebug->Shores)
        {
            const FLinearColor C=WatershedDebug->Bodies[S.Body].Ocean?FLinearColor(.12,.55,.85):FLinearColor(.15,.9,.95);
            Line(S.A,S.B,C,1.3);
        }
        for(const auto& P:WatershedDebug->Paths)
        {
            const FLinearColor C=P.Channel?FLinearColor(.05,.5,1):FLinearColor(.25,.55,.65);
            for(int32 I=1;I<P.Curve.Points.Num();++I)
            {Line(P.Curve.Points[I-1].OutVal,P.Curve.Points[I].OutVal,C,P.Channel?2:1);}
        }
    }
    void DrawPlacements(FPrimitiveDrawInterface* PDI)
    {
        if(bInspectRegions&&Plan&&Plan->GeneratedRegions)return;
        for(const auto& O:Outlines)
        {
            const bool IsSelected=O.Key==Selected;const FLinearColor C=IsSelected?FLinearColor(.05,.8,1):FLinearColor(.16,.3,.35);
            for(int32 I=1;I<O.Points.Num();++I)DrawSmoothLine(PDI,O.Points[I-1],O.Points[I],C,SDPG_World,IsSelected?2.5:1.2);
            FVector2D Pixel;if(!IsSelected&&Project(O.Centre,Pixel))PDI->DrawPoint(O.Centre,C,8,SDPG_Foreground);
        }
    }
    bool IsHighlightedRegion(int32 Index)const
    {
        if(!Plan||!Plan->GeneratedRegions)return false;const auto& G=*Plan->GeneratedRegions;
        return G.Cells.IsValidIndex(Index)&&G.Palette.IsValidIndex(G.Cells[Index].PaletteIndex)&&HighlightedLandforms.Contains(G.Palette[G.Cells[Index].PaletteIndex].Id);
    }
    void DrawGeneratedRegions(FPrimitiveDrawInterface* PDI)
    {
        if((!bInspectRegions&&HighlightedLandforms.IsEmpty())||!Plan||!Plan->GeneratedRegions)return;const auto& G=*Plan->GeneratedRegions;
        const bool Filtered=!HighlightedLandforms.IsEmpty();const FLinearColor Highlight(1,.65,.1);
        const int32 SelectedIndex=G.Cells.IndexOfByPredicate([&](const auto& C){return C.Id==SelectedRegion;});
        for(const auto& Edge:RegionBoundaries)
        {
            if(Filtered&&!IsHighlightedRegion(Edge.CellA)&&!IsHighlightedRegion(Edge.CellB))continue;
            const bool SelectedEdge=Edge.CellA==SelectedIndex||Edge.CellB==SelectedIndex;
            const auto& Cell=G.Cells[Edge.CellA];const auto Id=G.Palette[Cell.PaletteIndex].Id;
            const FLinearColor Tint=Filtered?Highlight:FLinearColor::MakeFromHSV8(uint8((Id.A^Id.B^Id.C^Id.D)*53),140,190);
            DrawSmoothLine(PDI,Edge.A,Edge.B,Filtered?Tint:SelectedEdge?FLinearColor(.1,.9,1):Tint,SDPG_World,Filtered?2.5:SelectedEdge?3:1.1,0,true);
        }
        if(Filtered)for(int32 I=0;I<RegionCentres.Num();++I)if(IsHighlightedRegion(I))PDI->DrawPoint(RegionCentres[I],Highlight,7,SDPG_World);
        if(!Filtered&&RegionCentres.IsValidIndex(SelectedIndex))PDI->DrawPoint(RegionCentres[SelectedIndex],FLinearColor(.1,.9,1),12,SDPG_Foreground);
    }
    FIntPoint NavigationSize;
#if WITH_DEV_AUTOMATION_TESTS
    TOptional<FTransform> InspectionCamera;
    FVector InspectionTarget=FVector::ZeroVector;
#endif
    FCLRadialGuideSet Guides;
    bool bGuides=true;
    TArray<FCLGuideIndicator> Indicators;
    TArray<TArray<FVector2D>> Rings;
    FMatrix ViewProjection;
    FIntRect ViewRect;
    FVector2D Core,Sky;
    bool bHasProjection=false;
    explicit FCLGlobeClient(FPreviewScene* Scene,TSharedRef<SEditorViewport> Widget):FEditorViewportClient(nullptr,Scene,Widget)
    {
        StudioScene=static_cast<FCLGlobeScene*>(Scene);
        static_cast<FAssetEditorModeManager*>(ModeTools.Get())->SetPreviewScene(Scene);
        // This private surface editor routes Unreal's HWidgetAxis handles itself.
        // UE 5.8's actor-oriented ITF TRS widget would suppress those native handles.
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
        ModeTools->SetSupportsViewportITF(false);
#endif
        ModeTools->ActivateMode(GlobePlacementModeId);this->Widget->SetUsesEditorModeTools(ModeTools.Get());ShowWidget(false);
        SetViewMode(VMI_Lit);EngineShowFlags.SetGrid(false);EngineShowFlags.SetSelectionOutline(false);EngineShowFlags.SetTranslucency(true);
        InitializeLineMaterial();
        // Analytic edge coverage and native display resolution, including Retina.
        // These settings belong to this designer, not global editor/game quality.
        EngineShowFlags.SetCompositeEditorPrimitives(true);EngineShowFlags.SetAntiAliasing(true);
        SetLowDPIPreview(false);SetPreviewScreenPercentage(100);SetPreviewingScreenPercentage(true);
        // Every camera angle uses the same studio exposure; nothing adapts while
        // this non-realtime viewport redraws intermittently during an orbit.
        ExposureSettings.bFixed=true;ExposureSettings.FixedEV100=-2;
        EngineShowFlags.SetEyeAdaptation(false);EngineShowFlags.SetLocalExposure(false);
        EngineShowFlags.SetBloom(false);EngineShowFlags.SetLensFlares(false);EngineShowFlags.SetLightShafts(false);
        SetRealtime(false);ViewFOV=FOVAngle=60;Apply();
    }
    virtual bool InputKey(const FInputKeyEventArgs& E) override
    {
        if(E.Event==IE_Pressed && (E.Key==EKeys::MouseScrollUp || E.Key==EKeys::MouseScrollDown))Dolly(E.Key==EKeys::MouseScrollUp?1:-1);
        return E.Key.IsMouseButton()||E.Key==EKeys::MouseScrollUp||E.Key==EKeys::MouseScrollDown;
    }
    virtual bool InputAxis(const FInputKeyEventArgs&) override {return true;}
    virtual FLinearColor GetBackgroundColor() const override {return FLinearColor(.007,.012,.02);}
    virtual void Tick(float Delta) override
    {
        FEditorViewportClient::Tick(Delta);if(Viewport&&Viewport->GetSizeXY()!=NavigationSize)Apply();
        const double Now=FPlatformTime::Seconds(),Seconds=FMath::Max(0.,Now-LastFlowTick);LastFlowTick=Now;
        if(BuilderOverlay&&!FlowAnimations.IsEmpty())
        {
            for(auto& Animation:FlowAnimations)Animation.Tick(Seconds);FlowAnimations.RemoveAll([](const auto& A){return A.Heads.IsEmpty();});
            Invalidate(false,false);
        }
    }
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 8
    virtual bool InputGesture(FViewport*,FInputDeviceId,EGestureEvent Type, EGesturePhase,const FVector2D& Delta,bool Inverted,uint64) override
#else
    virtual bool InputGesture(FViewport*,FInputDeviceId,EGestureEvent Type,const FVector2D& Delta,bool Inverted,uint64) override
#endif
    {if(Type==EGestureEvent::Magnify)Navigation.Dolly(Delta.X*6);else if(Type==EGestureEvent::Scroll)Navigation.PanBy(Delta*(Inverted?-10:10));Apply();return true;}
    void Apply()
    {
        NavigationSize=Viewport?Viewport->GetSizeXY():FIntPoint(1000,800);
#if WITH_DEV_AUTOMATION_TESTS
        if(InspectionCamera.IsSet()){SetViewLocation(InspectionCamera->GetLocation());SetViewRotation(InspectionCamera->Rotator());SetLookAtLocation(InspectionTarget);StudioScene->AimLights(InspectionCamera->Rotator());Invalidate();return;}
#endif
        const double H=FMath::Tan(FMath::DegreesToRadians(30.)),V=H*FMath::Max(1,NavigationSize.Y)/FMath::Max(1,NavigationSize.X);
        const auto C=Navigation.Camera(H,V);SetViewLocation(C.Eye);SetViewRotation(C.Rotation);SetLookAtLocation(C.Target);StudioScene->AimLights(C.Rotation);Invalidate();
    }
    void Dolly(double D){Navigation.Dolly(D);Apply();}
    void UpdateIndicators()
    {
        if(!bHasProjection)return;Indicators.Reset();Rings.Reset();
        const FRotationMatrix Axes(GetViewRotation());const FVector Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);
        auto Project=[&](FVector P){FVector2D S;FSceneView::ProjectWorldToScreen(P,ViewRect,ViewProjection,S);return FVector2D((S.X-ViewRect.Min.X)/FMath::Max(1,ViewRect.Width()),(S.Y-ViewRect.Min.Y)/FMath::Max(1,ViewRect.Height()));};
        Core=Project(FVector::ZeroVector);
        // This camera-facing plane has constant clip depth. Project its basis
        // once, then share double-precision overlay coordinates for rings/ticks.
        const FVector2D X=Project(Right*FCLPlanetNavigation::Radius)-Core,Y=Project(Up*FCLPlanetNavigation::Radius)-Core;
        Sky=Core+X*FMath::Cos(UE_DOUBLE_PI/4)+Y*FMath::Sin(UE_DOUBLE_PI/4);
        Indicators.Add({TEXT("Core"),FLinearColor::White,Core,-2});Indicators.Add({TEXT("Sky boundary"),FLinearColor::White,Sky,-3});
        auto Ring=[&](double Radius)
        {
            const FVector2D Size(ViewRect.Size());const double Pixels=FMath::Max((X*Size).Length(),(Y*Size).Length())*FMath::Abs(Radius);
            const int32 Steps=FMath::Clamp(8*FMath::CeilToInt(2*UE_DOUBLE_PI*Pixels/64),96,2048);
            TArray<FVector2D> Points;Points.Reserve(Steps+1);for(int32 I=0;I<=Steps;++I){const double A=2*UE_DOUBLE_PI*I/Steps;Points.Add(Core+(X*FMath::Cos(A)+Y*FMath::Sin(A))*Radius);}Rings.Add(MoveTemp(Points));
        };
        Ring(1);
        if(bGuides)for(int32 I=0;I<Guides.Guides.Num();++I)
        {const auto& G=Guides.Guides[I];Indicators.Add({G.Name.ToString(),FLinearColor::White,FMath::Lerp(Core,Sky,G.NormalizedHeight),I});Ring(G.NormalizedHeight);}
        Indicators.Sort([](const auto& A,const auto& B){return A.Position.Y<B.Position.Y;});
    }
    virtual void Draw(const FSceneView* View,FPrimitiveDrawInterface* PDI) override
    {LineView=View;FEditorViewportClient::Draw(View,PDI);ViewProjection=View->ViewMatrices.GetViewProjectionMatrix();ViewRect=View->UnscaledViewRect;bHasProjection=true;UpdateIndicators();
#if WITH_DEV_AUTOMATION_TESTS
        if(!bSmoothLines)DrawGlobeGrid(PDI); // Direct-line aliasing oracle only.
#endif
        DrawPlacements(PDI);DrawGeneratedRegions(PDI);DrawWatersheds(PDI);DrawBuilderOverlay(View,PDI);FlushOutlinedStrokes(PDI);
        for(int32 I=0;I<2;++I)if(LineMeshes[I]){LineMeshes[I]->Draw(PDI,FMatrix::Identity,(I?ForegroundLineMaterial.Get():LineMaterial.Get())->GetRenderProxy(),SDPG_World,true,false);LineMeshes[I].Reset();}LineView=nullptr;
        if(NativePreview&&NativePreview->PublishedPlan()==Plan&&!NativePreview->IsUpdating()&&DrawnSurfacePlan!=Plan){DrawnSurfacePlan=Plan;SurfaceDrawFrame=GFrameCounter;Invalidate();}
    }
    bool PlayerMarkerPosition(FVector2D& Pixel,bool* Back=nullptr)const
    {
        if(!bPlayerLocationVisible||!Plan||Plan->bBaseOnlyPreview||!bHasProjection)return false;
        TArray<double> Height;
        Plan->SampleExteriorHeightsMeters(MakeArrayView(&WalkDirection, 1), Height);
        const FVector P=WalkDirection*((Plan->RadiusMeters+Height[0])/Plan->RadiusMeters*100000);
        if(!FSceneView::ProjectWorldToScreen(P,ViewRect,ViewProjection,Pixel))Pixel=FVector2D(ViewRect.Min)+FVector2D(ViewRect.Size())*.5;
        // Keep the location discoverable on the far side and when zoomed/panned.
        // It remains a body-space point; clamping affects only its screen icon.
        Pixel.X=FMath::Clamp(Pixel.X,ViewRect.Min.X+22.*PlayerMarkerDpiScale,ViewRect.Max.X-22.*PlayerMarkerDpiScale);
        Pixel.Y=FMath::Clamp(Pixel.Y,ViewRect.Min.Y+22.*PlayerMarkerDpiScale,ViewRect.Max.Y-22.*PlayerMarkerDpiScale);
        if(Back)*Back=FVector::DotProduct(GetViewLocation()-P,P)<0;
        return true;
    }
    virtual void Draw(FViewport* V,FCanvas* Canvas)override
    {
        FEditorViewportClient::Draw(V,Canvas);
        if(BuilderOverlay&&Plan&&!Plan->bBaseOnlyPreview&&NativePreview&&NativePreview->PublishedPlan()==Plan)
        {
            TArray<FVector2D> Used;
            for(int32 I=0;I<FMath::Min(32,BuilderOverlay->Labels.Num());++I)
            {
                const auto& Item=BuilderOverlay->Labels[I];const FVector D=Item.BodyMeters.GetSafeNormal(),P=Item.BodyMeters*(100000/Plan->RadiusMeters);FVector2D At;
                if(FVector::DotProduct(D,GetViewLocation()-P)<=0||Item.BodyMeters.Length()<Plan->RadiusMeters+Plan->SampleHeightMeters(D)||!Project(P,At))continue;
                At/=Canvas->GetDPIScale();bool Crowded=false;for(const auto& Other:Used)if((Other-At).SizeSquared()<1600){Crowded=true;break;}if(Crowded)continue;Used.Add(At);
                FCanvasTextItem Label(At,FText::FromString(Item.Text),GEngine->GetMediumFont(),Item.Color);Label.bCentreX=true;Label.bCentreY=true;Label.EnableShadow(FLinearColor::Black);Canvas->DrawItem(Label);
            }
        }
        PlayerMarkerDpiScale=Canvas->GetDPIScale();FVector2D Pixel;bool Back=false;if(!PlayerMarkerPosition(Pixel,&Back))return;
        const FVector2D Centre=Pixel/Canvas->GetDPIScale();
        const FLinearColor Ink=Back?FLinearColor(.50,.70,.76):FLinearColor(.10,.85,1);
        auto Line=[&](FVector2D A,FVector2D B,FLinearColor Color,float Width){FCanvasLineItem L(Centre+A,Centre+B);L.SetColor(Color);L.LineThickness=Width;Canvas->DrawItem(L);};
        auto Ring=[&](FVector2D C,double R,FLinearColor Color,float Width){for(int32 I=0;I<32;++I){const double A=I*2*UE_DOUBLE_PI/32,B=(I+1)*2*UE_DOUBLE_PI/32;Line(C+FVector2D(FMath::Cos(A),FMath::Sin(A))*R,C+FVector2D(FMath::Cos(B),FMath::Sin(B))*R,Color,Width);}};
        Ring(FVector2D::ZeroVector,16,FLinearColor(.005,.015,.025),6);Ring(FVector2D::ZeroVector,16,Ink,2);
        Ring(FVector2D(0,-6),3.2,FLinearColor::White,2.5);
        const FVector2D A[]={FVector2D(0,-1),FVector2D(-6,2),FVector2D(0,6),FVector2D(0,6)},B[]={FVector2D(0,6),FVector2D(6,2),FVector2D(-4,11),FVector2D(4,11)};
        for(int32 I=0;I<4;++I){Line(A[I],B[I],FLinearColor::Black,4);Line(A[I],B[I],FLinearColor::White,2);}
    }
    double NormalizedAtScreenY(double Y)const
    {return bHasProjection&&Core.Y-Sky.Y>1.e-9?FMath::Clamp((Core.Y-Y)/(Core.Y-Sky.Y),0.,1.):0;}

};
void SCLPlanetPreview::Construct(const FArguments& Args)
{
    OnPlacementCommitted=Args._OnPlacementCommitted;OnRegionSelected=Args._OnRegionSelected;OnSelectionChanged=Args._OnSelectionChanged;OnDeleteSelection=Args._OnDeleteSelection;OnWalkRequested=Args._OnWalkRequested;OnEditorKeyDown=Args._OnEditorKeyDown;
    Scene=MakeUnique<FCLGlobeScene>();
    BuilderPoints.Reset(NewObject<UDynamicMeshComponent>(GetTransientPackage()));BuilderPoints->SetCollisionEnabled(ECollisionEnabled::NoCollision);BuilderPoints->SetCastShadow(false);BuilderPoints->bSelectable=false;BuilderPoints->SetVisibility(false);
    BuilderPointMaterial.Reset(NewObject<UMaterial>(BuilderPoints.Get()));auto* Points=BuilderPointMaterial.Get();Points->SetShadingModel(MSM_Unlit);Points->TwoSided=true;Points->BlendMode=BLEND_Translucent;Points->TranslucencyPass=MTP_BeforeDOF;Points->bEnableResponsiveAA=true;Points->GetEditorOnlyData()->Opacity.UseConstant=true;Points->GetEditorOnlyData()->Opacity.Constant=1;
    auto* PointColor=NewObject<UMaterialExpressionVertexColor>(Points);auto* PointInk=NewObject<UMaterialExpressionEyeAdaptationInverse>(Points);PointInk->LightValueInput.Connect(0,PointColor);
    Points->GetExpressionCollection().AddExpression(PointColor);Points->GetExpressionCollection().AddExpression(PointInk);Points->GetEditorOnlyData()->EmissiveColor.Connect(0,PointInk);Points->PostEditChange();
    BuilderPoints->SetTranslucentSortPriority(-20);BuilderPoints->SetMaterial(0,Points);BuilderPoints->SetVertexColorSpaceTransformMode(EDynamicMeshVertexColorTransformMode::NoTransform);Scene->AddComponent(BuilderPoints.Get(),FTransform::Identity);
    Ocean.Reset(NewObject<UStaticMeshComponent>(GetTransientPackage()));
    Ocean->SetStaticMesh(LoadObject<UStaticMesh>(nullptr,TEXT("/Engine/BasicShapes/Sphere.Sphere")));
    Ocean->SetCollisionEnabled(ECollisionEnabled::NoCollision);Ocean->SetCastShadow(false);Ocean->SetVisibility(false);Ocean->bSelectable=false;
    auto* Glass=NewObject<UMaterial>(Ocean.Get(),NAME_None,RF_Transient);
    Glass->TwoSided=true;Glass->BlendMode=BLEND_Translucent;Glass->TranslucencyLightingMode=TLM_SurfacePerPixelLighting;
    auto* Inputs=Glass->GetEditorOnlyData();
    Inputs->BaseColor.UseConstant=true;Inputs->BaseColor.Constant=FLinearColor(.015,.14,.48);
    Inputs->EmissiveColor.UseConstant=true;Inputs->EmissiveColor.Constant=FLinearColor(.005,.025,.10);
    Inputs->Opacity.UseConstant=true;Inputs->Opacity.Constant=.32;
    Inputs->Roughness.UseConstant=true;Inputs->Roughness.Constant=.12;
    Inputs->Specular.UseConstant=true;Inputs->Specular.Constant=.35;
    Glass->PostEditChange();Ocean->SetMaterial(0,Glass);Scene->AddComponent(Ocean.Get(),FTransform::Identity);
    SEditorViewport::Construct(SEditorViewport::FArguments());
    GeographicMesh.Reset(NewObject<UDynamicMeshComponent>(GetTransientPackage()));GeographicMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);GeographicMesh->SetCastShadow(false);GeographicMesh->bSelectable=false;GeographicMesh->SetVisibility(false);
    GeographicMesh->SetMaterial(0,Client->LineMaterial.Get());GeographicMesh->SetVertexColorSpaceTransformMode(EDynamicMeshVertexColorTransformMode::NoTransform);GeographicMesh->SetTranslucentSortPriority(-30);Scene->AddComponent(GeographicMesh.Get(),FTransform::Identity);
    auto* TextSource=LoadObject<UMaterial>(nullptr,TEXT("/Engine/EngineMaterials/DefaultTextMaterialTranslucent.DefaultTextMaterialTranslucent"));
    check(TextSource);auto* Text=DuplicateObject<UMaterial>(TextSource,GetTransientPackage());GeographicTextMaterial.Reset(Text);Text->SetShadingModel(MSM_Unlit);Text->TranslucencyPass=MTP_BeforeDOF;Text->bEnableResponsiveAA=true;
    auto* TextColor=NewObject<UMaterialExpressionVertexColor>(Text);auto* TextInk=NewObject<UMaterialExpressionEyeAdaptationInverse>(Text);TextInk->LightValueInput.Connect(0,TextColor);Text->GetExpressionCollection().AddExpression(TextColor);Text->GetExpressionCollection().AddExpression(TextInk);Text->GetEditorOnlyData()->EmissiveColor.Connect(0,TextInk);Text->PostEditChange();
    for(int32 I=0;I<2;++I){PoleLabels[I].Reset(NewObject<UTextRenderComponent>(GetTransientPackage()));auto* Label=PoleLabels[I].Get();Label->SetCollisionEnabled(ECollisionEnabled::NoCollision);Label->SetCastShadow(false);Label->bSelectable=false;Label->SetVisibility(false);Label->SetText(FText::FromString(I==0?TEXT("N"):TEXT("S")));Label->SetTextRenderColor((I==0?FLinearColor(1,.58,.08):FLinearColor(.08,.65,1)).ToFColor(false));Label->SetHorizontalAlignment(EHTA_Left);Label->SetVerticalAlignment(EVRTA_TextTop);Label->SetTextMaterial(Text);Label->SetTranslucentSortPriority(-30);Scene->AddComponent(Label,FTransform::Identity);}
}
SCLPlanetPreview::~SCLPlanetPreview()
{
    CavePreview.Reset();NativePreview.Reset();if(Client)Client->Viewport=nullptr;
#if WITH_DEV_AUTOMATION_TESTS
    if(Mesh&&Scene)Scene->RemoveComponent(Mesh.Get());
#endif
    if(DebugWater&&Scene)Scene->RemoveComponent(DebugWater.Get());
    if(BuilderMesh&&Scene)Scene->RemoveComponent(BuilderMesh.Get());
    if(BuilderPoints&&Scene)Scene->RemoveComponent(BuilderPoints.Get());
    if(GeographicMesh&&Scene)Scene->RemoveComponent(GeographicMesh.Get());
    for(auto& Label:PoleLabels)if(Label&&Scene)Scene->RemoveComponent(Label.Get());
    if(Ocean&&Scene)Scene->RemoveComponent(Ocean.Get());
}
#if WITH_DEV_AUTOMATION_TESTS
void SCLPlanetPreview::CreateReferenceMeshForTesting()
{
    Client->bReferenceFixture=true;
    if(Mesh)return;Mesh.Reset(NewObject<UDynamicMeshComponent>(GetTransientPackage()));Scene->AddComponent(Mesh.Get(),FTransform::Identity);
    Mesh->SetMaterial(0,LoadObject<UMaterial>(nullptr,TEXT("/CatalystLandform/Surfaces/M_GlobeGrid.M_GlobeGrid")));
}
#endif
TSharedRef<FEditorViewportClient> SCLPlanetPreview::MakeEditorViewportClient(){Client=MakeShared<FCLGlobeClient>(Scene.Get(),SharedThis(this));return Client.ToSharedRef();}
bool SCLPlanetPreview::IsSurfaceReady(const TSharedPtr<const FCLCompiledPlanetRecipe>& Plan)const
{return NativePreview&&NativePreview->PublishedPlan()==Plan&&!NativePreview->IsUpdating()&&Client->DrawnSurfacePlan==Plan&&GFrameCounter>Client->SurfaceDrawFrame+1;}
void SCLPlanetPreview::Rebuild(TSharedPtr<const FCLCompiledPlanetRecipe> Plan,TSharedPtr<const FCLWatershedPresentationGeometry> Debug,bool PreserveWalk)
{
    if(!Plan){Cancel();return;}
    CancelPlayerDrag();if(!PreserveWalk)WalkSurfacePoint.Reset();Client->Plan=Plan;UpdateOcean();Client->UpdateGlobeGrid();PendingDebugPlan=Plan;PendingWatershedDebug=MoveTemp(Debug);
    if(!NativePreview)NativePreview=MakeUnique<FCLNativePreview>();FString Error;
    if(!NativePreview->Start(*Scene->GetWorld(),Plan,false,500,Error,bDraft))UE_LOG(LogTemp,Error,TEXT("Native globe: %s"),*Error);
    Client->NativePreview=NativePreview.Get();
    Client->RegionBoundaries=Plan->GeneratedRegions?Plan->GeneratedRegions->Boundaries:TArray<FCLGeneratedRegionBoundary>();
    Client->RegionCentres.Reset();
    if(Plan->GeneratedRegions)
    {
        TArray<FVector> Directions;
        Directions.Reserve(2 * Client->RegionBoundaries.Num() + Plan->GeneratedRegions->Cells.Num());
        for (const auto& Boundary : Client->RegionBoundaries)
        {
            Directions.Add(Boundary.A);
            Directions.Add(Boundary.B);
        }
        for (const auto& Cell : Plan->GeneratedRegions->Cells) Directions.Add(Cell.Centre);
        TArray<double> Heights;
        Plan->SampleExteriorHeightsMeters(Directions, Heights);
        int32 Index = 0;
        auto Place = [&]
        {
            const int32 Point = Index++;
            return Directions[Point] * ((Plan->RadiusMeters + Heights[Point]) / Plan->RadiusMeters * 100000 + 100);
        };
        for (auto& Boundary : Client->RegionBoundaries) { Boundary.A = Place(); Boundary.B = Place(); }
        for (int32 Cell = 0; Cell < Plan->GeneratedRegions->Cells.Num(); ++Cell) Client->RegionCentres.Add(Place());
    }
    Client->UpdatePlacementOverlay();
    if(!Framed){Framed=true;Frame();}Client->Apply();
}
#if WITH_DEV_AUTOMATION_TESTS
void SCLPlanetPreview::FrameDirectionForTesting(FVector D,double Zoom){Client->InspectionCamera.Reset();const auto R=D.Rotation();Client->Navigation.Yaw=R.Yaw;Client->Navigation.Elevation=R.Pitch;Client->Navigation.Zoom=Zoom;Client->Apply();}
void SCLPlanetPreview::FrameSurfaceForTesting(FVector D)
{
    if(!Client->Plan)return;const auto& P=*Client->Plan;D.Normalize();FVector X,Y;D.FindBestAxisVectors(X,Y);
    const FVector Center=D*(P.RadiusMeters+P.SampleHeightMeters(D));
    const double GX=P.SampleHeightMeters((Center+X*20).GetSafeNormal())-P.SampleHeightMeters((Center-X*20).GetSafeNormal());
    const double GY=P.SampleHeightMeters((Center+Y*20).GetSafeNormal())-P.SampleHeightMeters((Center-Y*20).GetSafeNormal());
    const FVector Across=(X*GX+Y*GY).GetSafeNormal();if(!Across.IsNearlyZero())X=Across;
    const FVector Eye=Center+D*140-X*260,Target=Center+X*80;
    Client->SetViewLocation(Eye*(100000./P.RadiusMeters));Client->SetViewRotation(FRotationMatrix::MakeFromXZ((Target-Eye).GetSafeNormal(),D).Rotator());
    Client->StudioScene->AimLights(Client->GetViewRotation());Client->Invalidate();
}

void SCLPlanetPreview::FrameLandformForTesting(FVector D,FVector Along,double Extent,FVector2D Slope)
{
    if(!Client->Plan)return;const auto& P=*Client->Plan;D.Normalize();Along=(Along-D*FVector::DotProduct(Along,D)).GetSafeNormal();
    const FVector Across=FVector::CrossProduct(Along,D).GetSafeNormal(),Center=D*(P.RadiusMeters+P.SampleHeightMeters(D));
    const FVector Eye=Center+D*Extent*Slope.X-Across*Extent*Slope.Y-Along*Extent*.15,Target=Center;
    Client->InspectionTarget=Target*(100000./P.RadiusMeters);Client->InspectionCamera=FTransform(FRotationMatrix::MakeFromXZ((Target-Eye).GetSafeNormal(),D).Rotator(),Eye*(100000./P.RadiusMeters));Client->Apply();
}
void SCLPlanetPreview::OrbitForTesting(FVector2D Delta){Client->InspectionCamera.Reset();Client->Navigation.Orbit(Delta);Client->Apply();}
#endif
void SCLPlanetPreview::Cancel()
{
    CavePreview.Reset();CaveInput.Reset();NativePreview.Reset();PendingDebugPlan.Reset();DisplayedDebugPlan.Reset();PendingWatershedDebug.Reset();
    if(Client){Client->NativePreview=nullptr;Client->DrawnSurfacePlan.Reset();Client->WatershedDebug.Reset();Client->DebugPlan.Reset();}
    if(DebugWater)DebugWater->SetVisibility(false);
}
FString SCLPlanetPreview::NativePreviewStatus()const{return NativePreview?NativePreview->Status():TEXT("No native preview");}
bool SCLPlanetPreview::IsUpdating()const{return bEvaluationPending||(NativePreview&&NativePreview->IsUpdating())||(Client&&Client->bCaveOverlay&&CavePreview&&CavePreview->IsApplyingInput());}
bool SCLPlanetPreview::IsApplyingInput()const{return bEvaluationPending||(NativePreview&&NativePreview->IsApplyingInput())||(Client&&Client->bCaveOverlay&&CavePreview&&CavePreview->IsApplyingInput());}
TOptional<float> SCLPlanetPreview::InputProgress()const{if(Client&&Client->bCaveOverlay&&CavePreview&&CavePreview->IsApplyingInput()&&NativePreview&&!NativePreview->IsApplyingInput())return CavePreview->InputProgress();return NativePreview?NativePreview->InputProgress():TOptional<float>();}
FString SCLPlanetPreview::InputProgressText()const{if(Client&&Client->bCaveOverlay&&CavePreview&&CavePreview->IsApplyingInput()&&NativePreview&&!NativePreview->IsApplyingInput())return CavePreview->InputProgressText();return NativePreview?NativePreview->InputProgressText():TEXT("Preparing preview…");}
void SCLPlanetPreview::SetEvaluationPending(bool Pending){bEvaluationPending=Pending;if(Pending)CancelPlacementDrag();}
void SCLPlanetPreview::SetAuthoringValid(bool Valid){bAuthoringInvalid=!Valid;if(!Valid)CancelPlacementDrag();}
void SCLPlanetPreview::SetGlobeGrid(bool Visible){Client->bGlobeGrid=Visible;UpdateGeographicOverlay(true);Client->Invalidate();}
bool SCLPlanetPreview::IsGlobeGridVisible()const{return Client->bGlobeGrid;}
void SCLPlanetPreview::SetHighlightedLandforms(const TSet<FGuid>& Ids)
{Client->HighlightedLandforms=Ids;Client->Invalidate();}
TArray<FGuid> SCLPlanetPreview::HighlightedGeneratedRegions()const
{TArray<FGuid> Result;if(Client->Plan&&Client->Plan->GeneratedRegions)for(int32 I=0;I<Client->Plan->GeneratedRegions->Cells.Num();++I)if(Client->IsHighlightedRegion(I))Result.Add(Client->Plan->GeneratedRegions->Cells[I].Id);return Result;}
void SCLPlanetPreview::SetRegionInspection(bool Inspect)
{
    if(Client->bInspectRegions==Inspect)return;
    CancelPlacementDrag();Client->bInspectRegions=Inspect;if(Inspect){Client->Selected={};OnSelectionChanged.ExecuteIfBound(Client->Selected);}Client->UpdatePlacementOverlay();Client->Invalidate();}
bool SCLPlanetPreview::IsInspectingRegions() const{return Client->bInspectRegions&&Client->Plan&&Client->Plan->GeneratedRegions.IsValid();}
void SCLPlanetPreview::SelectGeneratedRegion(FGuid Id)
{
    SetRegionInspection(true);const auto G=Client->Plan?Client->Plan->GeneratedRegions:nullptr;
    Client->SelectedRegion=G&&G->Cells.ContainsByPredicate([&](const auto& C){return C.Id==Id;})?Id:FGuid();Client->Invalidate();OnRegionSelected.ExecuteIfBound(Client->SelectedRegion);
}
FGuid SCLPlanetPreview::GeneratedSelection() const{return Client->SelectedRegion;}
void SCLPlanetPreview::Frame(){if(Client){Client->Navigation.Zoom=1;Client->Navigation.Pivot=FVector::ZeroVector;Client->Navigation.Pan=FVector2D::ZeroVector;Client->Apply();}}
void SCLPlanetPreview::Dolly(double Steps){Client->Dolly(Steps);}
void SCLPlanetPreview::SetGuides(const FCLRadialGuideSet& Guides,bool Visible){Client->Guides=Guides;Client->bGuides=Visible;UpdateOcean();Client->UpdateIndicators();Client->Invalidate();}
void SCLPlanetPreview::SetOceanVisible(bool Visible){bOceanVisible=Visible;UpdateOcean();}
void SCLPlanetPreview::UpdateOcean()
{
    if(!Client||!Ocean)return;
    const auto* Guide=Client->Guides.Guides.FindByPredicate([](const auto& G){return G.Name==TEXT("OceanHeight");});
    const bool Show=bOceanVisible&&!(Client->Plan&&Client->Plan->bBaseOnlyPreview)&&!Client->bWatershedOverlay&&Guide&&FMath::IsFinite(Guide->NormalizedHeight)&&Guide->NormalizedHeight>0&&Guide->NormalizedHeight<=1;
    Ocean->SetVisibility(Show);
    if(Show)Ocean->SetWorldScale3D(FVector(Guide->NormalizedHeight*FCLPlanetNavigation::Radius/50.));
    Client->Invalidate();
}
double SCLPlanetPreview::NormalizedAtScreenY(double Y)const{return Client->NormalizedAtScreenY(Y);}
const TArray<FCLGuideIndicator>& SCLPlanetPreview::Indicators()const{return Client->Indicators;}
const TArray<TArray<FVector2D>>& SCLPlanetPreview::Rings()const{return Client->Rings;}
void SCLPlanetPreview::Pump()
{
    if(NativePreview&&NativePreview->Poll(true)){++AppliedBuilds;bLastPublishedDraft=NativePreview->IsDraft();Client->Invalidate();}
    UpdateWatershedDebug();UpdateCaveVolume();
}
void SCLPlanetPreview::Tick(const FGeometry& G,double T,float D)
{
    SEditorViewport::Tick(G,T,D);Pump();UpdateBuilderPoints();UpdateGeographicOverlay();
    if(BuilderMesh)BuilderMesh->SetVisibility(Client&&Client->Plan&&!Client->Plan->bBaseOnlyPreview&&Client->BuilderOverlay&&!Client->BuilderOverlay->MeshIndices.IsEmpty()&&NativePreview&&NativePreview->PublishedPlan()==Client->Plan);
    // The globe is covered during walking; do not recapture its lighting every
    // frame alongside the active game viewport. Resume normal preview on return.
    if(!GEditor||!GEditor->PlayWorld)Scene->UpdateCaptureContents();
}
FVector2D SCLPlanetPreview::PointerPosition(const FGeometry& G,const FPointerEvent& E) const
{return G.AbsoluteToLocal(E.GetScreenSpacePosition())/FVector2D(FMath::Max(1.,G.GetLocalSize().X),FMath::Max(1.,G.GetLocalSize().Y));}
void SCLPlanetPreview::SetAuthoringRecipe(const FCLPlanetRecipe& R)
{
    CancelPlacementDrag();Client->Targets=FCLGlobePlacementEditing::Resolve(R);
    if(Client->Selected.IsValid()&&!Client->Targets.ContainsByPredicate([&](const auto& T){return T.Key==Client->Selected;})){Client->Selected={};OnSelectionChanged.ExecuteIfBound(Client->Selected);}
    Client->UpdatePlacementOverlay();Client->Invalidate();
}
void SCLPlanetPreview::Select(FCLGlobeSelection Key)
{
    CancelPlacementDrag();if(Key.IsValid()){Client->bInspectRegions=false;Client->SelectedRegion.Invalidate();OnRegionSelected.ExecuteIfBound(FGuid());}if(Key!=Client->Selected)Client->Mode=ECLGlobePlacementMode::Move;Client->Selected=Client->Targets.ContainsByPredicate([&](const auto& T){return T.Key==Key;})?Key:FCLGlobeSelection();Client->UpdatePlacementOverlay();Client->Invalidate();OnSelectionChanged.ExecuteIfBound(Client->Selected);
}
FCLGlobeSelection SCLPlanetPreview::Selection() const{return Client->Selected;}
FString SCLPlanetPreview::SelectionName() const{const auto* T=Client->SelectedTarget();return T?T->Name:TEXT("None");}
void SCLPlanetPreview::SetPlacementMode(ECLGlobePlacementMode Mode){if(DragAxis==EAxisList::None){Client->bInspectRegions=false;Client->Mode=Mode;Client->UpdatePlacementOverlay();Client->Invalidate();}}
ECLGlobePlacementMode SCLPlanetPreview::PlacementMode() const{return Client->Mode;}
FString SCLPlanetPreview::PlacementHint() const
{
    if(bPlayerPress)return TEXT("Drag player onto terrain | Release to place | Esc: cancel");
    if(IsInspectingRegions())return TEXT("Click a generated region to inspect its Landform assignment | Left drag: orbit");
    if(DragAxis!=EAxisList::None)return TEXT("Release to apply placement and rebuild terrain | Esc: cancel");
    if(!Client->Selected.IsValid())return TEXT("Drag player: choose location | Click player: walk | Left drag elsewhere: orbit");
    return Client->Mode==ECLGlobePlacementMode::Move?TEXT("Drag Unreal arrows / plane: move on surface | W: move | E: rotate | R: scale | Space: cycle"):
        Client->Mode==ECLGlobePlacementMode::Rotate?TEXT("Drag Unreal radial ring: rotate | Space: cycle | Esc: deselect"):
        TEXT("Drag Unreal X / Y scale handles; XY scales both | Space: cycle | Esc: deselect");
}
void SCLPlanetPreview::SetPlayerLocationVisible(bool Visible){CancelPlayerDrag();Client->bPlayerLocationVisible=Visible;Client->Invalidate();}
bool SCLPlanetPreview::IsPlayerLocationVisible() const{return Client->bPlayerLocationVisible;}
#if WITH_DEV_AUTOMATION_TESTS
bool SCLPlanetPreview::VerifyPlayerMarkerClick()
{
    FVector2D Pixel;if(!Client->PlayerMarkerPosition(Pixel))return false;
    auto& App=FSlateApplication::Get();FWidgetPath Actual;App.GeneratePathToWidgetUnchecked(ViewportWidget.ToSharedRef(),Actual,EVisibility::All);
    if(!Actual.IsValid())return false;const auto G=Actual.Widgets.Last().Geometry;
    const FVector2D Local=(Pixel-FVector2D(Client->ViewRect.Min))/FVector2D(Client->ViewRect.Size())*G.GetLocalSize();const auto P=G.LocalToAbsolute(Local);
    TArray<FWidgetAndPointer> Arranged;for(const auto& A:Actual.Widgets.GetInternalArray())Arranged.Emplace(A,TOptional<FVirtualPointerPosition>());const FWidgetPath Path(MakeArrayView(Arranged));
    App.RoutePointerDownEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{EKeys::LeftMouseButton},EKeys::LeftMouseButton,0,FModifierKeysState()));
    const bool Press=bPlayerPress;
    App.RoutePointerUpEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{},EKeys::LeftMouseButton,0,FModifierKeysState()));return Press;
}
#endif
void SCLPlanetPreview::SetWalkLocation(FVector D){if(D.ContainsNaN()||D.IsNearlyZero())return;WalkSurfacePoint.Reset();Client->WalkDirection=D.GetSafeNormal();Client->Invalidate();}
bool SCLPlanetPreview::HitPlayerMarker(const FGeometry& G,const FPointerEvent& E)const
{
    FVector2D Pixel;if(!Client->PlayerMarkerPosition(Pixel))return false;
    const FVector2D Position=(Pixel-FVector2D(Client->ViewRect.Min))/FVector2D(Client->ViewRect.Size())*G.GetLocalSize();
    return (G.AbsoluteToLocal(E.GetScreenSpacePosition())-Position).SizeSquared()<=22*22;
}
void SCLPlanetPreview::CancelPlayerDrag()
{
    if(bPlayerPress){SetWalkLocation(PlayerDragStart);WalkSurfacePoint=PlayerDragStartPoint;}
    bPlayerPress=false;bPlayerDragged=false;
}
void SCLPlanetPreview::SetWalkPoint(FVector P){if(P.ContainsNaN()||P.IsNearlyZero())return;SetWalkLocation(P);WalkSurfacePoint=P;}
FVector SCLPlanetPreview::WalkLocation() const{return Client->WalkDirection;}
void SCLPlanetPreview::CancelPlacementDrag(){DragAxis=EAxisList::None;bPlacementMoved=false;if(Client){Client->Draft.Reset();Client->UpdatePlacementOverlay();Client->Invalidate();}}
FReply SCLPlanetPreview::OnPreviewMouseButtonDown(const FGeometry& G,const FPointerEvent& E)
{
    const FKey Key=E.GetEffectingButton();if(Key!=EKeys::LeftMouseButton&&Key!=EKeys::MiddleMouseButton&&Key!=EKeys::RightMouseButton)return FReply::Unhandled();
    if(DragAxis!=EAxisList::None){CancelPlacementDrag();Button=FKey();return FReply::Handled().ReleaseMouseCapture();}
    Button=Key;Previous=MouseDown=E.GetScreenSpacePosition();bOrbitDrag=false;bPlacementMoved=false;bWidgetPress=false;bPressCanPick=CanPick();bPlayerPress=false;bPlayerDragged=false;
    if(!bPressCanPick&&Client->SelectedTarget()&&Key==EKeys::LeftMouseButton)bWidgetPress=true;
    // Native transform handles retain their input when overlaid by the marker.
    if(bPressCanPick&&Key==EKeys::LeftMouseButton&&HitPlayerMarker(G,E)&&(!Client->SelectedTarget()||Client->HitWidgetAxis(PointerPosition(G,E))==EAxisList::None))
    {
        bPlayerPress=true;PlayerDragStart=WalkLocation();PlayerDragStartPoint=WalkSurfacePoint;
    }
    else if(bPressCanPick&&Key==EKeys::LeftMouseButton&&IsInspectingRegions())
    {
        FVector D;ClickGeneratedRegion.Invalidate();if(Client->CursorDirection(PointerPosition(G,E),D)){const auto& Cells=Client->Plan->GeneratedRegions->Cells;const int32 Index=Client->Plan->GeneratedRegions->Owner(D);if(Cells.IsValidIndex(Index))ClickGeneratedRegion=Cells[Index].Id;}
    }
    else if(bPressCanPick&&Key==EKeys::LeftMouseButton)
    {
        const auto P=PointerPosition(G,E);const auto Axis=Client->HitWidgetAxis(P);const auto* T=Client->SelectedTarget();FVector Point;
        bWidgetPress=Axis!=EAxisList::None&&T;
        if(bWidgetPress&&Client->WidgetPoint(P,*T,Axis,Client->GetWidgetLocation(),Point))
        {DragAxis=Axis;DragStart=*T;DragStartPoint=Point;DragOrigin=Client->GetWidgetLocation();DragScale=Client->WidgetWorldSize();Client->HoverAxis(Axis);}
        else ClickSelection=Client->PickTarget(P);
    }
    return FReply::Handled().CaptureMouse(SharedThis(this)).SetUserFocus(SharedThis(this));
}
FReply SCLPlanetPreview::OnMouseMove(const FGeometry& G,const FPointerEvent& E)
{
    if(!HasMouseCapture()){Client->HoverAxis(IsInspectingRegions()?EAxisList::None:Client->HitWidgetAxis(PointerPosition(G,E)));return FReply::Unhandled();}const auto Delta=E.GetScreenSpacePosition()-Previous;Previous=E.GetScreenSpacePosition();
    if(bPlayerPress)
    {
        bPlayerDragged|=(E.GetScreenSpacePosition()-MouseDown).Size()>4;
        if(bPlayerDragged&&CanPick()){FVector D;if(Client->CursorDirection(PointerPosition(G,E),D)){SetWalkLocation(D);WalkSurfacePoint=Client->LastPickPoint;}}
    }
    else if(DragAxis!=EAxisList::None)
    {
        FVector Point;if(Client->WidgetPoint(PointerPosition(G,E),DragStart,DragAxis,DragOrigin,Point))
        {
            auto Target=DragStart;
            const FVector Local=DragStart.Frame.UnrotateVector(Point-DragStartPoint);
            if(Client->Mode==ECLGlobePlacementMode::Move)
            {
                const double Radius=FMath::Max(1.,DragOrigin.Size());
                const FVector D=DragStart.Frame.RotateVector(FCLGlobePlacementEditing::Direction(FVector2D(Local.X,Local.Y)/Radius));
                Target=FCLGlobePlacementEditing::Drag(DragStart,ECLGlobePlacementHandle::Centre,DragStart.Frame.GetAxisZ(),D);
            }
            else if(Client->Mode==ECLGlobePlacementMode::Rotate)
            {
                const FVector A=DragStart.Frame.UnrotateVector(DragStartPoint-DragOrigin),B=DragStart.Frame.UnrotateVector(Point-DragOrigin);
                const double Angle=FMath::FindDeltaAngleRadians(FMath::Atan2(A.Y,A.X),FMath::Atan2(B.Y,B.X));
                Target.Frame=(DragStart.Frame*FQuat(FVector::ZAxisVector,Angle)).GetNormalized();
            }
            else
            {
                FVector2D Factors(1);if(DragAxis==EAxisList::X)Factors.X=1+Local.X/DragScale;
                else if(DragAxis==EAxisList::Y)Factors.Y=1+Local.Y/DragScale;
                else Factors=FVector2D(1+(Local.X+Local.Y)/DragScale);
                Target.HalfExtentDegrees.X=FMath::Clamp(DragStart.HalfExtentDegrees.X*Factors.X,.1,84.9);
                Target.HalfExtentDegrees.Y=FMath::Clamp(DragStart.HalfExtentDegrees.Y*Factors.Y,.1,84.9);
            }
            Client->Draft=Target;
            bPlacementMoved=!Client->Draft->Frame.Equals(DragStart.Frame,1.e-8)||!Client->Draft->HalfExtentDegrees.Equals(DragStart.HalfExtentDegrees,1.e-8);
            Client->UpdatePlacementOverlay();Client->Invalidate();
        }
    }
    else if(Button==EKeys::LeftMouseButton&&!bWidgetPress){bOrbitDrag|=(E.GetScreenSpacePosition()-MouseDown).Size()>3;if(bOrbitDrag){Client->Navigation.Orbit(Delta);Client->Apply();}}
    else if(Button==EKeys::MiddleMouseButton){Client->Navigation.PanBy(Delta);Client->Apply();}
    else if(Button==EKeys::RightMouseButton)Client->Dolly(-Delta.Y*.05);return FReply::Handled();
}
FReply SCLPlanetPreview::OnMouseButtonUp(const FGeometry& G,const FPointerEvent& E)
{
    if(!HasMouseCapture()||E.GetEffectingButton()!=Button)return FReply::Unhandled();
    if(bPlayerPress)
    {
        const bool Launch=!bPlayerDragged&&HitPlayerMarker(G,E)&&bPressCanPick&&CanPick();
        bPlayerPress=false;bPlayerDragged=false;
        if(Launch)OnWalkRequested.ExecuteIfBound();
    }
    else if(DragAxis!=EAxisList::None)
    {
        const auto Target=Client->Draft.IsSet()?Client->Draft.GetValue():DragStart;const bool Changed=bPlacementMoved;
        const bool Resize=Client->Mode==ECLGlobePlacementMode::Resize;
        CancelPlacementDrag();if(Changed)OnPlacementCommitted.ExecuteIfBound(Target,Resize);
    }
    else if(Button==EKeys::LeftMouseButton&&!bOrbitDrag&&bPressCanPick&&CanPick()){if(IsInspectingRegions())SelectGeneratedRegion(ClickGeneratedRegion);else Select(ClickSelection);}
    Button=FKey();return FReply::Handled().ReleaseMouseCapture();
}
void SCLPlanetPreview::OnMouseCaptureLost(const FCaptureLostEvent&){Button=FKey();CancelPlayerDrag();CancelPlacementDrag();}
FReply SCLPlanetPreview::OnPreviewKeyDown(const FGeometry& G,const FKeyEvent& E)
{
    if((E.IsControlDown()||E.IsCommandDown())&&OnEditorKeyDown.IsBound())
    {CancelPlacementDrag();const auto Reply=OnEditorKeyDown.Execute(G,E);if(Reply.IsEventHandled())return Reply;}
    if(E.GetKey()==EKeys::Escape){const bool WasDragging=bPlayerPress||DragAxis!=EAxisList::None;CancelPlayerDrag();CancelPlacementDrag();if(!WasDragging){if(IsInspectingRegions())SelectGeneratedRegion(FGuid());else Select({});}Button=FKey();return FReply::Handled().ReleaseMouseCapture();}
    if(E.IsControlDown()||E.IsCommandDown()||E.IsAltDown())return FReply::Unhandled();
    if((E.GetKey()==EKeys::Delete||E.GetKey()==EKeys::BackSpace)&&Client->Selected.IsValid()&&!Client->Selected.bStructure&&OnDeleteSelection.IsBound()){CancelPlacementDrag();OnDeleteSelection.Execute();return FReply::Handled();}
    if(E.GetKey()==EKeys::SpaceBar)SetPlacementMode(Client->Mode==ECLGlobePlacementMode::Move?ECLGlobePlacementMode::Rotate:Client->Mode==ECLGlobePlacementMode::Rotate?ECLGlobePlacementMode::Resize:ECLGlobePlacementMode::Move);else if(E.GetKey()==EKeys::W)SetPlacementMode(ECLGlobePlacementMode::Move);else if(E.GetKey()==EKeys::E)SetPlacementMode(ECLGlobePlacementMode::Rotate);else if(E.GetKey()==EKeys::R)SetPlacementMode(ECLGlobePlacementMode::Resize);else return FReply::Unhandled();return FReply::Handled();
}
FReply SCLPlanetPreview::OnMouseWheel(const FGeometry&,const FPointerEvent& E){Client->Dolly(E.GetWheelDelta());return FReply::Handled();}

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobePreviewTest,"Catalyst.Landform.PlanetStructure.GlobeMesh",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobePreviewTest::RunTest(const FString&)
{
    auto R=FCLPlanetCompiler::BasePlanet();FCLPlanetFeature F;F.Id=FGuid::NewGuid();F.LocationDegrees=FVector2D(45,0);R.BaseStructure.Add(F);FString Error;
    const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P){AddError(Error);return false;}const auto Mesh=FCLGlobeBuffers::Build(*P,16);
    TArray<double> H;P->SampleHeightsMeters(Mesh.SourceDirections,H);
    TestEqual(TEXT("Six complete preview faces"),Mesh.Vertices.Num(),6*17*17);
    TAtomic<bool> Stop(true);const auto Cancelled=FCLGlobeBuffers::Build(*P,FCLGlobeBuffers::PreviewResolution,&Stop);
    TestTrue(TEXT("Cancelled builds return no partial render buffers"),Cancelled.bCancelled&&Cancelled.Vertices.IsEmpty()&&Cancelled.Triangles.IsEmpty());
    for(int32 I=0;I<H.Num();++I){TestTrue(TEXT("Displayed vertex is the compiled spherical surface"),FMath::IsNearlyEqual(Mesh.Vertices[I].Size(),(1000+H[I])*100,1.e-7));TestTrue(TEXT("Finite unit normal"),!Mesh.Normals[I].ContainsNaN()&&FMath::IsNearlyEqual(Mesh.Normals[I].Size(),1.,1.e-9));}
    for(int32 I=0;I<Mesh.Triangles.Num();I+=3){const FVector A=Mesh.Vertices[Mesh.Triangles[I]],B=Mesh.Vertices[Mesh.Triangles[I+1]],C=Mesh.Vertices[Mesh.Triangles[I+2]];TestTrue(TEXT("UE clockwise outward winding"),FVector::DotProduct(FVector::CrossProduct(B-A,C-A),A)<0);}
    return true;
}
#endif
#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeGuidesTest,"Catalyst.Landform.PlanetBuilder.GuideProjection",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeGuidesTest::RunTest(const FString&)
{
    const auto Widget=SNew(SCLPlanetPreview);const auto C=Widget->Client;
    for(double Aspect:{.5,1.,2.5})
    {
        C->ViewRect=FIntRect(0,0,1920,int32(1920/Aspect));C->bHasProjection=true;
        const FRotationMatrix Axes(C->GetViewRotation());const FVector Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);
        C->ViewProjection=FMatrix::Identity;
        for(int32 I=0;I<3;++I){C->ViewProjection.M[I][0]=Right[I]/150000;C->ViewProjection.M[I][1]=Up[I]/150000;C->ViewProjection.M[I][3]=0;}
        C->ViewProjection.M[3][0]=C->ViewProjection.M[3][1]=0;
        Widget->SetGuides(FCLRadialGuidePresets::Defaults()[0],true);
        TestEqual(TEXT("Core, sky and all guide labels exist"),Widget->Indicators().Num(),C->Guides.Guides.Num()+2);
        TestEqual(TEXT("Sky plus all radial section circles"),Widget->Rings().Num(),C->Guides.Guides.Num()+1);
        for(const auto& I:Widget->Indicators())if(I.Index>=0)
            {TestTrue(TEXT("Drag inverts the displayed guide anchor"),FMath::IsNearlyEqual(Widget->NormalizedAtScreenY(I.Position.Y),C->Guides.Guides[I.Index].NormalizedHeight,1.e-9));
            const auto& Ring=Widget->Rings()[I.Index+1];TestTrue(TEXT("Indicator lies on the matching rendered circle"),I.Position.Equals(Ring[(Ring.Num()-1)/8],1.e-9));}
        auto Changed=C->Guides;Changed.Guides[0].NormalizedHeight=.72;Widget->SetGuides(Changed,true);
        TestEqual(TEXT("Guide overlay updates without mesh work"),C->Guides.Guides[0].NormalizedHeight,.72);
        TestFalse(TEXT("Overlay-only edit schedules no terrain worker"),Widget->IsUpdating());
        Widget->SetGuides(Changed,false);TestEqual(TEXT("Hidden guides leave core and sky only"),Widget->Indicators().Num(),2);
    }
    return true;
}
#endif
#if WITH_DEV_AUTOMATION_TESTS
#include "Framework/Application/SlateApplication.h"
#include "Layout/WidgetPath.h"
#include "Widgets/SWindow.h"
#include "Widgets/SViewport.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobePointerTest,"Catalyst.Landform.PlanetBuilder.RoutedPointerOrbit",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobePointerTest::RunTest(const FString&)
{
    auto& App=FSlateApplication::Get();const bool PreviousInput=App.GetHandleDeviceInputWhenApplicationNotActive();App.SetHandleDeviceInputWhenApplicationNotActive(true);ON_SCOPE_EXIT{App.SetHandleDeviceInputWhenApplicationNotActive(PreviousInput);};const auto Widget=SNew(SCLPlanetPreview);
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Globe pointer routing test"))).ClientSize(FVector2D(800,600))[Widget];
    App.AddWindow(Window,false);Window->SlatePrepass();
    FWidgetPath WidgetPath;App.GeneratePathToWidgetUnchecked(Widget->ViewportWidget.ToSharedRef(),WidgetPath,EVisibility::All);
    // FindPathToWidget produces a focus path. Pointer routing also requires one
    // optional virtual-pointer slot per arranged widget (UE 5.7's modern ctor).
    TArray<FWidgetAndPointer> PointerWidgets;for(const auto& W:WidgetPath.Widgets.GetInternalArray())PointerWidgets.Emplace(W,TOptional<FVirtualPointerPosition>());
    const FWidgetPath Path(MakeArrayView(PointerWidgets));
    if(!TestTrue(TEXT("Actual inner viewport is in the routed widget path"),Path.IsValid())){App.RequestDestroyWindow(Window);return false;}
    const FVector2D Start(300,300),End(420,340);const auto InitialRotation=Widget->Client->GetViewRotation();const double InitialZoom=Widget->Client->Navigation.Zoom;const double InitialYaw=Widget->Client->Navigation.Yaw;
    const FPointerEvent Down(FSlateApplication::CursorPointerIndex,Start,Start,TSet<FKey>{EKeys::LeftMouseButton},EKeys::LeftMouseButton,0,FModifierKeysState());
    const auto Reply=App.RoutePointerDownEvent(Path,Down);
    TestTrue(TEXT("Globe intercepts the press before the inner viewport"),Reply.GetMouseCaptor()==Widget);
    TestTrue(TEXT("Globe owns pointer capture"),Widget->HasMouseCapture());
    const FPointerEvent Move(FSlateApplication::CursorPointerIndex,End,Start,TSet<FKey>{EKeys::LeftMouseButton},FKey(),0,FModifierKeysState());
    App.RoutePointerMoveEvent(Path,Move,false);
    TestFalse(TEXT("A routed drag rotates the actual camera"),Widget->Client->GetViewRotation().Equals(InitialRotation,.01));
    TestTrue(TEXT("Rightward drag increases globe yaw"),Widget->Client->Navigation.Yaw>InitialYaw);
    TestEqual(TEXT("Orbit does not change zoom"),Widget->Client->Navigation.Zoom,InitialZoom);
    const FPointerEvent Up(FSlateApplication::CursorPointerIndex,End,End,TSet<FKey>{},EKeys::LeftMouseButton,0,FModifierKeysState());
    App.RoutePointerUpEvent(Path,Up);TestFalse(TEXT("Release ends globe capture"),Widget->HasMouseCapture());
    TestFalse(TEXT("Uncaptured move is ignored"),Widget->OnMouseMove(FGeometry(),Move).IsEventHandled());
    Widget->Client->InputKey(FInputKeyEventArgs::CreateSimulated(EKeys::MouseScrollUp,IE_Pressed,1));
    TestTrue(TEXT("The inner viewport wheel-key path zooms the globe"),Widget->Client->Navigation.Zoom<InitialZoom);
    const double WheelZoom=Widget->Client->Navigation.Zoom;
    Widget->Client->InputKey(FInputKeyEventArgs::CreateSimulated(EKeys::MouseScrollUp,IE_Released,1));
    TestEqual(TEXT("Wheel release does not apply a second zoom step"),Widget->Client->Navigation.Zoom,WheelZoom);
    for(bool Pending:{true,false})
    {
        Widget->SetEvaluationPending(Pending);Widget->SetAuthoringValid(Pending);const double Before=Widget->Client->Navigation.Yaw;
        TestFalse(TEXT("Busy/stale geometry remains unpickable"),Widget->CanPick());
        App.RoutePointerDownEvent(Path,Down);TestTrue(TEXT("Busy/stale preview still admits camera capture"),Widget->HasMouseCapture());
        App.RoutePointerMoveEvent(Path,Move,false);App.RoutePointerUpEvent(Path,Up);
        TestTrue(TEXT("Busy/stale preview still orbits through routed pointer input"),Widget->Client->Navigation.Yaw>Before);
    }
    Widget->SetEvaluationPending(false);Widget->SetAuthoringValid(true);
    App.ReleaseAllPointerCapture();App.RequestDestroyWindow(Window);return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
#include "CLSectionGeometry.h"
#include "Misc/FileHelper.h"
#include "Interfaces/IPluginManager.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLAssemblyPreviewTest,"Catalyst.Landform.PlanetAssembly.DesignerAndGlobeParity",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLAssemblyPreviewTest::RunTest(const FString&)
{
    FString J,E;FFileHelper::LoadFileToString(J,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/PlanetAssembly.json")));
    auto* A=NewObject<UCLPlanetRecipeAsset>();if(!A->ImportRecipeJson(J,E)){AddError(E);return false;}const auto P=FCLPlanetCompiler::Compile(A->Recipe,E);if(!P){AddError(E);return false;}
    const auto Globe=FCLGlobeBuffers::Build(*P,24);const auto Section=FCLSectionGeometry::Build(*P,0,500);double Worst=0;
    TArray<double> H;P->SampleHeightsMeters(Globe.SourceDirections,H);
    for(int32 I=0;I<H.Num();++I)Worst=FMath::Max(Worst,FMath::Abs(Globe.Vertices[I].Size()-(P->RadiusMeters+H[I])/P->RadiusMeters*100000));
    TArray<FVector> Directions;for(const auto& V:Section.SourceSurfacePoints)Directions.Add(V.GetSafeNormal());P->SampleHeightsMeters(Directions,H);
    double Min=0,Max=-1.e9;
    for(int32 I=0;I<H.Num();++I){Worst=FMath::Max(Worst,FMath::Abs(Section.SourceSurfacePoints[I].Size()-(P->RadiusMeters+H[I])*100));Worst=FMath::Max(Worst,FMath::Abs(Section.Vertices[I].Z-(P->RadiusMeters+H[I])/P->RadiusMeters*100000));Min=FMath::Min(Min,H[I]);Max=FMath::Max(Max,H[I]);}
    TestTrue(TEXT("Cutaway covers real terrain and canyon relief"),Max-Min>80);TestTrue(TEXT("Unwrapped cutaway and globe retain the exact assembly field"),Worst<.01);
    AddInfo(FString::Printf(TEXT("Assembly preview: %d globe and %d section vertices; %.9g cm maximum field residual"),Globe.Vertices.Num(),Section.SourceSurfacePoints.Num(),Worst));return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/Paths.h"
#include "HAL/FileManager.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeDetailTest,"Catalyst.Landform.PlanetBuilder.GlobeDetail",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeDetailTest::RunTest(const FString&)
{
    FString J,E;FFileHelper::LoadFileToString(J,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/PlanetAssembly.json")));
    auto* A=NewObject<UCLPlanetRecipeAsset>();if(!A->ImportRecipeJson(J,E)){AddError(E);return false;}const auto P=FCLPlanetCompiler::Compile(A->Recipe,E);if(!P){AddError(E);return false;}
    const double Start=FPlatformTime::Seconds();const auto Coarse=FCLGlobeBuffers::Build(*P,64);const double FineStart=FPlatformTime::Seconds();const auto Fine=FCLGlobeBuffers::Build(*P);const double FineSeconds=FPlatformTime::Seconds()-FineStart,CoarseSeconds=FineStart-Start;
    TestEqual(TEXT("Detailed globe uses 512 cells on each cube face"),Fine.Vertices.Num(),6*513*513);
    TestEqual(TEXT("Sixty-four times as many triangles as the original overview"),Fine.Triangles.Num(),Coarse.Triangles.Num()*64);
    // Common source directions inside triangles, not vertices: measure the actual
    // rendered triangle planes against the authoritative field between samples.
    TArray<FVector> Directions;TArray<double> C,F;
    auto Radius=[&](const FCLGlobeBuffers& Mesh,int32 N,int32 Face,double X,double Y,const FVector& D)
    {
        const double U=(X+1)*.5*N,V=(Y+1)*.5*N;const int32 IX=FMath::Min(int32(U),N-1),IY=FMath::Min(int32(V),N-1),Row=N+1,K=Face*Row*Row+IY*Row+IX;
        const bool First=U-IX+V-IY<=1;const FVector A=Mesh.Vertices[First?K:K+1],B=Mesh.Vertices[K+Row],C=Mesh.Vertices[First?K+1:K+Row+1];
        const FVector Normal=FVector::CrossProduct(B-A,C-A);return FVector::DotProduct(A,Normal)/FVector::DotProduct(D,Normal)*P->RadiusMeters/100000;
    };
    for(int32 Face=0;Face<6;++Face)for(int32 Y=0;Y<64;++Y)for(int32 X=0;X<64;++X)
    {
        const double U=2*(X+.37)/64-1,V=2*(Y+.41)/64-1;const FVector D=FCLSphericalPatches::Direction(Face,FVector2D(U,V));Directions.Add(D);
        C.Add(Radius(Coarse,64,Face,U,V,D));F.Add(Radius(Fine,512,Face,U,V,D));
    }
    TArray<double> H;P->SampleHeightsMeters(Directions,H);double CoarseSum=0,FineSum=0,CoarseMax=0,FineMax=0;
    for(int32 I=0;I<H.Num();++I){const double Expected=P->RadiusMeters+H[I],CE=FMath::Abs(C[I]-Expected),FE=FMath::Abs(F[I]-Expected);CoarseSum+=CE*CE;FineSum+=FE*FE;CoarseMax=FMath::Max(CoarseMax,CE);FineMax=FMath::Max(FineMax,FE);}
    const double CoarseRms=FMath::Sqrt(CoarseSum/H.Num()),FineRms=FMath::Sqrt(FineSum/H.Num());
    TestTrue(TEXT("Finer globe reduces between-vertex terrain error"),FineRms<CoarseRms*.5&&FineMax<CoarseMax);
    // Matching per-face boundary vertices retain one common radial surface.
    double Seam=0;constexpr int32 Row=513;
    for(int32 Face=0;Face<6;++Face)for(int32 Edge=0;Edge<4;++Edge)for(int32 I=0;I<Row;++I)
    {
        const int32 X=Edge==0?0:Edge==1?512:I,Y=Edge==2?0:Edge==3?512:I,K=Face*Row*Row+Y*Row+X;const FVector D=Fine.SourceDirections[K];
        Seam=FMath::Max(Seam,FMath::Abs(Fine.Vertices[K].Size()-(P->RadiusMeters+P->SampleHeightMeters(D))/P->RadiusMeters*100000));
    }
    TestTrue(TEXT("Detailed face boundaries still match the exact shared field"),Seam<.01);
    const FString Report=FString::Printf(TEXT("{\"passed\":%s,\"cells_per_face\":512,\"vertices\":%d,\"triangles\":%d,\"samples\":%d,\"coarse_rms_m\":%.12g,\"fine_rms_m\":%.12g,\"coarse_max_m\":%.12g,\"fine_max_m\":%.12g,\"coarse_seconds\":%.6f,\"fine_seconds\":%.6f,\"max_boundary_field_residual_cm\":%.12g,\"maximum_sample_batch\":20480}"),HasAnyErrors()?TEXT("false"):TEXT("true"),Fine.Vertices.Num(),Fine.Triangles.Num()/3,H.Num(),CoarseRms,FineRms,CoarseMax,FineMax,CoarseSeconds,FineSeconds,Seam);
    IFileManager::Get().MakeDirectory(*(FPaths::ProjectSavedDir()/TEXT("Verification")),true);FFileHelper::SaveStringToFile(Report,*(FPaths::ProjectSavedDir()/TEXT("Verification/globe-detail.json")));
    AddInfo(Report);return true;
}
#endif


#if WITH_DEV_AUTOMATION_TESTS
#include "Slate/SceneViewport.h"
#include "RenderingThread.h"
#include "ImageUtils.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobePlacementPointerTest,"Catalyst.Landform.PlanetBuilder.RoutedPlacementHandles",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobePlacementPointerTest::RunTest(const FString&)
{
    auto Recipe=FCLPlanetCompiler::BasePlanet();FCLTerrainRegion Region;Region.Id=FGuid::NewGuid();Region.bPlacedLandform=true;Region.bSphericalMask=true;Region.TerrainTypeId=FGuid::NewGuid();Region.TerrainTypeName=TEXT("Native widget source");Region.Placement.HalfExtentDegrees=FVector2D(25,15);Recipe.TerrainRegions.Add(Region);const auto Original=Recipe;
    FString Error;const auto Plan=FCLPlanetCompiler::Compile(Recipe,Error);if(!Plan){AddError(Error);return false;}
    auto& App=FSlateApplication::Get();int32 Commits=0;
    const auto W=SNew(SCLPlanetPreview).OnPlacementCommitted(FOnCLGlobePlacementCommitted::CreateLambda([&](const auto& Target,bool Resize){++Commits;TestTrue(TEXT("Native widget commits a valid spherical placement"),FCLGlobePlacementEditing::Apply(Recipe,Target,Resize,Error));}));
    W->CreateReferenceMeshForTesting(); // Explicit isolated picking oracle.
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Native globe widget proof"))).ClientSize(FVector2D(1200,800))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,1200,800,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    const auto C=W->Client;C->Plan=Plan;C->SetViewLocation(FVector(80000,-60000,200000));C->SetViewRotation((FVector(0,0,45000)-C->GetViewLocation()).Rotation());C->StudioScene->AimLights(C->GetViewRotation());const auto B=FCLGlobeBuffers::Build(*Plan,32);CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.Colors,B.Tangents);W->SetAuthoringRecipe(Recipe);W->Select({Region.Id,false});
    FWidgetPath Actual;App.GeneratePathToWidgetUnchecked(W->ViewportWidget.ToSharedRef(),Actual,EVisibility::All);
    const auto Geometry=Actual.Widgets.Last().Geometry;TArray<FWidgetAndPointer> Arranged;for(const auto& A:Actual.Widgets.GetInternalArray())Arranged.Emplace(A,TOptional<FVirtualPointerPosition>());const FWidgetPath Path(MakeArrayView(Arranged));
    auto Screen=[&](FVector2D P){return Geometry.LocalToAbsolute(P/FVector2D(V->GetSizeXY())*Geometry.GetLocalSize());};
    auto Down=[&](FVector2D P){P=Screen(P);App.RoutePointerDownEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{EKeys::LeftMouseButton},EKeys::LeftMouseButton,0,FModifierKeysState()));};
    auto Move=[&](FVector2D A,FVector2D B){A=Screen(A);B=Screen(B);App.RoutePointerMoveEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,B,A,TSet<FKey>{EKeys::LeftMouseButton},FKey(),0,FModifierKeysState()),false);};
    auto Up=[&](FVector2D P){P=Screen(P);App.RoutePointerUpEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{},EKeys::LeftMouseButton,0,FModifierKeysState()));};
    for(auto Mode:{ECLGlobePlacementMode::Move,ECLGlobePlacementMode::Rotate,ECLGlobePlacementMode::Resize})
    {
        for(auto Axis:Mode==ECLGlobePlacementMode::Rotate?TArray<EAxisList::Type>{EAxisList::Z}:TArray<EAxisList::Type>{EAxisList::X,EAxisList::Y,EAxisList::XY})
        {
            Recipe=Original;W->SetAuthoringRecipe(Recipe);W->Select({Region.Id,false});W->SetPlacementMode(Mode);V->Invalidate();V->Draw(false);FlushRenderingCommands();
            if(Mode==ECLGlobePlacementMode::Move&&Axis==EAxisList::X){TArray<FColor> Pixels;if(V->ReadPixels(Pixels)){TArray<uint8> PNG;FImageUtils::CompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/TEXT("Verification/native-widget-move.png")));}}
            const auto Size=V->GetSizeXY();TArray<HHitProxy*> Map;V->GetHitProxyMap(FIntRect(0,0,Size.X,Size.Y),Map);FVector2D Start(-1,-1);
            for(int32 I=0;I<Map.Num();++I)if(Map[I]&&Map[I]->IsA(HWidgetAxis::StaticGetType())&&static_cast<HWidgetAxis*>(Map[I])->Axis==Axis){Start=FVector2D(I%Size.X+.5,I/Size.X+.5);break;}
            AddInfo(FString::Printf(TEXT("Native handle mode %d axis %d at %.1f / %.1f; viewport %d x %d"),int32(Mode),int32(Axis),Start.X,Start.Y,Size.X,Size.Y));
            if(!TestTrue(TEXT("Unreal renders a real HWidgetAxis hit target"),Start.X>=0))continue;
            TestTrue(TEXT("Native hit proxy is used by the actual viewport"),C->HitWidgetAxis(Start/FVector2D(Size))==Axis);
            FVector2D End=Start+FVector2D(36,-28);const int32 Before=Commits;
            if(Mode==ECLGlobePlacementMode::Move&&Axis==EAxisList::X)
            {Down(Start);Move(Start,End);App.ProcessKeyDownEvent(FKeyEvent(EKeys::Escape,FModifierKeysState(),0,false,0,0));Up(End);TestFalse(TEXT("Escape releases native widget pointer capture"),W->HasMouseCapture());TestEqual(TEXT("Escape cancels a native widget draft without a commit"),Commits,Before);TestTrue(TEXT("Cancelled native drag preserves the recipe"),FCLPlanetRecipe::StaticStruct()->CompareScriptStruct(&Recipe,&Original,0));}
            const auto Camera=C->GetViewLocation();const auto CameraRotation=C->GetViewRotation();
            Down(Start);Move(Start,End);
            W->SetRegionInspection(false); // Harmless sidebar synchronisation during a gesture.
            AddInfo(FString::Printf(TEXT("Routed actual axis %d, changed %d, commits %d"),int32(W->DragAxis),W->bPlacementMoved,Commits));
            TestTrue(TEXT("Routed native handle starts a changed draft"),W->DragAxis==Axis&&W->bPlacementMoved);
            TestEqual(TEXT("No per-move commit"),Commits,Before);TestFalse(TEXT("No per-move dense terrain work"),W->IsUpdating());
            TestTrue(TEXT("The recipe stays unchanged during a draft"),FCLPlanetRecipe::StaticStruct()->CompareScriptStruct(&Recipe,&Original,0));
            Up(End);TestEqual(TEXT("One commit for each native widget gesture"),Commits,Before+1);
            TestTrue(TEXT("Transform gestures never orbit the planet"),C->GetViewLocation()==Camera&&C->GetViewRotation()==CameraRotation);
            TestFalse(TEXT("Native gesture changes the placement"),FCLPlanetRecipe::StaticStruct()->CompareScriptStruct(&Recipe,&Original,0));
        }
    }
    W->SetPlacementMode(ECLGlobePlacementMode::Move);W->OnPreviewKeyDown(Geometry,FKeyEvent(EKeys::SpaceBar,FModifierKeysState(),0,false,0,0));TestTrue(TEXT("Space cycles to rotation"),W->PlacementMode()==ECLGlobePlacementMode::Rotate);
    W->OnPreviewKeyDown(Geometry,FKeyEvent(EKeys::R,FModifierKeysState(),0,false,0,0));TestTrue(TEXT("R selects scale"),W->PlacementMode()==ECLGlobePlacementMode::Resize);
    W->OnPreviewKeyDown(Geometry,FKeyEvent(EKeys::Escape,FModifierKeysState(),0,false,0,0));TestFalse(TEXT("Escape clears selection"),W->Selection().IsValid());
    App.ReleaseAllPointerCapture();App.RequestDestroyWindow(Window);return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeLineAntialiasTest,"Catalyst.Landform.PlanetBuilder.AntialiasedLines",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeLineAntialiasTest::RunTest(const FString&)
{
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Planet line coverage proof"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    FString Error;const auto Plan=FCLPlanetCompiler::Compile(FCLPlanetCompiler::BasePlanet(),Error);if(!Plan){AddError(Error);App.RequestDestroyWindow(Window);return false;}
    W->Client->Plan=Plan;W->Client->bPlayerLocationVisible=false;
    // A shallow diagonal in empty space isolates line edge coverage from terrain,
    // textures, temporal AA, the weather clock and the heatmap's transparency.
    W->Client->SetViewLocation(FVector(220000,0,0));W->Client->SetViewRotation(FRotator(0,180,0));W->Client->EngineShowFlags.SetAntiAliasing(false);
    FCLGlobeClient::FGeographicLine L;L.Points={FVector(120000,44000,30000),FVector(120000,15000,36000)};W->Client->GeographicLines={L};
    W->UpdateGeographicOverlay(true);W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Draw(false);FlushRenderingCommands();
    auto Images=MakeShared<TArray<TArray<FColor>>>();Images->SetNum(2);
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this,W,V,Window,Images,Pass=0,Next=FPlatformTime::Seconds()+.25,Deadline=FPlatformTime::Seconds()+30]()mutable
    {
        const double Now=FPlatformTime::Seconds();
        if(Now>Deadline){AddError(TEXT("Line material did not become ready"));FSlateApplication::Get().RequestDestroyWindow(Window);return true;}
        if(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling()){Next=Now+.25;return false;}
        if(Now<Next||W->Client->LineMaterial->IsCompiling()||W->Client->ForegroundLineMaterial->IsCompiling()||W->BuilderPointMaterial->IsCompiling())return false;
        W->Client->SetViewLocation(FVector(220000,0,0));W->Client->SetViewRotation(FRotator(0,180,0));W->Client->bSmoothLines=Pass==1;W->UpdateGeographicOverlay(true);
        for(int32 Frame=0;Frame<2;++Frame){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();}
        if(!TestTrue(TEXT("Native Metal line coverage readback"),V->ReadPixels((*Images)[Pass]))){FSlateApplication::Get().RequestDestroyWindow(Window);return true;}
        TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,(*Images)[Pass],PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/FString::Printf(TEXT("Verification/planet-lines-%s.png"),Pass?TEXT("antialiased"):TEXT("aliased"))));
        if(Pass++==0){Next=Now+.25;return false;}
        const auto Size=V->GetSizeXY();int32 Mixed[2]={},Peak[2]={};
        for(int32 Image=0;Image<2;++Image)if((*Images)[Image].Num()==Size.X*Size.Y)
        {
            TArray<int32> Coverage;const auto& Pixels=(*Images)[Image];
            // Measure the fixed diagonal against nearby empty background in the
            // same frame. The isolated region excludes axes, points and text.
            for(int32 Y=Size.Y*3/100;Y<Size.Y*3/10;++Y)for(int32 X=Size.X/20;X<Size.X*11/20;++X)
            {
                const auto C=Pixels[Y*Size.X+X],Background=Pixels[(Size.Y*35/100)*Size.X+X];
                const int32 Blue=int32(C.B)-C.R-int32(Background.B)+Background.R;Coverage.Add(Blue);Peak[Image]=FMath::Max(Peak[Image],Blue);
            }
            for(int32 Blue:Coverage)if(Blue>10&&Blue<Peak[Image]-10)++Mixed[Image];
        }
        TestTrue(TEXT("Analytic lines have fractional edge coverage"),Peak[1]>30&&Mixed[1]>Mixed[0]+20);
        AddInfo(FString::Printf(TEXT("Fractional blue edge pixels: direct %d, antialiased %d; peaks %d/%d"),Mixed[0],Mixed[1],Peak[0],Peak[1]));
        auto O=MakeShared<FCLPlanetBuilderOverlay>();O->PointSizePixels=24;O->BodyMeters.Add(FVector(W->Client->Plan->RadiusMeters,0,0));O->Colors.Add(FLinearColor::White);
        auto Layers=MakeShared<TArray<TArray<FColor>>>();Layers->SetNum(6);
        // First use of each scene component can request its vertex-factory
        // shaders. Yield engine frames after warming it, as the real toolkit does.
        ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this,W,V,Window,O,Layers,Pass=0,Prepared=false,Ready=0.,Deadline=FPlatformTime::Seconds()+30]()mutable
        {
            const double Now=FPlatformTime::Seconds();auto Close=[&]{FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
            if(Now>Deadline){AddError(TEXT("Weather layer shaders did not become ready"));return Close();}
            const double R=W->Client->Plan->RadiusMeters;
            if(!Prepared)
            {
                if(Pass==0)
                {
                    O->BodyMeters.Reset();O->Colors.Reset();FCLGlobeClient::FGeographicLine L;L.Points={FVector(120000,-20000,0),FVector(120000,20000,0)};W->Client->GeographicLines={L};W->Client->NorthPole=FVector(110000,20000,5000);W->UpdateGeographicOverlay(true);
                    TestTrue(TEXT("Geography and pole labels share the background sort layer"),W->GeographicMesh->TranslucencySortPriority<W->BuilderPoints->TranslucencySortPriority&&W->PoleLabels[0]->TranslucencySortPriority<W->BuilderPoints->TranslucencySortPriority&&W->PoleLabels[1]->TranslucencySortPriority<W->BuilderPoints->TranslucencySortPriority);
                }
                if(Pass==1)
                {
                    O->BodyMeters={FVector(R,0,0)};O->Colors={FLinearColor::White};
                    const FVector Eye=W->Client->GetViewLocation(),Centre=W->PoleLabels[0]->Bounds.Origin,P=Eye+(Centre-Eye)*1.2;
                    O->BodyMeters.Add((P-P.GetSafeNormal()*100)*(R/100000));O->Colors.Add(FLinearColor::White);
                }
                if(Pass==2)O->Segments.Add({FVector(R*1.2,-R*.2,0),FVector(R*1.2,R*.2,0),FLinearColor(.92,.96,1),1.875f,.5f});
                if(Pass==3)
                {
                    O->Colors[0]=FLinearColor(.04,.15,.8);O->Segments.Reset();
                    O->Segments.Add({FVector(R*1.2,-R*.2,0),FVector(R*1.2,R*.2,0),FLinearColor(.92,.96,1),1.875f,.5f});
                    for(double Side:{-1.,1.})O->Segments.Add({FVector(R*1.2,0,0),FVector(R*1.2,-R*.035,R*.018*Side),FLinearColor::White,2.7f,.5f});
                }
                if(Pass==4)for(auto& L:O->Segments)L.OutlinePixels=0;
                if(Pass==5){O->Colors[0]=FLinearColor::White;O->Segments.Reset();O->MeshBodyMeters={FVector(R*1.2,-R*.08,-R*.08),FVector(R*1.2,0,R*.08),FVector(R*1.2,R*.08,-R*.08)};O->MeshColors.Init(FLinearColor(.48,.012,.02),3);O->MeshIndices={0,2,1};O->ForegroundTriangleCount=1;O->bUseMeshOpacity=true;}
                W->SetBuilderOverlay(O);W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();Prepared=true;Ready=Now+.4;return false;
            }
            if(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling()){Ready=Now+.4;return false;}if(Now<Ready)return false;
            for(int32 F=0;F<3;++F){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();W->Scene->UpdateCaptureContents();V->Invalidate();V->Draw(false);FlushRenderingCommands();}
            auto& Pixels=(*Layers)[Pass];TestTrue(TEXT("Layered overlay Metal readback"),V->ReadPixels(Pixels));const auto Size=V->GetSizeXY();
            if(Pixels.Num()!=Size.X*Size.Y){AddError(TEXT("Layer capture has an unexpected size"));return Close();}
            const TCHAR* Names[]={TEXT("geography"),TEXT("ground"),TEXT("outlined-isobar"),TEXT("joined-outline"),TEXT("joined-control"),TEXT("filled-front")};TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(Size.X,Size.Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/TEXT("Verification")/(FString(TEXT("weather-layer-"))+Names[Pass]+TEXT(".png"))));
            const int32 X=Size.X/2,Y=Size.Y/2;const auto C=Pixels[Y*Size.X+X];
            AddInfo(FString::Printf(TEXT("Weather layer %s centre: %s"),Names[Pass],*C.ToString()));
            if(Pass==0||Pass==1)
            {
                FVector2D LabelPixel;TestTrue(TEXT("Scene pole label projects into the viewport"),W->Client->Project(W->PoleLabels[0]->Bounds.Origin,LabelPixel));
                const int32 LX=FMath::RoundToInt(LabelPixel.X),LY=FMath::RoundToInt(LabelPixel.Y);int32 Gold=0,White=0;
                for(int32 J=LY-8;J<=LY+8;++J)for(int32 I=LX-8;I<=LX+8;++I)if(I>=0&&J>=0&&I<Size.X&&J<Size.Y)
                {const auto P=Pixels[J*Size.X+I];Gold+=P.R>150&&P.G>60&&P.B<100;White+=P.R>=210&&FMath::Abs(int32(P.R)-P.B)<=2;}
                if(Pass==0){TestTrue(TEXT("Background geography actually renders before it is covered"),C.B>C.R+60);TestTrue(TEXT("North label keeps its geographic gold tint"),Gold>5);}
                else TestTrue(TEXT("Temperature swatch covers the physically closer pole label"),White>200&&Gold==0);
                AddInfo(FString::Printf(TEXT("Pole label pass %d: gold pixels %d, white swatch pixels %d"),Pass,Gold,White));
            }
            if(Pass==1)TestTrue(TEXT("Bright ground swatch is visible behind pressure"),C.R>=210);
            if(Pass==2)
            {
                TestTrue(TEXT("Isobar keeps its bright core"),C.R>180);int32 Rim=0;
                for(int32 J=Y-8;J<=Y+8;++J)for(int32 I=X-8;I<=X+8;++I)Rim+=(*Layers)[1][J*Size.X+I].R>=210&&Pixels[J*Size.X+I].R+12<(*Layers)[1][J*Size.X+I].R&&FMath::Abs(int32(Pixels[J*Size.X+I].R)-Pixels[J*Size.X+I].B)<=1;
                TestTrue(TEXT("Fine black isobar rim renders above a bright ground swatch"),Rim>8);AddInfo(FString::Printf(TEXT("Outlined pressure pixels above bright ground: %d"),Rim));
            }
            if(Pass==4)
            {
                int32 CorePixels=0,DarkestSeam=0;
                for(int32 J=Y-8;J<=Y+8;++J)for(int32 I=X-8;I<=X+8;++I)
                {
                    const auto Control=Pixels[J*Size.X+I],Outlined=(*Layers)[3][J*Size.X+I];
                    if(Control.R<216||Control.G<216||Control.B<216)continue;
                    ++CorePixels;DarkestSeam=FMath::Max(DarkestSeam,FMath::Max3(int32(Control.R)-Outlined.R,int32(Control.G)-Outlined.G,int32(Control.B)-Outlined.B));
                }
                TestTrue(TEXT("Joined isobar and arrow have visible white cores"),CorePixels>8);
                TestTrue(TEXT("Combined outline never draws black seams inside the white network"),DarkestSeam<=4);
                AddInfo(FString::Printf(TEXT("Combined isobar/arrow: %d white core pixels, maximum internal darkening %d/255"),CorePixels,DarkestSeam));
            }
            if(Pass==5){TestTrue(TEXT("Filled front covers the ground swatch"),C.R>C.G+50&&C.G<120);return Close();}
            ++Pass;Prepared=false;return false;
        }));
        return true;
    }));
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeLightingTest,"Catalyst.Landform.PlanetBuilder.StablePreviewLighting",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeLightingTest::RunTest(const FString&)
{
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Globe exposure orbit proof"))).ClientSize(FVector2D(640,480))[W];App.AddWindow(Window,false);Window->SlatePrepass();const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,640,480,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    auto Recipe=FCLPlanetCompiler::BasePlanet();FString Error;const auto Plan=FCLPlanetCompiler::Compile(Recipe,Error);if(!Plan){AddError(Error);App.RequestDestroyWindow(Window);return false;}
    const auto B=FCLGlobeBuffers::Build(*Plan,48);W->Client->Plan=Plan;CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.Colors,B.Tangents);
    TestTrue(TEXT("Fixed studio exposure is stable during orbit"),W->Client->ExposureSettings.bFixed&&W->Client->ExposureSettings.FixedEV100==-2);
    TestFalse(TEXT("Automatic exposure cannot flash between intermittent orbit frames"),W->Client->EngineShowFlags.EyeAdaptation);
    int32 Frames=0,WorstBackground=0,MostClipped=0,LeastTerrain=MAX_int32,DarkestCentre=255;
    for(double Latitude:{-55.,0.,55.})for(int32 Longitude=0;Longitude<360;Longitude+=30)
    {
        const double A=FMath::DegreesToRadians(double(Longitude)),P=FMath::DegreesToRadians(Latitude);const FVector Eye=FVector(FMath::Cos(A)*FMath::Cos(P),FMath::Sin(A)*FMath::Cos(P),FMath::Sin(P))*220000;
        W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());W->Scene->UpdateCaptureContents();V->Invalidate();V->Draw(false);FlushRenderingCommands();TArray<FColor> Pixels;
        if(!TestTrue(TEXT("Actual rendered orbit frame can be read"),V->ReadPixels(Pixels)))continue;
        if(Pixels.IsEmpty())continue;int32 Clipped=0;for(const auto& C:Pixels)if(C.R>250&&C.G>250&&C.B>250)++Clipped;MostClipped=FMath::Max(MostClipped,Clipped);
        const int32 BackgroundSum=int32(Pixels[0].R)+Pixels[0].G+Pixels[0].B;int32 TerrainPixels=0;for(const auto& C:Pixels)if(int32(C.R)+C.G+C.B>BackgroundSum+60)++TerrainPixels;LeastTerrain=FMath::Min(LeastTerrain,TerrainPixels);
        if(Frames==0){TArray<uint8> PNG;FImageUtils::CompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/TEXT("Verification/native-widget-lighting.png")));}
        const auto Centre=Pixels[(V->GetSizeXY().Y/2)*V->GetSizeXY().X+V->GetSizeXY().X/2];DarkestCentre=FMath::Min(DarkestCentre,int32(.2126*Centre.R+.7152*Centre.G+.0722*Centre.B));
        WorstBackground=FMath::Max(WorstBackground,int32(Pixels[0].B));++Frames;
    }
    TestEqual(TEXT("Full rendered orbit sweep completes"),Frames,36);TestTrue(TEXT("Background remains dark at every orientation"),WorstBackground<100);TestTrue(TEXT("Terrain is never broadly clipped white"),MostClipped<640*480/100);TestTrue(TEXT("Lit terrain is actually rendered at every angle"),LeastTerrain>1000);TestTrue(TEXT("Visible terrain remains legible at fixed exposure"),DarkestCentre>=55);
    AddInfo(FString::Printf(TEXT("Rendered exposure sweep: %d orientations, background blue max %d/255, clipped-white pixels max %d, lit terrain min %d, centre luminance min %d/255"),Frames,WorstBackground,MostClipped,LeastTerrain,DarkestCentre));
    // Weather uses ordinary world-fixed sunlight with a weaker opposed fill.
    W->Client->SetViewLocation(FVector(220000,0,0));W->Client->SetViewRotation(FRotator(0,180,0));int32 Luminance[2]={0,0};
    for(int32 I=0;I<2;++I)
    {
        auto O=MakeShared<FCLPlanetBuilderOverlay>();O->SunDirection=I==0?FVector::XAxisVector:-FVector::XAxisVector;W->SetBuilderOverlay(O);W->Scene->UpdateCaptureContents();V->Draw(false);FlushRenderingCommands();TArray<FColor> Pixels;
        if(TestTrue(TEXT("Rendered solar hemisphere can be read"),V->ReadPixels(Pixels))&&!Pixels.IsEmpty())
        {
            const auto C=Pixels[240*640+320];Luminance[I]=int32(.2126*C.R+.7152*C.G+.0722*C.B);
            TArray<uint8> PNG;FImageUtils::CompressImageArray(640,480,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/TEXT("Verification")/(I==0?TEXT("weather-day.png"):TEXT("weather-night.png"))));
        }
    }
    TestTrue(TEXT("Sunlit hemisphere is distinctly brighter than night"),Luminance[0]>Luminance[1]+15);TestTrue(TEXT("Night fill keeps shadowed terrain readable"),Luminance[1]>=40);
    const auto SolarDirection=W->Client->StudioScene->SunDirection;W->Client->StudioScene->AimLights(FRotator(40,90,0));TestTrue(TEXT("Camera orbit never moves the weather sun"),W->Client->StudioScene->SunDirection==SolarDirection);
    AddInfo(FString::Printf(TEXT("Solar day/night centre luminance: %d / %d"),Luminance[0],Luminance[1]));
    ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this,W,V,Window,Pass=0,Prepared=false,Ready=0.,Deadline=FPlatformTime::Seconds()+30,Day=FColor()]()mutable
    {
        const double Now=FPlatformTime::Seconds();auto Close=[&]{FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(Now>Deadline){AddError(TEXT("Swatch scene shaders did not become ready"));return Close();}
        W->Client->SetViewLocation(FVector(220000,0,0));W->Client->SetViewRotation(FRotator(0,180,0));W->UpdateBuilderPoints(true);
        if(!Prepared)
        {
            const auto& Plan=*W->Client->Plan;
            auto O=MakeShared<FCLPlanetBuilderOverlay>();O->SunDirection=Pass==0?FVector::XAxisVector:-FVector::XAxisVector;// Isolate data colour from the reference terrain; exact ground anchors are checked by the payload and native toolkit tests.
            O->BodyMeters.Add(FVector::XAxisVector*(Plan.RadiusMeters+Plan.MaximumHeightMeters+Plan.RadiusMeters*.05));O->Colors.Add(FLinearColor(.04,.35,.8));
            W->SetBuilderOverlay(O);TestTrue(TEXT("Weather terrain retains normal cast shadows"),W->Client->StudioScene->DirectionalLight->CastShadows);
            W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Draw(false);FlushRenderingCommands();Prepared=true;Ready=Now+.4;return false;
        }
        if(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling()){Ready=Now+.4;return false;}if(Now<Ready)return false;
        W->Scene->UpdateCaptureContents();for(int32 F=0;F<3;++F){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Draw(false);FlushRenderingCommands();}
        TArray<FColor> Pixels;if(!TestTrue(TEXT("Ground swatch readback succeeds"),V->ReadPixels(Pixels))||Pixels.Num()!=640*480)return Close();const auto C=Pixels[240*640+320];
        TestTrue(TEXT("Ground swatch is actually visible"),C.B>C.R+30);
        if(Pass==0){Day=C;++Pass;Prepared=false;return false;}
        const int32 Difference=FMath::Abs(int32(Day.R)-C.R)+FMath::Abs(int32(Day.G)-C.G)+FMath::Abs(int32(Day.B)-C.B);
        TestTrue(TEXT("Ground data colour is unchanged by day/night and shadows"),Difference<=3);
        AddInfo(FString::Printf(TEXT("Unlit ground swatch day/night RGB: %s / %s; difference %d"),*Day.ToString(),*C.ToString(),Difference));
        W->SetBuilderOverlay(nullptr);TestFalse(TEXT("Leaving weather restores studio lighting"),W->Client->StudioScene->SunDirection.IsSet());return Close();
    }));
    return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeGeneratedInspectionTest,"Catalyst.Landform.PlanetBuilder.GeneratedRegionInspection",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeGeneratedInspectionTest::RunTest(const FString&)
{
    FString Json,Error;FFileHelper::LoadFileToString(Json,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/GeneratedRegions.json")));
    const auto Asset=TStrongObjectPtr<UCLPlanetRecipeAsset>(NewObject<UCLPlanetRecipeAsset>());if(!Asset->ImportRecipeJson(Json,Error)){AddError(Error);return false;}
    const auto Plan=FCLPlanetCompiler::Compile(Asset->Recipe,Error);if(!Plan){AddError(Error);return false;}
    auto& App=FSlateApplication::Get();FGuid Callback;int32 Callbacks=0;
    const auto W=SNew(SCLPlanetPreview).OnRegionSelected(FOnCLGlobeRegionSelected::CreateLambda([&](FGuid Id){Callback=Id;++Callbacks;}));
    W->CreateReferenceMeshForTesting(); // Explicit isolated picking oracle.
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Generated region inspection proof"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    const auto C=W->Client;C->Plan=Plan;const auto B=FCLGlobeBuffers::Build(*Plan,96);C->RegionBoundaries=B.RegionBoundaries;C->RegionCentres=B.RegionCentres;
    TestTrue(TEXT("Compiled regions have rendered surface contours"),B.RegionBoundaries.Num()>100&&B.RegionCentres.Num()==24);
    CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.Colors,B.Tangents);
    C->SetViewLocation(Plan->GeneratedRegions->Cells[0].Centre*150000);C->SetViewRotation((-C->GetViewLocation()).Rotation());C->StudioScene->AimLights(C->GetViewRotation());W->Scene->UpdateCaptureContents();
    auto Render=[&](TArray<FColor>& Pixels){V->Invalidate();V->Draw(false);FlushRenderingCommands();return V->ReadPixels(Pixels);};
    TArray<FColor> Hidden,Visible;W->SetRegionInspection(false);Render(Hidden);Render(Hidden);W->SetRegionInspection(true);TestTrue(TEXT("Region overlay frame renders"),Render(Visible));
    int32 Changed=0;for(int32 I=0;I<FMath::Min(Hidden.Num(),Visible.Num());++I)Changed+=FMath::Abs(int32(Hidden[I].R)-Visible[I].R)+FMath::Abs(int32(Hidden[I].G)-Visible[I].G)+FMath::Abs(int32(Hidden[I].B)-Visible[I].B)>30;
    TestTrue(TEXT("Screen-space region lines are visibly different from terrain alone"),Changed>100);
    FWidgetPath Actual;App.GeneratePathToWidgetUnchecked(W->ViewportWidget.ToSharedRef(),Actual,EVisibility::All);const auto Geometry=Actual.Widgets.Last().Geometry;TArray<FWidgetAndPointer> Arranged;for(const auto& A:Actual.Widgets.GetInternalArray())Arranged.Emplace(A,TOptional<FVirtualPointerPosition>());const FWidgetPath Path(MakeArrayView(Arranged));
    const FVector2D Screen=Geometry.LocalToAbsolute(Geometry.GetLocalSize()*.5);
    App.RoutePointerDownEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,Screen,Screen,TSet<FKey>{EKeys::LeftMouseButton},EKeys::LeftMouseButton,0,FModifierKeysState()));
    App.RoutePointerUpEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,Screen,Screen,TSet<FKey>{},EKeys::LeftMouseButton,0,FModifierKeysState()));
    TestTrue(TEXT("Actual viewport click selects the compiled cell under the cursor"),W->GeneratedSelection()==Plan->GeneratedRegions->Cells[0].Id&&Callback==W->GeneratedSelection()&&Callbacks==1);
    TestFalse(TEXT("Inspecting a region schedules no terrain work"),W->IsUpdating());
    Render(Visible);TArray<uint8> PNG;FImageUtils::CompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Visible,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/TEXT("Verification/generated-region-inspection.png")));
    W->OnPreviewKeyDown(Geometry,FKeyEvent(EKeys::Escape,FModifierKeysState(),0,false,0,0));TestFalse(TEXT("Escape clears the inspected region"),W->GeneratedSelection().IsValid());
    W->SetPlacementMode(ECLGlobePlacementMode::Move);TestFalse(TEXT("Editorial tools leave region inspection"),W->IsInspectingRegions());
    AddInfo(FString::Printf(TEXT("Generated region inspection: %d surface contour segments, %d visibly changed pixels; routed surface selection passed"),B.RegionBoundaries.Num(),Changed));
    App.ReleaseAllPointerCapture();App.RequestDestroyWindow(Window);return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLSurfaceGlobeTest,"Catalyst.Landform.Surfaces.RenderedGlobe",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLSurfaceGlobeTest::RunTest(const FString&)
{
    FString Json,Error;FFileHelper::LoadFileToString(Json,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/TerrainSurfaces.json")));
    auto* Asset=NewObject<UCLPlanetRecipeAsset>();if(!Asset->ImportRecipeJson(Json,Error)){AddError(Error);return false;}const auto Plan=FCLPlanetCompiler::Compile(Asset->Recipe,Error);if(!Plan){AddError(Error);return false;}
    const auto B=FCLGlobeBuffers::Build(*Plan,48);TArray<FCLSurfaceWeights> Weights;Plan->SampleSurfaceWeights(B.SourceDirections,Weights);double Worst=0;
    for(int32 I=0;I<Weights.Num();++I){const auto W=CLPackSurfaceWeights(Weights[I]);Worst=FMath::Max(Worst,double(FMath::Abs(W.R-B.Colors[I].R)+FMath::Abs(W.G-B.Colors[I].G)+FMath::Abs(W.B-B.Colors[I].B)+FMath::Abs(W.A-B.Colors[I].A)));}
    TestTrue(TEXT("Globe packs the same final-field surface weights"),Worst<.00001);
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Terrain surface appearance proof"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();W->Client->Plan=Plan;
    W->Mesh->SetMaterial(0,CLMakeSurfacePreviewMaterial(W->Mesh.Get(),*Plan->Surfaces,true));CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.UV1,B.UV2,B.UV3,B.Colors,B.Tangents);W->SetGuides(Asset->Recipe.RadialGuides,false);
    if(GShaderCompilingManager)GShaderCompilingManager->FinishAllCompilation();
    // Let the editor publish loaded material resources and the preview scene proxy
    // before reading GPU pixels. Immediate draws can capture the fallback material.
    ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Window,V,B,Worst,Plan]
    {
    auto& App=FSlateApplication::Get();
    int32 Clipped=0,Changed=0,Earthy=0,GridPixels=0;
    for(int32 Frame=0;Frame<3;++Frame)
    {
        const FVector Eye=FVector(Frame==0?1:Frame==1?-1:0,-1,Frame==2?-1:.6).GetSafeNormal()*150000;W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());W->Scene->UpdateCaptureContents();TArray<FColor> Pixels;
        for(int32 K=0;K<3;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}if(Pixels.IsEmpty()){AddError(TEXT("No rendered surface frame"));continue;}
        TSet<uint32> Colors;for(const auto& C:Pixels){if(C.R>C.G+5&&C.G>C.B+3)++Earthy;if(C.R>250&&C.G>250&&C.B>250)++Clipped;if(C.R>40||C.G>40||C.B>50)Colors.Add(C.DWColor());}Changed=FMath::Max(Changed,Colors.Num());
        TArray<uint8> PNG;FImageUtils::CompressImageArray(800,600,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(FPaths::ProjectSavedDir()/FString::Printf(TEXT("Verification/surface-globe-%d.png"),Frame)));
        if(Frame==0)
        {
            auto* Material=CastChecked<UMaterialInstanceDynamic>(W->Mesh->GetMaterial(0));Material->SetVectorParameterValue(TEXT("CLGrid"),FLinearColor(0,10,0,0));TArray<FColor> WithoutGrid;
            for(int32 K=0;K<3;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(WithoutGrid);}
            for(int32 I=0;I<FMath::Min(Pixels.Num(),WithoutGrid.Num());++I)if(FMath::Abs(int32(Pixels[I].R)-WithoutGrid[I].R)+FMath::Abs(int32(Pixels[I].G)-WithoutGrid[I].G)+FMath::Abs(int32(Pixels[I].B)-WithoutGrid[I].B)>30)++GridPixels;
            Material->SetVectorParameterValue(TEXT("CLGrid"),FLinearColor(1,10,0,0));
        }
    }
    TestTrue(TEXT("Geographic grid is visibly rendered on the terrain"),GridPixels>400);TestTrue(TEXT("Shared surface material actually renders tonal detail"),Changed>1000);TestTrue(TEXT("Soil and scree render their authored warm colors instead of the default grey material"),Earthy>1000);TestTrue(TEXT("Surface orbit frames retain stable exposure"),Clipped<3*800*600/100);
    AddInfo(FString::Printf(TEXT("Surface globe: %d vertices, %.9g weight disagreement, %d distinct lit colors, %d clipped pixels, %d grid pixels in 3 frames"),B.Vertices.Num(),Worst,Changed,Clipped,GridPixels));
    // VPP chunk LODs scale their local mesh coordinates. The native shader must
    // preserve physical texture size when the same world-space mesh is rescaled.
    auto* Native=UMaterialInstanceDynamic::Create(Plan->Surfaces->Owner->Library.Entries[0].SurfaceType->Material,W->Mesh.Get());
    Native->SetVectorParameterValue(TEXT("CLGrid"),FLinearColor(0,10,0,0));W->Mesh->SetMaterial(0,Native);
    ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Window,V,B]
    {
        auto Before=MakeShared<TArray<FColor>>();
        for(int32 K=0;K<3;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(*Before);}
        auto Vertices=B.Vertices;for(auto& P:Vertices)P/=25;
        W->Mesh->SetWorldScale3D(FVector(25));CLSetPreviewMesh(*W->Mesh.Get(),Vertices,B.Triangles,B.Normals,B.UV,B.UV1,B.UV2,B.UV3,B.Colors,B.Tangents);
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Window,V,Before]
        {
            TArray<FColor> After;
            for(int32 K=0;K<3;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(After);}
            double Difference=0;const int32 Count=FMath::Min(Before->Num(),After.Num());
            for(int32 I=0;I<Count;++I)Difference+=FMath::Abs(int32((*Before)[I].R)-After[I].R)+FMath::Abs(int32((*Before)[I].G)-After[I].G)+FMath::Abs(int32((*Before)[I].B)-After[I].B);
            const double Mean=Count?Difference/(Count*3):255;
            TestTrue(TEXT("Native artwork preserves metre scale across 25x chunk transforms"),Count==800*600&&Mean<3);
            AddInfo(FString::Printf(TEXT("Native scan projection: 1x versus 25x equivalent world mesh, mean RGB difference %.6f / 255"),Mean));
            FSlateApplication::Get().RequestDestroyWindow(Window);
        },.3f));
    },.3f));
    },.5f));return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLPlayerLocationMarkerTest,"Catalyst.Landform.PlanetBuilder.PlayerLocationMarker",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLPlayerLocationMarkerTest::RunTest(const FString&)
{
    int32 Launches=0;auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview).OnWalkRequested(FSimpleDelegate::CreateLambda([&]{++Launches;}));W->CreateReferenceMeshForTesting();const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Player location marker"))).ClientSize(FVector2D(640,480))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,640,480,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    auto R=FCLPlanetCompiler::BasePlanet();R.RadiusMeters=1000;R.BaseSurfaceNormalized=.5;R.NoiseLayers.Reset();FString Error;const auto Plan=FCLPlanetCompiler::Compile(R,Error);
    if(!Plan){AddError(Error);App.RequestDestroyWindow(Window);return false;}
    W->Client->Plan=Plan;const auto B=FCLGlobeBuffers::Build(*Plan,8);CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.Colors,B.Tangents);
    W->Client->SetViewLocation(FVector(0,0,220000));W->Client->SetViewRotation(FRotator(-90,0,0));V->Invalidate();V->Draw(false);FlushRenderingCommands();
    FWidgetPath Actual;App.GeneratePathToWidgetUnchecked(W->ViewportWidget.ToSharedRef(),Actual,EVisibility::All);const auto G=Actual.Widgets.Last().Geometry;
    TArray<FWidgetAndPointer> Arranged;for(const auto& A:Actual.Widgets.GetInternalArray())Arranged.Emplace(A,TOptional<FVirtualPointerPosition>());const FWidgetPath Path(MakeArrayView(Arranged));
    auto Screen=[&](FVector2D P){return G.LocalToAbsolute(P);};
    auto Down=[&](FVector2D P){P=Screen(P);App.RoutePointerDownEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{EKeys::LeftMouseButton},EKeys::LeftMouseButton,0,FModifierKeysState()));};
    auto Move=[&](FVector2D A,FVector2D B){A=Screen(A);B=Screen(B);App.RoutePointerMoveEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,B,A,TSet<FKey>{EKeys::LeftMouseButton},FKey(),0,FModifierKeysState()),false);};
    auto Up=[&](FVector2D P){P=Screen(P);App.RoutePointerUpEvent(Path,FPointerEvent(FSlateApplication::CursorPointerIndex,P,P,TSet<FKey>{},EKeys::LeftMouseButton,0,FModifierKeysState()));};
    FVector2D Pixel;TestTrue(TEXT("Visible by default"),W->IsPlayerLocationVisible());TestTrue(TEXT("Starts at north pole"),W->WalkLocation()==FVector::ZAxisVector);TestTrue(TEXT("Marker projects"),W->Client->PlayerMarkerPosition(Pixel));
    const FVector2D Centre=(Pixel-FVector2D(W->Client->ViewRect.Min))/FVector2D(W->Client->ViewRect.Size())*G.GetLocalSize(),End=Centre+FVector2D(45,15);
    AddInfo(FString::Printf(TEXT("Marker %s; routed viewport %s; cached outer %s"),*Centre.ToString(),*G.GetLocalSize().ToString(),*W->GetCachedGeometry().GetLocalSize().ToString()));
    Down(Centre);TestTrue(TEXT("Icon press is owned by marker"),W->bPlayerPress);Up(Centre);TestEqual(TEXT("Icon click launches once"),Launches,1);
    const auto Nav=W->Client->Navigation;Down(Centre);Move(Centre,End);TestTrue(TEXT("Dragging owns capture"),W->HasMouseCapture());Up(End);
    TestEqual(TEXT("Drag never launches"),Launches,1);TestFalse(TEXT("Drag moves body-space location"),W->WalkLocation().Equals(FVector::ZAxisVector,.001));TestTrue(TEXT("Unit direction"),FMath::IsNearlyEqual(W->WalkLocation().Size(),1.,1.e-9));TestEqual(TEXT("Drag does not orbit"),W->Client->Navigation.Yaw,Nav.Yaw);
    const FVector Moved=W->WalkLocation();Down(FVector2D(2,2));Up(FVector2D(2,2));TestTrue(TEXT("Empty-space click retains marker"),W->WalkLocation()==Moved);
    W->SetWalkLocation(FVector::ZAxisVector);Down(Centre);Move(Centre,End);W->OnPreviewKeyDown(G,FKeyEvent(EKeys::Escape,FModifierKeysState(),0,false,0,0));TestTrue(TEXT("Esc restores drag start"),W->WalkLocation()==FVector::ZAxisVector);Up(End);TestEqual(TEXT("Cancel does not launch"),Launches,1);
    W->SetPlayerLocationVisible(false);TestFalse(TEXT("Checkbox hides marker and hit target"),W->Client->PlayerMarkerPosition(Pixel));Down(Centre);Up(Centre);TestEqual(TEXT("Hidden icon cannot launch"),Launches,1);W->SetPlayerLocationVisible(true);
    W->SetWalkLocation(-FVector::ZAxisVector);bool Back=false;TestTrue(TEXT("Far-side location remains discoverable"),W->Client->PlayerMarkerPosition(Pixel,&Back)&&Back);W->SetWalkLocation(FVector::ZeroVector);TestTrue(TEXT("Invalid input retains location"),W->WalkLocation()==-FVector::ZAxisVector);
    TestFalse(TEXT("Location edits do not rebuild terrain"),W->IsUpdating());App.RequestDestroyWindow(Window);return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobeOceanTest,"Catalyst.Landform.PlanetBuilder.DisplayOcean",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobeOceanTest::RunTest(const FString&)
{
    auto R=FCLPlanetCompiler::ContinentalBase();const auto Original=R;
    const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();W->SetGuides(R.RadialGuides,true);
    TestFalse(TEXT("Ocean starts hidden"),W->IsOceanVisible()||W->Ocean->IsVisible());
    W->SetOceanVisible(true);const auto* G=R.RadialGuides.Guides.FindByPredicate([](const auto& V){return V.Name==TEXT("OceanHeight");});
    if(!TestNotNull(TEXT("Fixture has OceanHeight"),G))return false;
    TestTrue(TEXT("Display ocean is visible"),W->Ocean->IsVisible());
    TestTrue(TEXT("Ocean radius follows normalized guide"),FMath::IsNearlyEqual(W->Ocean->GetComponentScale().X*50,G->NormalizedHeight*100000,1.e-6));
    auto Guides=R.RadialGuides;Guides.Guides.FindByPredicate([](const auto& V){return V.Name==TEXT("OceanHeight");})->NormalizedHeight=.47;W->SetGuides(Guides,false);
    TestTrue(TEXT("Hidden guide rings still update ocean geometry"),FMath::IsNearlyEqual(W->Ocean->GetComponentScale().X*50,47000.,1.e-6));
    Guides.Guides.RemoveAll([](const auto& V){return V.Name==TEXT("OceanHeight");});W->SetGuides(Guides,true);
    TestFalse(TEXT("Missing guide suppresses ocean"),W->Ocean->IsVisible());
    TestEqual(TEXT("Ocean has no collision"),W->Ocean->GetCollisionEnabled(),ECollisionEnabled::NoCollision);
    TestTrue(TEXT("Ocean does not alter recipe"),FCLPlanetRecipe::StaticStruct()->CompareScriptStruct(&R,&Original,0));
    return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGeologyRenderedTest,"Catalyst.Landform.PlanetLayers.RenderedRangeAndOcean",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGeologyRenderedTest::RunTest(const FString&)
{
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Calibrated geology"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    FString Json,Error;TStrongObjectPtr<UCLPlanetRecipeAsset> Source(NewObject<UCLPlanetRecipeAsset>());
    FFileHelper::LoadFileToString(Json,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/TEXT("Examples/GuidedGeology.json")));
    if(!Source->ImportRecipeJson(Json,Error)){AddError(Error);App.RequestDestroyWindow(Window);return false;}
    auto Base=Source->Recipe;Base.Continents.bOverrideExtent=false;Base.Continents.bOverrideRelief=false;Base.Tectonics.bOverrideMotion=false;Base.Tectonics.bOverrideRelief=false;
    const FString Folder=FPaths::ProjectSavedDir()/TEXT("Verification/planet-tuning-frames");IFileManager::Get().MakeDirectory(*Folder,true);
    auto Plans=MakeShared<TArray<TSharedPtr<const FCLCompiledPlanetRecipe>>>();auto Buffers=MakeShared<TArray<FCLGlobeBuffers>>();
    for(int32 I=0;I<6;++I)
    {
        auto R=Base;const double Position=I==0?0:I==1?.5:1.;R.Continents.ApplyProgression(Position);R.Tectonics.ApplyProgression(Position);
        if(I==3)R.Continents.Seed=529;if(I==4)R.Tectonics.Seed=817;
        const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P||!P->Surfaces){AddError(Error);App.RequestDestroyWindow(Window);return false;}
        Plans->Add(P);Buffers->Add(FCLGlobeBuffers::Build(*P,128));
    }
    FVector EyeDirection=FVector(1,-1,.65).GetSafeNormal();double Best=1.e9;
    const auto* OceanGuide=Base.RadialGuides.Guides.FindByPredicate([](const auto& G){return G.Name==TEXT("OceanHeight");});
    for(int32 K=0;OceanGuide&&K<256;++K)
    {
        const double Z=1-2*(K+.5)/256.,A=K*2.399963229728653;const FVector D(FMath::Cos(A)*FMath::Sqrt(1-Z*Z),FMath::Sin(A)*FMath::Sqrt(1-Z*Z),Z);
        const double Distance=FMath::Abs((*Plans)[2]->SampleHeightMeters(D)-(OceanGuide->NormalizedHeight-1)*Base.RadiusMeters);
        if(Distance<Best){Best=Distance;EyeDirection=D;}
    }
    auto Intense=MakeShared<TArray<FColor>>();auto Differences=MakeShared<TArray<double>>();Differences->Init(0,3);
    for(int32 I=0;I<6;++I)
    {
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([W,Plans,Buffers,Base,EyeDirection,I]
        {
            const auto& P=(*Plans)[I];const auto& B=(*Buffers)[I];W->Client->Plan=P;
            W->Mesh->SetMaterial(0,CLMakeSurfacePreviewMaterial(W->Mesh.Get(),*P->Surfaces,true));
            CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.UV1,B.UV2,B.UV3,B.Colors,B.Tangents);
            W->SetGuides(Base.RadialGuides,false);W->SetOceanVisible(I==5);
            const FVector Eye=EyeDirection*135000;W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());
        },.05f));
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Window,V,Folder,I,Intense,Differences]
        {
            // Visibility/render-state changes need an editor frame before readback.
            if(GShaderCompilingManager)GShaderCompilingManager->FinishAllCompilation();W->Scene->UpdateCaptureContents();TArray<FColor> Pixels;
            for(int32 K=0;K<5;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
            TestEqual(TEXT("Rendered tuning frame exists"),Pixels.Num(),800*600);
            if(I==2)*Intense=Pixels;
            if(I>=3)for(int32 K=0;K<Pixels.Num()&&K<Intense->Num();++K)
                (*Differences)[I-3]+=FMath::Abs(int32(Pixels[K].R)-(*Intense)[K].R)+FMath::Abs(int32(Pixels[K].G)-(*Intense)[K].G)+FMath::Abs(int32(Pixels[K].B)-(*Intense)[K].B);
            TArray<uint8> PNG;FImageUtils::CompressImageArray(800,600,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(Folder/FString::Printf(TEXT("globe-%d.png"),I)));
            if(I==5)
            {
                TestTrue(TEXT("Continental variation changes rendered globe"),(*Differences)[0]/(800*600*3)>.2);
                TestTrue(TEXT("Tectonic variation changes rendered globe"),(*Differences)[1]/(800*600*3)>.2);
                TestTrue(TEXT("Ocean is visibly rendered over terrain"),(*Differences)[2]/(800*600*3)>1);
                int32 Blue=0;for(int32 K=0;K<Pixels.Num()&&K<Intense->Num();++K)Blue+=(int32(Pixels[K].B)-Pixels[K].R)-(int32((*Intense)[K].B)-(*Intense)[K].R)>10;
                TestTrue(TEXT("Glass is visibly blue rather than a neutral overlay"),Blue>1000);
                AddInfo(FString::Printf(TEXT("Rendered mean differences: continents %.3f, tectonics %.3f, ocean %.3f"),(*Differences)[0]/(800*600*3),(*Differences)[1]/(800*600*3),(*Differences)[2]/(800*600*3)));
                FSlateApplication::Get().RequestDestroyWindow(Window);
            }
        },.2f));
    }
    return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
namespace
{
class FCLGlobeAwait : public IAutomationLatentCommand
{
    TFunction<bool()> Check;
public:
    explicit FCLGlobeAwait(TFunction<bool()> In):Check(MoveTemp(In)){}
    virtual bool Update() override{return Check();}
};
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLGlobePublicationTest,"Catalyst.Landform.PlanetLayers.VariationPublication",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLGlobePublicationTest::RunTest(const FString&)
{
    auto R=FCLPlanetCompiler::BasePlanet();R.SeparateGeologyLayers();R.Continents.bEnabled=true;R.Tectonics.bEnabled=true;R.Tectonics.AlgorithmVersion=2;
    FString Error;const auto Initial=FCLPlanetCompiler::Compile(R,Error);R.Continents.Seed=817;const auto Changed=FCLPlanetCompiler::Compile(R,Error);
    if(!Initial||!Changed){AddError(Error);return false;}
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).ClientSize(FVector2D(640,480))[W];FSlateApplication::Get().AddWindow(Window,false);Window->SlatePrepass();W->Rebuild(Initial);
    auto Owner=MakeShared<uint32>(0);auto Runtime=MakeShared<const void*>(nullptr);auto Phase=MakeShared<int32>(0);auto Before=MakeShared<uint64>(0);auto Started=MakeShared<double>(FPlatformTime::Seconds());
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,Initial,Changed,Phase,Before,Started,Owner,Runtime]
    {
        W->Pump();
        auto Close=[&]{FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(FPlatformTime::Seconds()-*Started>30){AddError(FString::Printf(TEXT("Globe variation failed to publish/refine within 30 seconds; phase %d, builds %llu"),*Phase,W->PublishedBuilds()));return Close();}
        if(*Phase==0)
        {
            if(W->IsUpdating())return false;
            TestTrue(TEXT("Initial plan is displayed"),W->Client->Plan==Initial);*Owner=W->NativePreview->WorldIdentity();*Runtime=W->NativePreview->RuntimeIdentity();*Before=W->PublishedBuilds();W->Rebuild(Changed);W->Rebuild(Initial);W->Rebuild(Changed);*Started=FPlatformTime::Seconds();*Phase=1;return false;
        }
        if(W->IsUpdating())return false;
        TestTrue(TEXT("Latest coalesced variation publishes through VPP"),W->PublishedBuilds()>*Before);
        TestTrue(TEXT("Newest variation owns the displayed plan"),W->Client->Plan==Changed);
        TestFalse(TEXT("Variation finishes at full quality"),W->HasDraftMesh());
        TestTrue(TEXT("Native VPP renders the accepted variation"),W->NativePreview&&W->NativePreview->PublishedPlan()==Changed&&W->NativePreview->UsesNativePresentation());
        TestTrue(TEXT("No application terrain mesh is constructed"),!W->Mesh);
        TestEqual(TEXT("Recipe changes retain the native world"),W->NativePreview->WorldIdentity(),*Owner);
        TestTrue(TEXT("Recipe changes retain the native runtime"),W->NativePreview->RuntimeIdentity()==*Runtime);
        AddInfo(W->NativePreview->Status());return Close();
    }));return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLNativePreviewRadiiTest,"Catalyst.Landform.NativeGeneration.NativePreviewRadii",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLNativePreviewRadiiTest::RunTest(const FString&)
{
    TArray<TSharedPtr<const FCLCompiledPlanetRecipe>> Plans;FString Error;
    for(double Radius:{100.,1000.,6371000.})
    {auto R=FCLPlanetCompiler::BasePlanet();R.SchemaVersion=17;R.RadiusMeters=Radius;R.SurfaceStack=FCLSurfaceStack::MakeDefault();R.SurfaceStack.Layers.Reset();const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P){AddError(Error);return false;}Plans.Add(P);}
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).ClientSize(FVector2D(640,480))[W];
    FSlateApplication::Get().AddWindow(Window,false);Window->SlatePrepass();W->Rebuild(Plans[0]);
    auto Phase=MakeShared<int32>(0);auto Owner=MakeShared<uint32>(0);auto Runtime=MakeShared<const void*>(nullptr);auto Started=MakeShared<double>(FPlatformTime::Seconds());
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,Plans,Phase,Owner,Runtime,Started]
    {
        W->Pump();auto Close=[&]{FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(FPlatformTime::Seconds()-*Started>30){AddError(W->NativePreviewStatus());return Close();}
        if(W->IsUpdating())return false;
        const auto& Preview=*W->NativePreview;TestTrue(TEXT("VPP presents the accepted radius"),Preview.UsesNativePresentation()&&Preview.PublishedPlan()==Plans[*Phase]);
        TestTrue(TEXT("No custom terrain presenter"),!W->Mesh);
        FString MaterialError;TestTrue(TEXT("Native globe mapping follows each radius edit"),Preview.CheckMaterialCoordinates(MaterialError));AddInfo(MaterialError);
        if(*Phase==0){*Owner=Preview.WorldIdentity();*Runtime=Preview.RuntimeIdentity();}
        else {TestEqual(TEXT("Radius edit retains native world"),Preview.WorldIdentity(),*Owner);TestTrue(TEXT("Radius edit retains native runtime"),Preview.RuntimeIdentity()==*Runtime);}
        double Worst=0;for(const auto& P:Preview.Published().Vertices)Worst=FMath::Max(Worst,FMath::Abs(P.Length()-45000.));
        AddInfo(FString::Printf(TEXT("Radius %.0f m: %d native vertices, normalized sphere residual %.6f cm"),Plans[*Phase]->RadiusMeters,Preview.Published().Vertices.Num(),Worst));
        TestTrue(TEXT("Native normalized sphere stays within one 50 cm preview voxel"),Preview.Published().Vertices.Num()>0&&Worst<=50);
        if(++*Phase==Plans.Num())return Close();W->Rebuild(Plans[*Phase]);*Started=FPlatformTime::Seconds();return false;
    }));return true;
}

#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLPreviewPrecisionTest,"Catalyst.Landform.Surfaces.LargeRadiusPreviewPrecision",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLPreviewPrecisionTest::RunTest(const FString&)
{
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Preview coordinate precision"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    const FString Folder=FPaths::ProjectSavedDir()/TEXT("Verification/preview-precision");IFileManager::Get().MakeDirectory(*Folder,true);
    auto Buffers=MakeShared<TArray<FCLGlobeBuffers>>();auto Plans=MakeShared<TArray<TSharedPtr<const FCLCompiledPlanetRecipe>>>();
    FString Error;
    for(double Radius:{1000.,10000.,6371000.})
    {
        auto R=FCLPlanetCompiler::BasePlanet();R.SchemaVersion=17;R.RadiusMeters=Radius;R.BaseSurfaceNormalized=.75;R.SurfaceStack=FCLSurfaceStack::MakeDefault();
        const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P){AddError(Error);App.RequestDestroyWindow(Window);return false;}
        Plans->Add(P);Buffers->Add(FCLGlobeBuffers::Build(*P,64));
    }
    auto GoldCounts=MakeShared<TArray<int32>>();GoldCounts->Init(0,4);
    for(int32 Case=0;Case<4;++Case)
    {
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Plans,Buffers,Case]
        {
            const int32 Index=FMath::Max(0,Case-1);const auto P=(*Plans)[Index];auto B=(*Buffers)[Index];
            if(Case==0)
            {
                // Reproduce the old PMC GPU conversion, now deliberately injected
                // into the full-precision renderer as a before/after control.
                for(auto& UV:B.UV){UV.X=FFloat16(float(UV.X)).GetFloat();UV.Y=FFloat16(float(UV.Y)).GetFloat();}
                for(auto& UV:B.UV1)UV.X=FFloat16(float(UV.X)).GetFloat();
            }
            W->Client->Plan=P;auto* Material=CastChecked<UMaterialInstanceDynamic>(CLMakeSurfacePreviewMaterial(W->Mesh.Get(),*P->Surfaces,true));
            for(int32 I=0;I<8;++I)
            {
                Material->SetVectorParameterValue(FName(*FString::Printf(TEXT("CLTextureDetail%d"),I)),FLinearColor(270,0,0,0));
                Material->SetVectorParameterValue(FName(*FString::Printf(TEXT("CLTint%d"),I)),FLinearColor(.5,.5,.5,.95));
                Material->SetVectorParameterValue(FName(*FString::Printf(TEXT("CLDetail%d"),I)),FLinearColor(12,0,0,0));
            }
            W->Mesh->SetMaterial(0,Material);CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.UV1,B.UV2,B.UV3,B.Colors,B.Tangents);
            W->SetGuides({},false);W->SetOceanVisible(false);
            const FVector Eye=FVector(1,-1,.6).GetSafeNormal()*165000;W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());
            if(Case>0)
            {
                const auto* UV=W->Mesh->GetMesh()->Attributes()->GetUVLayer(0);double Worst=0;
                for(int32 I=0;I<B.UV.Num();++I){const auto Actual=UV->GetElement(I);Worst=FMath::Max(Worst,FVector2D::Distance(FVector2D(Actual),B.UV[I]));TestTrue(TEXT("Large source attributes remain finite"),FMath::IsFinite(Actual.X)&&FMath::IsFinite(Actual.Y));}
                TestTrue(TEXT("Source channels retain float32 precision"),Worst<P->RadiusMeters*100*1.e-7);
                AddInfo(FString::Printf(TEXT("Radius %.0f m: maximum UV0 upload rounding %.6g cm"),P->RadiusMeters,Worst));
            }
        },.1f));
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,V,Window,Folder,GoldCounts,Case]
        {
            if(GShaderCompilingManager)GShaderCompilingManager->FinishAllCompilation();W->Scene->UpdateCaptureContents();
            auto Render=[&](TArray<FColor>& Pixels){for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}};
            TArray<FColor> WithGrid,WithoutGrid;Render(WithGrid);TestEqual(TEXT("Precision proof renders GPU pixels"),WithGrid.Num(),800*600);
            auto* Material=CastChecked<UMaterialInstanceDynamic>(W->Mesh->GetMaterial(0));Material->SetVectorParameterValue(TEXT("CLGrid"),FLinearColor(0,10,0,0));Render(WithoutGrid);
            int32 Gold=0;for(int32 I=0;I<WithGrid.Num()&&I<WithoutGrid.Num();++I)
            {const auto C=WithGrid[I],B=WithoutGrid[I];Gold+=int32(C.B)<int32(B.B)-10&&int32(C.R)>int32(C.B)+35&&int32(C.G)>int32(C.B)+20;}
            (*GoldCounts)[Case]=Gold;
            TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(800,600,WithGrid,PNG);FFileHelper::SaveArrayToFile(PNG,*(Folder/FString::Printf(TEXT("globe-%d.png"),Case)));
            AddInfo(FString::Printf(TEXT("Precision case %d: gold overlay pixels %d"),Case,Gold));
            if(Case>0)TestTrue(TEXT("Only a narrow gold equator is rendered"),Gold>100&&Gold<800*600*.03);
            if(Case==3)
            {
                TestTrue(TEXT("Old half-precision control reproduces giant yellow patches"),(*GoldCounts)[0]>(*GoldCounts)[1]*4);
                FSlateApplication::Get().RequestDestroyWindow(Window);
            }
        },.15f));
    }
    return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLTectonicRenderedPortfolioTest,"Catalyst.Landform.TectonicCharacter.RenderedPortfolio",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLTectonicRenderedPortfolioTest::RunTest(const FString&)
{
    FString Json,Error;const auto Plugin=IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"));
    TStrongObjectPtr<UCLPlanetRecipeAsset> Source(NewObject<UCLPlanetRecipeAsset>());
    if(!FFileHelper::LoadFileToString(Json,*(Plugin->GetBaseDir()/TEXT("Examples/TectonicCharacter.json")))||!Source->ImportRecipeJson(Json,Error))
    {AddError(Error);return false;}
    const double Positions[]={0,.08,.18,.36,.45,.65,.85,1};
    auto& App=FSlateApplication::Get();const auto W=SNew(SCLPlanetPreview);W->CreateReferenceMeshForTesting();
    const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Tectonic character portfolio"))).ClientSize(FVector2D(800,600))[W];App.AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    const FString Folder=FPaths::ProjectSavedDir()/TEXT("Verification/tectonic-character/frames-final");IFileManager::Get().MakeDirectory(*Folder,true);
    auto Plans=MakeShared<TArray<TSharedPtr<const FCLCompiledPlanetRecipe>>>();auto Buffers=MakeShared<TArray<FCLGlobeBuffers>>();
    for(int32 Group=0;Group<4;++Group)for(const double Position:Positions)
    {
        auto R=Source->Recipe;
        if(Group>0)R.Tectonics.ApplyProgression(Position);
        if(Group==2){R.Continents.bEnabled=true;R.Continents.ApplyProgression(.55);}
        if(Group==3)R.Tectonics.Seed+=817;
        if(Group==1&&FMath::IsNearlyEqual(Position,.45))
        {
            R.Name=TEXT("Tectonic character");R.RadialGuides.Id=FGuid(0x434C5443,0,0,1);R.RadialGuides.Name=TEXT("Character review guides");Source->Recipe=R;FString Review;
            if(!Source->ExportJsonString(Review,Error)){AddError(Error);App.RequestDestroyWindow(Window);return false;}
            FFileHelper::SaveStringToFile(Review,*(FPaths::ProjectSavedDir()/TEXT("Verification/tectonic-character/review.json")));
        }
        const auto P=FCLPlanetCompiler::Compile(R,Error);
        if(!P||!P->Surfaces){AddError(Error);App.RequestDestroyWindow(Window);return false;}
        const int32 Resolution=Group==1&&Position>=.75?384:128;
        Plans->Add(P);Buffers->Add(FCLGlobeBuffers::Build(*P,Resolution));
    }
    auto Previous=MakeShared<TArray<FColor>>();auto Differences=MakeShared<FString>(TEXT("group,step,angle,mean_pixel_difference\n"));
    for(int32 I=0;I<Plans->Num();++I)for(int32 Angle=0;Angle<2;++Angle)
    {
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([W,Plans,Buffers,I,Angle]
        {
            const auto& P=(*Plans)[I];const auto& B=(*Buffers)[I];W->Client->Plan=P;
            auto* Material=CastChecked<UMaterialInstanceDynamic>(CLMakeSurfacePreviewMaterial(W->Mesh.Get(),*P->Surfaces,true));
            Material->SetVectorParameterValue(TEXT("CLGrid"),FLinearColor(0,10,0,0));W->Mesh->SetMaterial(0,Material);
            CLSetPreviewMesh(*W->Mesh.Get(),B.Vertices,B.Triangles,B.Normals,B.UV,B.UV1,B.UV2,B.UV3,B.Colors,B.Tangents);
            W->SetGuides({},false);W->SetOceanVisible(false);
            const FVector Eye=(Angle==0?FVector(1,-1,.65):FVector(-1,.4,.35)).GetSafeNormal()*220000;
            W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());
        },.025f));
        ADD_LATENT_AUTOMATION_COMMAND(FDelayedFunctionLatentCommand([this,W,Window,V,Folder,Plans,I,Angle,Previous,Differences]
        {
            if(GShaderCompilingManager)GShaderCompilingManager->FinishAllCompilation();W->Scene->UpdateCaptureContents();TArray<FColor> Pixels;
            for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
            TestEqual(TEXT("Portfolio frame renders fully"),Pixels.Num(),800*600);
            const int32 Group=I/8,Step=I%8;
            if(Angle==0)
            {
                double Difference=0;
                if(Step>0&&Previous->Num()==Pixels.Num())for(int32 K=0;K<Pixels.Num();++K)
                    Difference+=FMath::Abs(int32(Pixels[K].R)-(*Previous)[K].R)+FMath::Abs(int32(Pixels[K].G)-(*Previous)[K].G)+FMath::Abs(int32(Pixels[K].B)-(*Previous)[K].B);
                Difference/=800*600*3;
                *Differences+=FString::Printf(TEXT("%d,%d,%d,%.6f\n"),Group,Step,Angle,Difference);
                if(Group>0&&Step>0)TestTrue(TEXT("Every reviewed new-profile interval visibly changes the rendered planet"),Difference>.2);
                *Previous=Pixels;
            }
            const TCHAR* Names[]={TEXT("reference"),TEXT("v6"),TEXT("v6-continents"),TEXT("v6-variation")};
            TArray<uint8> PNG;FImageUtils::CompressImageArray(800,600,Pixels,PNG);
            FFileHelper::SaveArrayToFile(PNG,*(Folder/FString::Printf(TEXT("%s-%d-%d.png"),Names[Group],Step,Angle)));
            if(Group==1&&Step==7&&Angle==0)
            {
                auto* Original=W->Mesh->GetMaterial(0);
                auto* Clay=LoadObject<UMaterialInterface>(nullptr,TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
                if(TestNotNull(TEXT("Neutral material is available for geometric review"),Clay))
                {
                    W->Mesh->SetMaterial(0,Clay);TArray<FColor> Neutral;
                    for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Neutral);}
                    FImageUtils::CompressImageArray(800,600,Neutral,PNG);FFileHelper::SaveArrayToFile(PNG,*(Folder/TEXT("v6-100-neutral.png")));
                    W->Mesh->SetMaterial(0,Original);
                }
            }
            if(I==Plans->Num()-1&&Angle==1)
            {
                FFileHelper::SaveStringToFile(*Differences,*(Folder/TEXT("differences.csv")));
                FSlateApplication::Get().RequestDestroyWindow(Window);
            }
        },.10f));
    }
    return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLContinentalRenderedPortfolioTest,"Catalyst.Landform.ContinentalCharacter.NativeRenderedPortfolio",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLContinentalRenderedPortfolioTest::RunTest(const FString&)
{
    FString Json,Error;const auto Plugin=IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"));
    TStrongObjectPtr<UCLPlanetRecipeAsset> Source(NewObject<UCLPlanetRecipeAsset>());
    if(!FFileHelper::LoadFileToString(Json,*(Plugin->GetBaseDir()/TEXT("Examples/ContinentalCharacter.json")))||!Source->ImportRecipeJson(Json,Error))
    {AddError(Error);return false;}
    const double Positions[]={0,.08,.18,.36,.60,.74,.9,1};
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Native continental character review"))).ClientSize(FVector2D(800,600))[W];FSlateApplication::Get().AddWindow(Window,false);Window->SlatePrepass();
    const auto V=W->GetSceneViewport();V->UpdateViewportRHI(false,800,600,EWindowMode::Windowed,PF_Unknown);FlushRenderingCommands();
    const FString Folder=FPaths::ProjectSavedDir()/TEXT("Verification/continental-character/frames");IFileManager::Get().MakeDirectory(*Folder,true);
    auto Plans=MakeShared<TArray<TSharedPtr<const FCLCompiledPlanetRecipe>>>();
    for(int32 Group=0;Group<5;++Group)for(const double Position:Positions)
    {
        auto R=Source->Recipe;
        if(Group>0)
        {
            R.Continents.ApplyProgression(Position);R.Tectonics.bEnabled=Group!=1;R.Tectonics.ApplyProgression(Group==3?.85:.45);
            if(Group>=3)R.Seed=Group==3?817:529;
        }
        if(Group==2&&FMath::IsNearlyEqual(Position,.60))
        {
            R.Name=TEXT("Continental character");R.RadialGuides.Id=FGuid(0x434C4343,0,0,1);R.RadialGuides.Name=TEXT("Continental character guides");Source->Recipe=R;FString Review;
            if(!Source->ExportJsonString(Review,Error)){AddError(Error);FSlateApplication::Get().RequestDestroyWindow(Window);return false;}
            FFileHelper::SaveStringToFile(Review,*(FPaths::ProjectSavedDir()/TEXT("Verification/continental-character/review.json")));
        }
        const auto P=FCLPlanetCompiler::Compile(R,Error);if(!P){AddError(Error);FSlateApplication::Get().RequestDestroyWindow(Window);return false;}Plans->Add(P);
    }
    auto Index=MakeShared<int32>(0);auto Phase=MakeShared<int32>(0);auto Started=MakeShared<double>(FPlatformTime::Seconds());auto Owner=MakeShared<uint32>(0);auto Runtime=MakeShared<const void*>(nullptr);
    auto Previous=MakeShared<TArray<FColor>>();auto CSV=MakeShared<FString>(TEXT("group,step,angle,mean_pixel_difference,native_vertices\n"));
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,V,Folder,Plans,Index,Phase,Started,Owner,Runtime,Previous,CSV]
    {
        auto Close=[&]{W->Cancel();FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(*Index>=Plans->Num()){FFileHelper::SaveStringToFile(*CSV,*(Folder/TEXT("differences.csv")));return Close();}
        if(*Phase==0){W->Rebuild((*Plans)[*Index]);W->SetGuides((*Plans)[*Index]->SourceRecipe->RadialGuides,false);W->SetOceanVisible(true);*Started=FPlatformTime::Seconds();*Phase=1;}
        W->Pump();
        if(FPlatformTime::Seconds()-*Started>90){AddError(FString::Printf(TEXT("Native continental review timed out at %d: %s"),*Index,*W->NativePreviewStatus()));return Close();}
        if(W->IsUpdating())return false;
        if(!TestTrue(TEXT("Actual native VPP mesh and accepted plan are published"),W->NativePreview&&W->NativePreview->UsesNativePresentation()&&W->NativePreview->PublishedPlan()==(*Plans)[*Index]))return Close();
        TestFalse(TEXT("Portfolio constructs no application terrain mesh"),W->Mesh.IsValid());
        TestTrue(TEXT("Coast review retains the actual OceanHeight reference"),W->Ocean&&W->Ocean->IsVisible());
        if(*Index==0){*Owner=W->NativePreview->WorldIdentity();*Runtime=W->NativePreview->RuntimeIdentity();}
        TestTrue(TEXT("Knob and seed edits retain the native world/runtime"),*Owner==W->NativePreview->WorldIdentity()&&*Runtime==W->NativePreview->RuntimeIdentity());
        const int32 Group=*Index/8,Step=*Index%8;const TCHAR* Names[]={TEXT("v2"),TEXT("v3"),TEXT("v3-tectonic"),TEXT("v3-active-variation"),TEXT("v3-variation")};
        for(int32 Angle=0;Angle<2;++Angle)
        {
            const FVector Eye=(Angle==0?FVector(1,-1,.65):FVector(-1,.4,.35)).GetSafeNormal()*220000;W->Client->SetViewLocation(Eye);W->Client->SetViewRotation((-Eye).Rotation());W->Client->StudioScene->AimLights(W->Client->GetViewRotation());
            if(GShaderCompilingManager)GShaderCompilingManager->FinishAllCompilation();W->Scene->UpdateCaptureContents();TArray<FColor> Pixels;
            for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
            if(!TestEqual(TEXT("Native portfolio frame renders fully"),Pixels.Num(),800*600))return Close();
            double Difference=0;if(Angle==0)
            {
                if(Step>0&&Previous->Num()==Pixels.Num())for(int32 K=0;K<Pixels.Num();++K)Difference+=FMath::Abs(int32(Pixels[K].R)-(*Previous)[K].R)+FMath::Abs(int32(Pixels[K].G)-(*Previous)[K].G)+FMath::Abs(int32(Pixels[K].B)-(*Previous)[K].B);
                Difference/=800*600*3;if(Group>0&&Step>0)TestTrue(TEXT("Every reviewed interval visibly changes native output"),Difference>.15);*Previous=Pixels;
            }
            *CSV+=FString::Printf(TEXT("%d,%d,%d,%.8f,%d\n"),Group,Step,Angle,Difference,W->NativePreview->Published().Vertices.Num());
            TArray<uint8> PNG;FImageUtils::CompressImageArray(800,600,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(Folder/FString::Printf(TEXT("%s-%d-%d.png"),Names[Group],Step,Angle)));
        }
        ++*Index;*Phase=0;return false;
    }));return true;
}
#endif

void SCLPlanetPreview::UpdateWatershedDebug()
{
    if(NativePreview&&PendingDebugPlan&&NativePreview->PublishedPlan()==PendingDebugPlan&&DisplayedDebugPlan!=PendingDebugPlan)
    {
        DisplayedDebugPlan=PendingDebugPlan;Client->DebugPlan=DisplayedDebugPlan;Client->WatershedDebug=PendingWatershedDebug;
        if(PendingWatershedDebug&&PendingWatershedDebug->Source==DisplayedDebugPlan->Watershed)
        {
            if(!DebugWater)
            {
                DebugWater.Reset(NewObject<UDynamicMeshComponent>(GetTransientPackage()));
                DebugWater->SetCollisionEnabled(ECollisionEnabled::NoCollision);DebugWater->SetCastShadow(false);DebugWater->bSelectable=false;
                DebugWater->SetMaterial(0,Ocean->GetMaterial(0));Scene->AddComponent(DebugWater.Get(),FTransform::Identity);
            }
            DebugWater->SetMesh(UE::Geometry::FDynamicMesh3(PendingWatershedDebug->Water));
            DebugWater->SetWorldScale3D(FVector(100000/DisplayedDebugPlan->RadiusMeters));
        }
        else Client->WatershedDebug.Reset();
        Client->Invalidate();
    }
    if(DebugWater)DebugWater->SetVisibility(Client->CanDrawWatershed());
}
void SCLPlanetPreview::UpdateCaveVolume()
{
    const auto P=NativePreview?NativePreview->PublishedPlan():nullptr;
    const bool Show=Client->bCaveOverlay&&P&&P==Client->Plan&&P->Caves&&P->Caves->Cutters;
    if(!Show)
    {
        if(CavePreview)CavePreview->SetVisible(false);
        return;
    }
    if(!CavePreview)CavePreview=MakeUnique<FCLNativePreview>(true);
    if(CaveInput!=P)
    {
        CavePreview->SetVisible(false);FString Error;
        if(CavePreview->Start(*Scene->GetWorld(),P,false,500,Error))CaveInput=P;
        else UE_LOG(LogTemp,Error,TEXT("Native cave inspection: %s"),*Error);
    }
    const bool Published=CavePreview->Poll(true);const bool Ready=CavePreview->PublishedPlan()==P;
    CavePreview->SetVisible(Ready);if(Published)Client->Invalidate();
}
void SCLPlanetPreview::SetCaveOverlay(bool Enabled)
{Client->bCaveOverlay=Enabled;UpdateCaveVolume();static_cast<FCLGlobeScene*>(Scene.Get())->SetCaveInspection(Enabled);Scene->UpdateCaptureContents();Client->Invalidate();}
bool SCLPlanetPreview::IsCaveOverlayEnabled()const{return Client->bCaveOverlay;}
void SCLPlanetPreview::SetWatershedOverlay(bool Enabled)
{Client->bWatershedOverlay=Enabled;UpdateWatershedDebug();UpdateOcean();Client->Invalidate();}
bool SCLPlanetPreview::IsWatershedOverlayEnabled()const{return Client->bWatershedOverlay;}

bool SCLPlanetPreview::FocusWatershed()
{
    if(!Client->Plan||!Client->Plan->Watershed||Client->Plan->Watershed->GetChannels().IsEmpty())return false;
    const auto& W=*Client->Plan->Watershed;const auto& Cells=W.GetCells();const FCLWatershedChannel* Best=&W.GetChannels()[0];
    for(const auto& C:W.GetChannels())if(Cells[C.From].AccumulatedAreaSquareMeters>Cells[Best->From].AccumulatedAreaSquareMeters)Best=&C;
    const FVector D=(Cells[Best->From].Direction+Cells[Best->To].Direction).GetSafeNormal();
    SetWalkLocation(D);Client->Navigation.Yaw=FMath::RadiansToDegrees(FMath::Atan2(D.Y,D.X));Client->Navigation.Elevation=FMath::Clamp(FMath::RadiansToDegrees(FMath::Asin(D.Z)),-85.,85.);Client->Navigation.Zoom=.55;Client->Navigation.Pan=FVector2D::ZeroVector;Client->Apply();return true;
}

#if WITH_DEV_AUTOMATION_TESTS
#include "CLRecipeEvaluation.h"
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLWatershedDebugRenderedTest,"Catalyst.Landform.Watershed.DebugRenderedNavigation",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLWatershedDebugRenderedTest::RunTest(const FString&)
{
    FString Error;auto R=CLWatershedDebugRecipe(Error);if(!Error.IsEmpty()){AddError(Error);return false;}
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Watershed debug water and drainage"))).ClientSize(FVector2D(1000,800))[W];
    FSlateApplication::Get().AddWindow(Window,true);Window->SlatePrepass();
    struct FState
    {
        FCLRecipeEvaluation Evaluation;TSharedPtr<const FCLCompiledPlanetRecipe> Plan;TSharedPtr<const FCLWatershedPresentationGeometry> Debug;
        int32 Phase=0,Frame=0,Busy=0;uint32 World=0;const void* Runtime=nullptr;FCLNativePreview::FMetrics Metrics;
        double Start=FPlatformTime::Seconds(),Stable=0,Last=0,MaxInputMs=0;TArray<double> Frames;TArray<FColor> Off;
    };
    const auto State=MakeShared<FState>();const auto Prepared=State->Evaluation.Prepare(R,Error);
    if(!Prepared){AddError(Error);FSlateApplication::Get().RequestDestroyWindow(Window);return false;}State->Evaluation.Request(R,Prepared);
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,State,R]
    {
        auto& S=*State;W->Pump();const double Now=FPlatformTime::Seconds();auto Close=[&]{S.Evaluation.Cancel();W->Cancel();FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(Now-S.Start>180){AddError(FString::Printf(TEXT("Debug view timed out at phase %d: %s"),S.Phase,*W->NativePreviewStatus()));return Close();}
        const FString Dir=FPaths::ProjectSavedDir()/TEXT("Verification/watershed-debug");IFileManager::Get().MakeDirectory(*Dir,true);
        auto Capture=[&](const TCHAR* Name,TArray<FColor>* Output=nullptr)
        {
            auto* V=W->Client->Viewport;if(!V)return;W->Scene->UpdateCaptureContents();TArray<FColor> Pixels;
            for(int32 K=0;K<3;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
            TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(Dir/(FString(Name)+TEXT(".png"))));if(Output)*Output=Pixels;
        };
        if(S.Phase==0||S.Phase==6)
        {
            if(auto Result=S.Evaluation.Pump())
            {
                if(!Result->Plan||!Result->WatershedDebug){AddError(Result->Error);return Close();}
                TestTrue(TEXT("Water diagnostics build inside the existing background task"),Result->WorkerThread);
                if(S.Phase==6)TestTrue(TEXT("Old debug remains paired with the currently published terrain during authoring"),W->Client->DebugPlan==S.Plan&&W->Client->CanDrawWatershed());
                S.Plan=Result->Plan;S.Debug=Result->WatershedDebug;W->SetGuides(R.RadialGuides,false);W->Rebuild(S.Plan,S.Debug);W->SetWatershedOverlay(true);
                if(S.Phase==6)TestTrue(TEXT("Queued input cannot display the new debug over old terrain"),W->Client->DebugPlan!=S.Plan);
                S.Phase=S.Phase==0?1:7;S.Stable=0;
            }
            return false;
        }
        if(S.Phase==1||S.Phase==7)
        {
            if(W->IsUpdating()||!W->Client->CanDrawWatershed())return false;
            if(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling()){GShaderCompilingManager->FinishAllCompilation();return false;}
            if(!S.Stable){S.Stable=Now;return false;}if(Now-S.Stable<.6)return false;
            TestTrue(TEXT("Water mesh is a visible collision-free UE debug component"),W->DebugWater&&W->DebugWater->IsVisible()&&W->DebugWater->GetCollisionEnabled()==ECollisionEnabled::NoCollision);
            TestTrue(TEXT("Water presentation matches the native published terrain"),W->DisplayedDebugPlan==W->NativePreview->PublishedPlan()&&W->Client->WatershedDebug==S.Debug);
            if(S.Phase==7){Capture(TEXT("replacement"));return Close();}
            W->Client->Navigation.Yaw=0;W->Client->Navigation.Elevation=10;W->Client->Navigation.Zoom=.8;W->Client->Apply();
            W->SetWatershedOverlay(false);Capture(TEXT("off"),&S.Off);W->SetWatershedOverlay(true);S.Phase=2;return false;
        }
        if(S.Phase==2)
        {
            TArray<FColor> On;Capture(TEXT("ocean"),&On);double Difference=0;for(int32 I=0;I<FMath::Min(On.Num(),S.Off.Num());++I)Difference+=FMath::Abs(int32(On[I].B)-S.Off[I].B)+FMath::Abs(int32(On[I].R)-S.Off[I].R)+FMath::Abs(int32(On[I].G)-S.Off[I].G);
            Difference/=FMath::Max(1,On.Num()*3);TestTrue(TEXT("Transparent water and debug lines visibly change the same-camera native frame"),Difference>.3);
            const auto PathsOnly=MakeShared<FCLWatershedPresentationGeometry>(*S.Debug);PathsOnly->Shores.Reset();W->Client->WatershedDebug=PathsOnly;W->DebugWater->SetVisibility(false);
            TArray<FColor> PathPixels;Capture(TEXT("paths-only"),&PathPixels);
            auto Cyan=[](const TArray<FColor>& Pixels){int32 Count=0;for(const auto& P:Pixels)Count+=P.R<180&&P.G>180&&P.B>180;return Count;};
            TestTrue(TEXT("Native spline paths themselves render with legible pixel widths"),Cyan(PathPixels)>Cyan(S.Off)+50);
            W->Client->WatershedDebug=S.Debug;W->UpdateWatershedDebug();
            W->SetOceanVisible(true);TestFalse(TEXT("Watershed debug suppresses the duplicate reference sphere"),W->Ocean->IsVisible());W->SetWatershedOverlay(false);TestTrue(TEXT("Turning debug off restores the requested ocean reference"),W->Ocean->IsVisible());W->SetWatershedOverlay(true);W->SetOceanVisible(false);
            W->Client->Navigation.Yaw=180;W->Client->Navigation.Elevation=0;W->Client->Navigation.Zoom=.65;W->Client->Apply();S.Phase=3;return false;
        }
        if(S.Phase==3){Capture(TEXT("lake"));W->Client->Navigation.Yaw=90;W->Client->Apply();S.Phase=4;return false;}
        if(S.Phase==4)
        {
            Capture(TEXT("raised-lake"));S.World=W->NativePreview->WorldIdentity();S.Runtime=W->NativePreview->RuntimeIdentity();S.Metrics=W->NativePreview->Metrics;S.Last=Now;UE_LOG(LogTemp,Display,TEXT("CL_WATERSHED_NAV_BEGIN"));S.Phase=5;return false;
        }
        if(S.Phase==5)
        {
            S.Frames.Add((Now-S.Last)*1000);S.Last=Now;const double Start=FPlatformTime::Seconds();W->Client->Navigation.Orbit(FVector2D(1.4,.15));W->Dolly(S.Frame%2?.02:-.02);S.MaxInputMs=FMath::Max(S.MaxInputMs,(FPlatformTime::Seconds()-Start)*1000);
            S.Busy+=W->NativePreview->IsUpdating();TestTrue(TEXT("Indicators remain visible while navigation drives native LOD"),W->Client->CanDrawWatershed()&&W->DebugWater->IsVisible());
            TestFalse(TEXT("Navigation creates no authoring-progress state"),W->IsApplyingInput());
            if(++S.Frame<180)return false;
            UE_LOG(LogTemp,Display,TEXT("CL_WATERSHED_NAV_END"));
            TestTrue(TEXT("Navigation exercised native LOD work"),S.Busy>0);TestTrue(TEXT("Spline and shore lines are emitted during navigation"),W->Client->LastWatershedSegments>0);
            TestTrue(TEXT("Navigation retains one native VPP owner"),W->NativePreview->WorldIdentity()==S.World&&W->NativePreview->RuntimeIdentity()==S.Runtime);
            TestEqual(TEXT("Navigation starts no terrain recipe input"),W->NativePreview->Metrics.Starts,S.Metrics.Starts);TestEqual(TEXT("Navigation copies no terrain inspection mesh"),W->NativePreview->Metrics.MeshCopies,S.Metrics.MeshCopies);
            S.Frames.RemoveAt(0);S.Frames.Sort();const double P95=S.Frames[FMath::Min(S.Frames.Num()-1,int32(S.Frames.Num()*.95))];TestTrue(TEXT("Debug navigation p95 remains below 50 ms in this bounded view"),P95<50);TestTrue(TEXT("Debug navigation input remains below 8 ms"),S.MaxInputMs<8);
            const FString JSON=FString::Printf(TEXT("{\"frames\":%d,\"nativeBusyFrames\":%d,\"p95Ms\":%.6f,\"maxInputMs\":%.6f,\"waterTriangles\":%d,\"shoreSegments\":%d,\"paths\":%d,\"buildSeconds\":%.6f}\n"),S.Frame,S.Busy,P95,S.MaxInputMs,S.Debug->Water.TriangleCount(),S.Debug->Shores.Num(),S.Debug->Paths.Num(),S.Debug->Seconds);FFileHelper::SaveStringToFile(JSON,*(Dir/TEXT("navigation.json")));AddInfo(JSON);Capture(TEXT("navigation"));
            auto Changed=R;Changed.Watershed.ApplyProgression(.85);FString Error;auto Prepared=S.Evaluation.Prepare(Changed,Error);if(!Prepared){AddError(Error);return Close();}S.Evaluation.Request(Changed,Prepared);S.Phase=6;return false;
        }
        return false;
    }));return true;
}
#endif

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_COMPLEX_AUTOMATION_TEST(FCLCaveDebugRenderedTest,"Catalyst.Landform.Caves.PlanetWideNativeDebugAndNavigation",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
void FCLCaveDebugRenderedTest::GetTests(TArray<FString>& Names,TArray<FString>& Commands)const
{Names={TEXT("Reference2km"),TEXT("Saved500m100"),TEXT("Saved500m1"),TEXT("CarbonateKarst"),TEXT("MixedFamilies"),TEXT("MorphFissure"),TEXT("MorphKarst"),TEXT("MorphMixed"),TEXT("NaturalKarst"),TEXT("BeddedKarst"),TEXT("OrganicKarst"),TEXT("CurrentRift")};Commands={TEXT("reference"),TEXT("small"),TEXT("small-low"),TEXT("karst"),TEXT("mixed"),TEXT("morph-fissure"),TEXT("morph-karst"),TEXT("morph-mixed"),TEXT("natural-karst"),TEXT("bedded-karst"),TEXT("organic-karst"),TEXT("current-rift")};}
bool FCLCaveDebugRenderedTest::RunTest(const FString& Parameters)
{
    const bool CurrentRift=Parameters==TEXT("current-rift");
    const bool Organic=Parameters==TEXT("organic-karst"),Bedded=Parameters==TEXT("bedded-karst")||Organic,Natural=Parameters==TEXT("natural-karst")||Bedded,Morph=Parameters.StartsWith(TEXT("morph-"))||Natural;
    const bool Mixed=Parameters==TEXT("mixed"),Karst=Parameters==TEXT("karst"),Small=Parameters==TEXT("small")||Parameters==TEXT("small-low"),Low=Parameters==TEXT("small-low");
    FString J,E;FFileHelper::LoadFileToString(J,*(IPluginManager::Get().FindPlugin(TEXT("CatalystLandform"))->GetBaseDir()/(Organic?TEXT("Examples/OrganicKarst.json"):Bedded?TEXT("Examples/BeddedKarst.json"):Parameters==TEXT("natural-karst")?TEXT("Examples/NaturalKarst.json"):Morph?(Parameters==TEXT("morph-fissure")?TEXT("Examples/FissureMorphology.json"):Parameters==TEXT("morph-karst")?TEXT("Examples/KarstMorphology.json"):TEXT("Examples/CaveMorphology.json")):Mixed?TEXT("Examples/MixedCaves.json"):Karst?TEXT("Examples/KarstCaves.json"):Small?TEXT("Examples/CavesSmall.json"):TEXT("Examples/Caves.json"))));
    TStrongObjectPtr<UCLPlanetRecipeAsset> A(NewObject<UCLPlanetRecipeAsset>());
    if(CurrentRift){const auto* Review=LoadObject<UCLPlanetRecipeAsset>(nullptr,TEXT("/Game/LandformDesigner/Provinces/DA_ContinentalRiftReview"));if(!TestNotNull(TEXT("Current saved Rift"),Review))return false;A->Recipe=Review->Recipe;A->Recipe.Caves.bEnabled=true;}
    else if(!A->ImportRecipeJson(J,E)){AddError(E);return false;}
    if(Low)A->Recipe.Caves.ApplyProgression(.01);
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Planet-wide native cave surfaces"))).ClientSize(FVector2D(1000,800))[W];FSlateApplication::Get().AddWindow(Window,true);Window->SlatePrepass();
    struct FState {FCLRecipeEvaluation Evaluation;TSharedPtr<const FCLCompiledPlanetRecipe> Plan;int32 Phase=0,Frames=0,Networks=0,Vertices=0,Cyan=0;double Start=FPlatformTime::Seconds(),Last=0,ReadySince=0,OffLuma=0,DimLuma=0,Residual=0;TArray<double> Times;TArray<FColor> Off;uint32 Terrain=0;TArray<uint32> Inspection;TMap<FGuid,uint32> DomainOwners;uint64 Copies=0,Starts=0;FVector Eye;FRotator Rotation;};
    const auto State=MakeShared<FState>();const auto Prepared=State->Evaluation.Prepare(A->Recipe,E);if(!Prepared){AddError(E);return false;}State->Evaluation.Request(A->Recipe,Prepared);
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,State,Small,Low,Karst,Mixed,Morph,Natural,Bedded,Organic,CurrentRift]
    {
        auto& S=*State;W->Pump();const double Now=FPlatformTime::Seconds();auto Close=[&]{S.Evaluation.Cancel();W->Cancel();FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        // Close native refinement can outlive the overview; retain stock quality
        // and measure both phases under the same deadline as the other fixtures.
        if(Now-S.Start>300){AddError(W->NativePreviewStatus());if(W->CavePreview)AddError(W->CavePreview->Status());return Close();}
        const FString Dir=FPaths::ProjectSavedDir()/(CurrentRift?TEXT("Verification/current-rift-caves"):Natural?(Organic?TEXT("Verification/organic-karst"):Bedded?TEXT("Verification/bedded-karst"):TEXT("Verification/natural-karst")):Morph?(S.Plan&&S.Plan->Caves&&S.Plan->Caves->NetworkInfo.ContainsByPredicate([](const auto& N){return N.Family==FCLCompiledCaves::EFamily::CarbonateKarst;})?(S.Plan->Caves->NetworkInfo.ContainsByPredicate([](const auto& N){return N.Family==FCLCompiledCaves::EFamily::Structural;})?TEXT("Verification/morph-mixed"):TEXT("Verification/morph-karst")):TEXT("Verification/morph-fissure")):Mixed?TEXT("Verification/cave-mixed"):Karst?TEXT("Verification/cave-karst"):Low?TEXT("Verification/cave-small-low"):Small?TEXT("Verification/cave-small-render"):TEXT("Verification/cave-overview"));IFileManager::Get().MakeDirectory(*Dir,true);
        auto Capture=[&](const TCHAR* Name,TArray<FColor>& Pixels)
        {
            auto* V=W->Client->Viewport;if(!V)return;W->Scene->UpdateCaptureContents();
            for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
            TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(Dir/(FString(Name)+TEXT(".png"))));
        };
        // At globe scale the cyan material is tone-mapped and blended with
        // terrain in subpixel coverage; it is not a pure RGB cyan swatch.
        auto Cyan=[](FColor C){return C.G>100&&C.B>100&&C.R<C.G*.9;};
        auto CameraUnchanged=[&]{TestTrue(TEXT("Cave display leaves camera position unchanged"),W->Client->GetViewLocation().Equals(S.Eye,1.e-7));TestTrue(TEXT("Cave display leaves camera rotation unchanged"),W->Client->GetViewRotation().Equals(S.Rotation,1.e-7));};
        auto CheckAllGeometry=[&]
        {
            const auto& M=W->CavePreview->Published();S.Vertices=M.Vertices.Num();
            TSet<FGuid> Represented;TArray<FVector> Body;TArray<TPair<FGuid,FBox>> NetworkBounds;for(const auto& D:S.Plan->Caves->InspectionDomains)NetworkBounds.Emplace(D.Id,D.Bounds);
            for(const auto& P:M.SourcePoints)
            {
                const FVector B=P*.01;Body.Add(B);
                for(const auto& N:NetworkBounds)if(!Represented.Contains(N.Key)&&N.Value.IsInsideOrOn(B))Represented.Add(N.Key);
            }
            S.Networks=Represented.Num();TestEqual(TEXT("Every joined diagnostic domain has native union surface vertices at globe scale"),S.Networks,S.Plan->Caves->InspectionDomains.Num());TestTrue(TEXT("Native VPP presents actual cave surface triangles at globe scale"),M.Vertices.Num()>100&&M.Triangles.Num()>300&&W->CavePreview->UsesNativePresentation());
            TArray<FCLSceneShapeSample> Fields;FString Error;FCLScene::FromPlanet(S.Plan,Error)->SampleCaveVoid({Body},Fields,Error);S.Residual=0;FVector WorstPoint;for(int32 I=0;I<Fields.Num();++I)if(FMath::Abs(Fields[I].FieldMeters)>S.Residual){S.Residual=FMath::Abs(Fields[I].FieldMeters);WorstPoint=Body[I];}if(S.Residual>=.5)AddInfo(FString::Printf(TEXT("Cave mesh worst residual %.6f m at %s"),S.Residual,*WorstPoint.ToString()));double CellError=0;for(int32 I=0;I<Fields.Num();++I)CellError=FMath::Max(CellError,FMath::Abs(Fields[I].FieldMeters)/FMath::Max(.0001f,M.SourceCellMeters[I]));
            AddInfo(FString::Printf(TEXT("CAVE_OVERVIEW_CELL_ERROR maxFieldToCellRatio=%.6f"),CellError));TestTrue(TEXT("Overview vertices follow the cave field within half a native cell"),CellError<.5);
        };
        if(S.Phase==0)
        {
        }
        if(S.Phase==1)
        {
            if(W->IsUpdating())return false;
            // A globe view containing both hemispheres in projection. No network focus.
            const auto& C=*S.Plan->Caves;const FVector D=(C.Segments.IsEmpty()?C.Nodes[0].Position.GetSafeNormal()+C.Nodes.Last().Position.GetSafeNormal():C.Segments[0].A.GetSafeNormal()+C.Segments.Last().A.GetSafeNormal()).GetSafeNormal();W->Client->Navigation.Yaw=D.Rotation().Yaw;W->Client->Navigation.Elevation=D.Rotation().Pitch;W->Client->Navigation.Zoom=.8;W->Client->Apply();S.Eye=W->Client->GetViewLocation();S.Rotation=W->Client->GetViewRotation();Capture(TEXT("surface"),S.Off);S.Last=FPlatformTime::Seconds();W->SetCaveOverlay(true);CameraUnchanged();S.Phase=2;return false;
        }
        if(S.Phase==2)
        {
            if(W->IsUpdating()||!W->CavePreview||W->CavePreview->IsUpdating()||W->CavePreview->PublishedPlan()!=S.Plan||(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling())){S.ReadySince=0;return false;}
            if(CurrentRift){if(S.ReadySince==0){S.ReadySince=Now;return false;}if(Now-S.ReadySince<1)return false;}
            CameraUnchanged();CheckAllGeometry();W->SetCaveOverlay(false);Capture(TEXT("surface"),S.Off);W->SetCaveOverlay(true);CameraUnchanged();TArray<FColor> Control,Dim;W->CavePreview->SetVisible(false);Capture(TEXT("all-caves-control"),Control);W->CavePreview->SetVisible(true);Capture(TEXT("all-caves"),Dim);int32 Samples=0;S.Cyan=0;
            for(int32 I=0;I<FMath::Min(S.Off.Num(),Dim.Num());++I){const auto A=S.Off[I],B=Dim[I];S.Cyan+=Cyan(B);if(A.R>110&&A.G>100&&A.B>70&&!Cyan(B)){S.OffLuma+=(A.R+A.G+A.B)/3.;S.DimLuma+=(B.R+B.G+B.B)/3.;++Samples;}}
            if(Samples){S.OffLuma/=Samples;S.DimLuma/=Samples;}TestTrue(TEXT("Surface dims at the unchanged planet-wide view"),Samples>1000&&S.DimLuma<S.OffLuma*.7);TestTrue(TEXT("Actual cave surfaces rasterize in the planet-wide view"),S.Cyan>10);
            // Verify visible native surface pixels in every network's projected box;
            // the test deliberately does not use the old front-hemisphere culling.
            TMap<FGuid,FBox2D> Boxes;const double Scale=100000/S.Plan->RadiusMeters;
            for(const auto& D:S.Plan->Caves->InspectionDomains)for(int32 K=0;K<8;++K){const auto& B=D.Bounds;const FVector P((K&1)?B.Max.X:B.Min.X,(K&2)?B.Max.Y:B.Min.Y,(K&4)?B.Max.Z:B.Min.Z);FVector2D Pixel;if(FSceneView::ProjectWorldToScreen(P*Scale,W->Client->ViewRect,W->Client->ViewProjection,Pixel)){if(!Boxes.Contains(D.Id))Boxes.Add(D.Id,FBox2D(ForceInit));Boxes[D.Id]+=Pixel;}}
            const auto Size=W->Client->Viewport->GetSizeXY();for(const auto& Pair:Boxes)
            {
                int32 Count=0;const auto Box=Pair.Value.ExpandBy(5);for(int32 Y=FMath::Max(0,FMath::FloorToInt(Box.Min.Y));Y<=FMath::Min(Size.Y-1,FMath::CeilToInt(Box.Max.Y));++Y)for(int32 X=FMath::Max(0,FMath::FloorToInt(Box.Min.X));X<=FMath::Min(Size.X-1,FMath::CeilToInt(Box.Max.X));++X){const int32 I=Y*Size.X+X;const auto A=Control[I],B=Dim[I];Count+=B.B>A.B+8&&B.G>A.G+5&&B.R<B.G*.85;}if(!Count)AddInfo(FString::Printf(TEXT("No matched native coverage for network %s"),*Pair.Key.ToString()));TestTrue(TEXT("Every projected union domain has visible native surface pixels against its hidden control"),Count>0);
            }
            TestEqual(TEXT("All native union domains project in this bounded view"),Boxes.Num(),S.Plan->Caves->InspectionDomains.Num());
            if(CurrentRift)
            {
                AddInfo(FString::Printf(TEXT("RIFT_CAVE_PREVIEW_READY totalSeconds=%.3f inspectionSeconds=%.3f networks=%d domains=%d nativeVertices=%d cyanPixels=%d overviewResidualMeters=%.6f"),Now-S.Start,Now-S.Last,S.Plan->Caves->Networks,S.Networks,S.Vertices,S.Cyan,S.Residual));
                AddInfo(W->CavePreview->Status());
                const auto Q=S.Plan->Caves->Nodes[0].Position;const auto Up=Q.GetSafeNormal();
                // Use a physical close-up distance. A fixed display-space
                // offset silently doubles this distance on a 2 km planet.
                W->Client->SetViewLocation((Q+Up*40)*(100000./S.Plan->RadiusMeters));W->Client->SetViewRotation((-Up).Rotation());W->Client->Invalidate();S.Last=Now;S.ReadySince=0;S.Phase=20;return false;
            }


            W->SetCaveOverlay(false);CameraUnchanged();TArray<FColor> Restored;Capture(TEXT("restored"),Restored);double Difference=0;for(int32 I=0;I<FMath::Min(S.Off.Num(),Restored.Num());++I)Difference+=FMath::Abs(int(S.Off[I].R)-int(Restored[I].R))+FMath::Abs(int(S.Off[I].G)-int(Restored[I].G))+FMath::Abs(int(S.Off[I].B)-int(Restored[I].B));TestTrue(TEXT("Off restores ordinary native surface"),Difference/(3*Restored.Num())<5);
            W->SetCaveOverlay(true);CameraUnchanged();S.Terrain=W->NativePreview->WorldIdentity();S.Inspection=W->CavePreview->CaveWorldIdentities();S.DomainOwners=W->CavePreview->CaveDomainIdentities();TestEqual(TEXT("One native presenter for each overlapping support group"),S.Inspection.Num(),S.Plan->Caves->InspectionDomains.Num());S.Copies=W->CavePreview->Metrics.MeshCopies;S.Starts=W->CavePreview->Metrics.Starts;S.Last=Now;UE_LOG(LogTemp,Display,TEXT("CL_CAVE_NAV_BEGIN"));S.Phase=3;return false;
        }
        if(S.Phase==20)
        {
            if(W->CavePreview->IsUpdating()){S.ReadySince=0;return false;}
            if(S.ReadySince==0){S.ReadySince=Now;return false;}if(Now-S.ReadySince<1)return false;
            const auto& M=W->CavePreview->Published();const auto Q=S.Plan->Caves->Nodes[0].Position;TArray<FVector> Body;float Cell=0;
            for(int32 I=0;I<M.SourcePoints.Num();++I){const auto P=M.SourcePoints[I]*.01;if(FVector::Distance(P,Q)<25){Body.Add(P);Cell=FMath::Max(Cell,M.SourceCellMeters[I]);}}
            TArray<FCLSceneShapeSample> Field;FString E;FCLScene::FromPlanet(S.Plan,E)->SampleCaveVoid({Body},Field,E);double Error=0;for(const auto& V:Field)Error=FMath::Max(Error,FMath::Abs(V.FieldMeters));
            TestTrue(TEXT("Native zoom supplies detailed nearby cave geometry"),Body.Num()>100&&Cell<=1.);TestTrue(TEXT("Close-up cave geometry retains the 0.5 m field budget"),Error<.5);
            TArray<FColor> Pixels;Capture(TEXT("zoomed-cave"),Pixels);AddInfo(FString::Printf(TEXT("RIFT_CAVE_ZOOM seconds=%.3f vertices=%d maxCellMeters=%.3f maxResidualMeters=%.6f"),Now-S.Last,Body.Num(),Cell,Error));return Close();
        }
        if(S.Phase==3)
        {
            if(S.Frames>=30)S.Times.Add((Now-S.Last)*1000);S.Last=Now;W->OrbitForTesting({.3,.08});W->Dolly(S.Frames%2?.008:-.008);if(auto* V=W->Client->Viewport){V->Invalidate();V->Draw(false);}TestTrue(TEXT("All-cave presentation survives navigation"),W->CavePreview->UsesNativePresentation());TestFalse(TEXT("Navigation shows no input progress"),W->IsApplyingInput());if(++S.Frames<120)return false;UE_LOG(LogTemp,Display,TEXT("CL_CAVE_NAV_END"));S.Phase=8;return false;
        }
        if(S.Phase==8)
        {
            // Native presentation remains visible during camera updates. The
            // explicit test-only mesh readback waits for a settled native state.
            if(W->CavePreview->IsUpdating())return false;
            S.Times.Sort();const double P95=S.Times[FMath::Min(S.Times.Num()-1,int32(S.Times.Num()*.95))];TestTrue(TEXT("Planet-wide navigation p95 is below 50 ms"),P95<50);TestEqual(TEXT("Navigation copies no cave mesh"),W->CavePreview->Metrics.MeshCopies,S.Copies);TestEqual(TEXT("Navigation starts no cave input"),W->CavePreview->Metrics.Starts,S.Starts);CheckAllGeometry();TArray<FColor> Pixels;Capture(TEXT("navigation"),Pixels);
            // Rotate the same globe to put the first network on the back hemisphere.
            const FVector Back=-S.Plan->Caves->Segments[0].A.GetSafeNormal();W->Client->Navigation.Yaw=Back.Rotation().Yaw;W->Client->Navigation.Elevation=Back.Rotation().Pitch;W->Client->Apply();
            TArray<FColor> BackControl;W->CavePreview->SetVisible(false);Capture(TEXT("back-hemisphere-control"),BackControl);W->CavePreview->SetVisible(true);Capture(TEXT("back-hemisphere"),Pixels);
            const auto Id=S.Plan->Caves->Segments[0].Network;FBox2D Box(ForceInit);const double Scale=100000/S.Plan->RadiusMeters;for(const auto& Segment:S.Plan->Caves->Segments)if(Segment.Network==Id)for(const auto& P:{Segment.A,Segment.B}){FVector2D Pixel;if(FSceneView::ProjectWorldToScreen(P*Scale,W->Client->ViewRect,W->Client->ViewProjection,Pixel))Box+=Pixel;}
            const auto Size=W->Client->Viewport->GetSizeXY();Box=Box.ExpandBy(5);int32 Count=0;for(int32 Y=FMath::Max(0,FMath::FloorToInt(Box.Min.Y));Y<=FMath::Min(Size.Y-1,FMath::CeilToInt(Box.Max.Y));++Y)for(int32 X=FMath::Max(0,FMath::FloorToInt(Box.Min.X));X<=FMath::Min(Size.X-1,FMath::CeilToInt(Box.Max.X));++X){const int32 I=Y*Size.X+X;const auto A=BackControl[I],B=Pixels[I];Count+=B.B>A.B+8&&B.G>A.G+5&&B.R<B.G*.85;}
            // Compare against an identical dimmed view with only native cave
            // components hidden. This distinguishes real subpixel cave coverage
            // from guide lines and does not assume a fixed shaded brightness.
            TestTrue(TEXT("A network on the far hemisphere still has actual visible surface pixels"),Count>0);
            const FString Metrics=FString::Printf(TEXT("{\"frames\":90,\"warmupFrames\":30,\"p95Ms\":%.6f,\"normalSurfaceLuma\":%.6f,\"debugSurfaceLuma\":%.6f,\"cyanPixels\":%d,\"networks\":%d,\"nativeDomains\":%d,\"nativeVertices\":%d,\"maxFieldResidualMeters\":%.6f,\"cameraMovedByToggle\":false,\"inputStartsDuringNavigation\":0,\"meshCopiesDuringNavigation\":0}\n"),P95,S.OffLuma,S.DimLuma,S.Cyan,S.Plan->Caves->Networks,S.Networks,S.Vertices,S.Residual);FFileHelper::SaveStringToFile(Metrics,*(Dir/TEXT("native-review.json")));AddInfo(Metrics);
            if(Morph)
            {
                const FVector OverviewEye=W->Client->GetViewLocation();const FRotator OverviewRotation=W->Client->GetViewRotation();
                const auto& Room=S.Plan->Caves->Chambers[0];const FVector Center=Room.Center,Up=Room.Rotation.GetAxisZ(),Along=Room.Rotation.GetAxisX();
                for(int32 View=0;View<2;++View)
                {
                    const FVector Eye=Center+Up*28+(View?Room.Rotation.GetAxisY():Along)*18;
                    W->Client->SetViewLocation(Eye*Scale);W->Client->SetViewRotation((Center-Eye).Rotation());TArray<FColor> Detail;Capture(View?TEXT("room-side-physical-scale"):TEXT("room-physical-scale"),Detail);
                }
                W->Client->SetViewLocation(OverviewEye);W->Client->SetViewRotation(OverviewRotation);
            }

            S.Eye=W->Client->GetViewLocation();S.Rotation=W->Client->GetViewRotation();auto Changed=*S.Plan->SourceRecipe;Changed.Caves.bSurfaceEntrances=false;FString Error;const auto Prepared=S.Evaluation.Prepare(Changed,Error);if(!Prepared){AddError(Error);return Close();}S.Evaluation.Request(Changed,Prepared);S.Phase=4;return false;
        }
        if(S.Phase==4){if(auto Done=S.Evaluation.Pump()){if(!Done->Plan){AddError(Done->Error);return Close();}S.Plan=Done->Plan;W->Rebuild(S.Plan);S.Phase=5;}return false;}
        if(S.Phase==5)
        {
            if(W->IsUpdating()||W->CavePreview->IsUpdating()||W->CavePreview->PublishedPlan()!=S.Plan)return false;CameraUnchanged();CheckAllGeometry();TestEqual(TEXT("Recipe edit retains native terrain owner"),W->NativePreview->WorldIdentity(),S.Terrain);const auto Owners=W->CavePreview->CaveDomainIdentities();TestEqual(TEXT("Edited domains each have a native presenter"),Owners.Num(),S.Plan->Caves->InspectionDomains.Num());for(const auto& Pair:Owners)if(const auto* Before=S.DomainOwners.Find(Pair.Key))TestEqual(TEXT("Recipe edit retains every unchanged domain owner"),Pair.Value,*Before);TestEqual(TEXT("One diagnostic input per accepted plan"),W->CavePreview->Metrics.Starts,uint64(2));TestEqual(TEXT("Edited recipe removes entrances"),S.Plan->Caves->Entrances,0);TArray<FColor> Pixels;Capture(TEXT("edited-network"),Pixels);
            auto Changed=*S.Plan->SourceRecipe;Changed.Caves.ApplyProgression(1.);FString Error;const auto Prepared=S.Evaluation.Prepare(Changed,Error);if(!Prepared){AddError(Error);return Close();}S.Evaluation.Request(Changed,Prepared);S.Phase=6;return false;
        }
        if(S.Phase==6){if(auto Done=S.Evaluation.Pump()){if(!Done->Plan){AddError(Done->Error);return Close();}S.Plan=Done->Plan;W->Rebuild(S.Plan);S.Phase=7;}return false;}
        if(S.Phase==7)
        {
            if(W->IsUpdating()||W->CavePreview->IsUpdating()||W->CavePreview->PublishedPlan()!=S.Plan||(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling()))return false;CameraUnchanged();CheckAllGeometry();TestEqual(TEXT("Maximum knob still presents every network"),W->CavePreview->CaveWorldIdentities().Num(),S.Plan->Caves->InspectionDomains.Num());TestEqual(TEXT("Maximum knob is one accepted diagnostic input"),W->CavePreview->Metrics.Starts,uint64(3));TArray<FColor> Pixels;Capture(TEXT("maximum-knob"),Pixels);
            const FString JSON=FString::Printf(TEXT("{\"character\":100,\"networks\":%d,\"nativeDomains\":%d,\"nativeVertices\":%d,\"maxFieldResidualMeters\":%.6f,\"cameraMovedByInput\":false}\n"),S.Plan->Caves->Networks,S.Networks,S.Vertices,S.Residual);FFileHelper::SaveStringToFile(JSON,*(Dir/TEXT("maximum-knob.json")));AddInfo(JSON);
            // Qualification views only: inspect the complete first native
            // network from two angles, then restore the unchanged user view.
            const FBox NetworkBounds=S.Plan->Caves->Cutters->Bounds(S.Plan->Caves->Nodes[0].Network);
            const FVector Center=NetworkBounds.GetCenter(),Up=Center.GetSafeNormal();const double Distance=NetworkBounds.GetExtent().Length()*2.8;
            for(int32 View=0;View<2;++View)
            {
                const FVector Eye=Center+(View==0?Up:(Up+FVector::CrossProduct(Up,FVector::ZAxisVector).GetSafeNormal()).GetSafeNormal())*Distance;
                W->Client->SetViewLocation(Eye*(100000/S.Plan->RadiusMeters));W->Client->SetViewRotation((Center-Eye).Rotation());TArray<FColor> Detail;Capture(View==0?TEXT("network-detail"):TEXT("network-side"),Detail);
            }
            W->Client->SetViewLocation(S.Eye);W->Client->SetViewRotation(S.Rotation);

            return Close();
        }
        return Close();
    }));return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCLSpatialFamilyEditorTest,"Catalyst.Landform.Caves.ProceduralFamily.EditorInteriors",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FCLSpatialFamilyEditorTest::RunTest(const FString&)
{
    const auto* Asset=LoadObject<UCLPlanetRecipeAsset>(nullptr,TEXT("/Game/LandformDesigner/Provinces/DA_ContinentalRiftReview"));
    if(!TestNotNull(TEXT("Current saved authoring asset"),Asset))return false;
    FString Error,RecipePath,OutputDir=FPaths::ProjectSavedDir()/TEXT("Verification/spatial-family-editor");
    auto Recipe=Asset->Recipe;
    if(FParse::Value(FCommandLine::Get(),TEXT("CLSpatialFamilyEditorRecipe="),RecipePath))
    {
        FString Json;TStrongObjectPtr<UCLPlanetRecipeAsset> Imported(NewObject<UCLPlanetRecipeAsset>());
        if(!FFileHelper::LoadFileToString(Json,*RecipePath)||!Imported->ImportRecipeJson(Json,Error)){AddError(Error);return false;}
        Recipe=Imported->Recipe;
    }
    FParse::Value(FCommandLine::Get(),TEXT("CLSpatialFamilyEditorOutput="),OutputDir);
    IFileManager::Get().MakeDirectory(*OutputDir,true);
    TStrongObjectPtr<UCLPlanetRecipeAsset> Snapshot(NewObject<UCLPlanetRecipeAsset>());Snapshot->Recipe=Recipe;
    FString RecipeJson;if(!Snapshot->ExportJsonString(RecipeJson,Error)||!FFileHelper::SaveStringToFile(RecipeJson,*(OutputDir/TEXT("recipe.json")))){AddError(Error);return false;}
    const auto Plan=FCLPlanetCompiler::Compile(Recipe,Error);
    if(!Plan||!Plan->Caves||!Plan->Caves->Spatial){AddError(Error);return false;}
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Landform editor: generated cave interiors"))).ClientSize(FVector2D(1280,800))[W];
    FSlateApplication::Get().AddWindow(Window,true);Window->SlatePrepass();W->Rebuild(Plan);
    struct FReview {int32 View=-1;double Start=FPlatformTime::Seconds(),Changed=0,Quiet=0;TArray<FTransform> Cameras;TArray<FString> Names;TArray<FVector> Openings;};
    const auto State=MakeShared<FReview>();
    const FCLCompiledCaves::FNetwork* Representative=&Plan->Caves->NetworkInfo[0];
    for(const auto& N:Plan->Caves->NetworkInfo)if(FMath::Abs(N.AnatomyScale-1.)<FMath::Abs(Representative->AnatomyScale-1.))Representative=&N;
    const FGuid Network=Representative->Id;
    const FCLCavePassage* Approach=nullptr;double Longest=0;
    for(const auto& P:Plan->Caves->Passages)if(P.Network==Network&&Plan->Caves->Nodes[P.To].Chamber&&FMath::Abs(P.FloorRadii.Last()-P.FloorRadii[0])<12*Representative->AnatomyScale)
    {
        double L=0;for(int32 I=1;I<P.Points.Num();++I)L+=FVector::Distance(P.Points[I],P.Points[I-1]);
        if(L>Longest){Longest=L;Approach=&P;}
    }
    if(!Approach){AddError(TEXT("Generated network has no passage-to-chamber transition"));return false;}
    auto AddView=[&](FString Name,FVector Eye,FVector Target)
    {
        const FVector Up=Eye.GetSafeNormal();State->Cameras.Add(FTransform(FRotationMatrix::MakeFromXZ((Target-Eye).GetSafeNormal(),Up).ToQuat(),Eye-Up*.38));State->Names.Add(Name);
    };
    const int32 Mid=Approach->Points.Num()/2,Near=FMath::Max(0,Approach->Points.Num()-6);
    AddView(TEXT("passage"),Approach->Points[Mid],Approach->Points[FMath::Min(Mid+5,Approach->Points.Num()-1)]);
    const auto& Node=Plan->Caves->Nodes[Approach->To];
    AddView(TEXT("threshold"),Approach->Points[Near],Node.Position);
    const auto* Room=Plan->Caves->Chambers.FindByPredicate([&](const auto& C){return C.Node==Approach->To;});
    const FVector Along=Room->Rotation.GetAxisX(),Across=Room->Rotation.GetAxisY(),Up=Node.Position.GetSafeNormal();
    AddView(TEXT("chamber"),Node.Position,Node.Position+Along*30+Up*3);
    AddView(TEXT("chamber-side"),Node.Position,Node.Position+Across*30+Up*2);
    for(bool Large:{false,true})
    {
        const FCLCaveChamber* Selected=&Plan->Caves->Chambers[0];
        for(const auto& C:Plan->Caves->Chambers)if(Large?C.HalfExtents.X*C.HalfExtents.Y>Selected->HalfExtents.X*Selected->HalfExtents.Y:C.HalfExtents.X*C.HalfExtents.Y<Selected->HalfExtents.X*Selected->HalfExtents.Y)Selected=&C;
        const auto& N=Plan->Caves->Nodes[Selected->Node];AddView(Large?TEXT("large-chamber"):TEXT("small-chamber"),N.Position,N.Position+Selected->Rotation.GetAxisX()*(Selected->HalfExtents.X*.7)+N.Position.GetSafeNormal()*3);
    }
    // The highest node demonstrates the second physical floor, rather than a
    // second camera angle of the same fixed composition.
    const FCLCompiledCaves::FNetwork* Deep=Representative;
    for(const auto& N:Plan->Caves->NetworkInfo)if(N.Levels>Deep->Levels)Deep=&N;
    const FCLCompiledCaves::FNode* Upper=nullptr;
    for(const auto& N:Plan->Caves->Nodes)if(N.Network==Deep->Id&&(!Upper||N.Position.Length()>Upper->Position.Length()))Upper=&N;
    const int32 UpperIndex=int32(Upper-Plan->Caves->Nodes.GetData());
    const auto* UpperPath=Plan->Caves->Passages.FindByPredicate([&](const auto& P){return P.From==UpperIndex||P.To==UpperIndex;});
    const auto UpperTarget=UpperPath->From==UpperIndex?UpperPath->Points[FMath::Min(6,UpperPath->Points.Num()-1)]:UpperPath->Points[FMath::Max(0,UpperPath->Points.Num()-7)];
    AddView(TEXT("upper-level"),Upper->Position,UpperTarget);
    const auto* Ramp=Plan->Caves->Passages.FindByPredicate([&](const auto& P){return P.Network==Deep->Id&&FMath::Abs(P.FloorRadii.Last()-P.FloorRadii[0])>12*Deep->AnatomyScale;});
    if(Ramp){const int32 I=Ramp->Points.Num()/2;AddView(TEXT("level-ramp"),Ramp->Points[I],Ramp->Points[FMath::Min(I+6,Ramp->Points.Num()-1)]);}
    if(!Plan->Caves->SurfaceOpenings.IsEmpty())
    {
        const auto& E=Plan->Caves->SurfaceOpenings[0];const auto U=E.SurfacePoint.GetSafeNormal();FVector X,Y;U.FindBestAxisVectors(X,Y);
        AddView(TEXT("entrance-outside"),E.SurfacePoint+U*18+X*35,E.SurfacePoint-U*8);
        const auto Inside=E.SurfacePoint-U*8;
        AddView(TEXT("entrance-inside"),Plan->Caves->Cutters->Compose(Inside,-1000)>.3?Inside:E.InteriorPoint,E.SurfacePoint+X*35-U*4);
    }
    // Placement-only review uses the same editor, native presenter and cameras.
    // The full anatomy capture remains the default.
    if(FParse::Param(FCommandLine::Get(),TEXT("CLSpatialFamilyPlacementOnly")))
    {
        for(int32 I=State->Names.Num()-1;I>=0;--I)if(!State->Names[I].StartsWith(TEXT("entrance-")))
        {State->Names.RemoveAt(I);State->Cameras.RemoveAt(I);}
        if(State->Names.IsEmpty()){AddError(TEXT("No actual surface opening available for placement review"));W->Cancel();FSlateApplication::Get().RequestDestroyWindow(Window);return false;}
    }
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,Plan,State,OutputDir,RecipePath]
    {
        auto& S=*State;const double Now=FPlatformTime::Seconds();W->Pump();
        auto Close=[&]{W->Cancel();FSlateApplication::Get().RequestDestroyWindow(Window);return true;};
        if(Now-S.Start>300){AddError(W->NativePreviewStatus());return Close();}
        if(S.View<0)
        {
            if(W->IsApplyingInput())return false;S.View=0;S.Changed=0;
        }
        if(S.Changed==0)
        {
            const auto& C=S.Cameras[S.View];W->Client->SetViewLocation(C.GetLocation()*(100000./Plan->RadiusMeters));W->Client->SetViewRotation(C.Rotator());W->Client->StudioScene->AimLights(C.Rotator());W->Client->Invalidate();S.Changed=Now;S.Quiet=0;return false;
        }
        if(W->NativePreview->IsUpdating()||(GShaderCompilingManager&&GShaderCompilingManager->IsCompiling())){S.Quiet=0;return false;}
        if(!S.Quiet){S.Quiet=Now;return false;}if(Now-S.Quiet<3||Now-S.Changed<5)return false;
        auto* V=W->Client->Viewport;if(!V)return false;
        TArray<FColor> Pixels;W->Scene->UpdateCaptureContents();
        for(int32 K=0;K<4;++K){W->Scene->GetWorld()->SendAllEndOfFrameUpdates();V->Invalidate();V->Draw(false);FlushRenderingCommands();V->ReadPixels(Pixels);}
        const FString Dir=OutputDir;IFileManager::Get().MakeDirectory(*Dir,true);
        TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);FFileHelper::SaveArrayToFile(PNG,*(Dir/(S.Names[S.View]+TEXT(".png"))));
        const auto Eye=S.Cameras[S.View].GetLocation(),Up=Eye.GetSafeNormal(),Across=S.Cameras[S.View].GetRotation().GetAxisY();
        const auto& Cutters=*Plan->Caves->Cutters;
        if(!S.Names[S.View].StartsWith(TEXT("entrance-")))
        {
        TestTrue(TEXT("Review camera occupies real generated cave air"),Cutters.Compose(Eye,-1.e6)>0);
        double Low=-10,High=0;for(double D=-.25;D>=-10;D-=.25)if(Cutters.Compose(Eye+Up*D,-1.e6)<=0){Low=D;High=D+.25;break;}
        for(int32 K=0;K<18;++K){const double M=(Low+High)*.5;if(Cutters.Compose(Eye+Up*M,-1.e6)>0)High=M;else Low=M;}
        const double Floor=(Low+High)*.5;TArray<FVector> Probes;
        for(int32 I=0;I<=400;++I){Probes.Add(Eye+Up*(Floor+3)+Across*(I*.5));Probes.Add(Eye+Up*(Floor+3)-Across*(I*.5));}
        for(int32 I=0;I<=640;++I)Probes.Add(Eye+Up*(Floor+I*.25));
        TArray<double> Fields;Fields.Init(-1.e6,Probes.Num());Cutters.ComposeBatch(Probes,Fields);
        double Width=0,Height=0;for(int32 Side=0;Side<2;++Side)for(int32 I=1;I<=400&&Fields[2*I+Side]>0;++I)Width+=.5;
        for(int32 I=1;I<=640&&Fields[802+I]>0;++I)Height=I*.25;
        S.Openings.Add(FVector(-Floor,Width,Height));
        AddInfo(FString::Printf(TEXT("SPATIAL_EDITOR_SECTION view=%s eyeHeight=%.3f widthAt3m=%.2f ceilingAboveFloor=%.2f"),*S.Names[S.View],-Floor,Width,Height));
        }
        else S.Openings.Add(FVector::ZeroVector);
        if(S.Names[S.View].StartsWith(TEXT("entrance-")))
        {
            int32 TerrainPixels=0;for(const auto C:Pixels)TerrainPixels+=FMath::Max3(C.R,C.G,C.B)>80;
            TestTrue(TEXT("Entrance capture includes lit terrain rather than only background sky"),TerrainPixels>Pixels.Num()/100);
        }
        int32 Visible=0;for(const auto C:Pixels)Visible+=C.R>20||C.G>20||C.B>20;
        TestTrue(TEXT("Native geological cave interior actually rasterizes"),Visible>Pixels.Num()/4);
        TestTrue(TEXT("Interior uses the editor's native geological terrain presenter"),W->NativePreview->UsesNativePresentation());
        AddInfo(FString::Printf(TEXT("SPATIAL_EDITOR view=%s visiblePixels=%d settledSeconds=%.3f native=%s"),*S.Names[S.View],Visible,Now-S.Changed,*W->NativePreviewStatus()));
        if(++S.View==S.Cameras.Num())
        {
            auto Report=MakeShared<FJsonObject>();Report->SetStringField(TEXT("recipe"),RecipePath.IsEmpty()?TEXT("/Game/LandformDesigner/Provinces/DA_ContinentalRiftReview"):RecipePath);
            Report->SetNumberField(TEXT("networks"),Plan->Caves->Networks);Report->SetNumberField(TEXT("entrances"),Plan->Caves->Entrances);TArray<TSharedPtr<FJsonValue>> Networks,Views;
            auto Guides=MakeShared<FJsonObject>();for(const auto& G:Plan->Guides)Guides->SetNumberField(G.Name.ToString(),Plan->RadiusMeters+G.HeightMeters);Report->SetObjectField(TEXT("radialGuidesMeters"),Guides);
            for(const auto& N:Plan->Caves->NetworkInfo)
            {
                auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("id"),N.Id.ToString());Row->SetNumberField(TEXT("levels"),N.Levels);Row->SetNumberField(TEXT("anatomyScale"),N.AnatomyScale);
                double Low=MAX_dbl,High=0,Sum=0;int32 Count=0;for(const auto& Node:Plan->Caves->Nodes)if(Node.Network==N.Id){const double R=Node.Position.Length();Low=FMath::Min(Low,R);High=FMath::Max(High,R);Sum+=R;++Count;}
                Row->SetNumberField(TEXT("minimumNodeRadiusMeters"),Low);Row->SetNumberField(TEXT("maximumNodeRadiusMeters"),High);Row->SetNumberField(TEXT("meanNodeRadiusMeters"),Sum/FMath::Max(1,Count));Networks.Add(MakeShared<FJsonValueObject>(Row));
            }
            TArray<TSharedPtr<FJsonValue>> Entries;for(const auto& E:Plan->Caves->SurfaceOpenings){auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("network"),E.Network.ToString());Row->SetStringField(TEXT("surfacePointMeters"),E.SurfacePoint.ToString());Row->SetStringField(TEXT("interiorPointMeters"),E.InteriorPoint.ToString());Row->SetNumberField(TEXT("widthMeters"),E.WidthMeters);Entries.Add(MakeShared<FJsonValueObject>(Row));}Report->SetArrayField(TEXT("surfaceOpenings"),Entries);
            for(int32 I=0;I<S.Cameras.Num();++I){auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("name"),S.Names[I]);Row->SetStringField(TEXT("eyeMeters"),S.Cameras[I].GetLocation().ToString());Row->SetStringField(TEXT("rotation"),S.Cameras[I].Rotator().ToString());Row->SetBoolField(TEXT("sectionMeasurementsAvailable"),!S.Names[I].StartsWith(TEXT("entrance-")));Row->SetNumberField(TEXT("eyeHeightMeters"),S.Openings[I].X);Row->SetNumberField(TEXT("openingWidthAt3mMeters"),S.Openings[I].Y);Row->SetNumberField(TEXT("ceilingAboveFloorMeters"),S.Openings[I].Z);Views.Add(MakeShared<FJsonValueObject>(Row));}
            Report->SetArrayField(TEXT("networkSizesAndLevels"),Networks);Report->SetArrayField(TEXT("views"),Views);FString Json;FJsonSerializer::Serialize(Report,TJsonWriterFactory<>::Create(&Json));FFileHelper::SaveStringToFile(Json,*(OutputDir/TEXT("review.json")));return Close();
        }
        S.Changed=0;return false;
    }));return true;
}

#endif

void SCLPlanetPreview::UpdateGeographicOverlay(bool Force)
{
    if(!Client||!GeographicMesh)return;auto* V=Client->Viewport;
    bool Visible=V&&Client->bGlobeGrid&&Client->Plan&&!Client->bCaveOverlay&&!Client->GeographicLines.IsEmpty();
#if WITH_DEV_AUTOMATION_TESTS
    Visible&=Client->bSmoothLines;
#endif
    const bool ChangedVisibility=GeographicMesh->IsVisible()!=Visible;GeographicMesh->SetVisibility(Visible);
    if(!Visible){for(auto& Label:PoleLabels)if(Label)Label->SetVisibility(false);return;}
    if(Client->LineMaterial->IsCompiling())return;
    const FVector Eye=Client->GetViewLocation();const FRotator Rotation=Client->GetViewRotation();const FIntPoint Size=V->GetSizeXY();
    if(!Force&&!ChangedVisibility&&GeographicRecipe==Client->GridRecipe&&Eye==GeographicEye&&Rotation==GeographicRotation&&Size==GeographicSize)return;
    FSceneViewFamilyContext Family(FSceneViewFamily::ConstructionValues(V,Client->GetScene(),Client->EngineShowFlags).SetRealtimeUpdate(false));
    const auto* View=Client->CalcSceneView(&Family);if(!View)return;
    GeographicRecipe=Client->GridRecipe;GeographicEye=Eye;GeographicRotation=Rotation;GeographicSize=Size;
    FCLGeographicMeshBuilder Builder;
    {TGuardValue<const FSceneView*> ViewGuard(Client->LineView,View);TGuardValue<FCLGeographicMeshBuilder*> SinkGuard(Client->GeographicSink,&Builder);Client->DrawGlobeGrid(nullptr);}
    GeographicMesh->SetMesh(MoveTemp(Builder.Mesh));
    const FRotationMatrix Axes(Rotation);const FVector Forward=Axes.GetUnitAxis(EAxis::X),Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);const double Dpi=Client->GetDPIScale();
    for(int32 I=0;I<2;++I)
    {
        const FVector Pole=I==0?Client->NorthPole:Client->SouthPole,P=Pole+Pole.GetSafeNormal()*2400;const double Depth=FVector::DotProduct(P-Eye,Forward);const bool Show=!Pole.IsNearlyZero()&&Depth>0&&FVector::DotProduct(Pole,Eye-P)>0;
        auto* Label=PoleLabels[I].Get();Label->SetVisibility(Show);if(!Show)continue;
        const double Pixel=2*Depth/(View->ViewMatrices.GetProjectionMatrix().M[0][0]*FMath::Max(1,Size.X));
        Label->SetWorldLocation(P+Right*(8*Dpi*Pixel)+Up*(20*Dpi*Pixel));Label->SetWorldRotation(FRotationMatrix::MakeFromXZ(-Forward,Up).Rotator());Label->SetWorldSize(18*Dpi*Pixel);
    }
}

void SCLPlanetPreview::UpdateBuilderPoints(bool Force)
{
    if(!Client||!BuilderPoints)return;
    bool Ready=NativePreview&&NativePreview->PublishedPlan()==Client->Plan;
#if WITH_DEV_AUTOMATION_TESTS
    Ready|=Client->bReferenceFixture;
#endif
    const auto O=Client->Plan&&Client->Plan->bBaseOnlyPreview?nullptr:Client->BuilderOverlay;const auto* V=Client->Viewport;
    const bool Visible=Ready&&Client->Plan&&O&&O->PointSizePixels>0&&!O->BodyMeters.IsEmpty()&&V;
    BuilderPoints->SetVisibility(Visible);if(!Visible)return;
    const FVector Eye=Client->GetViewLocation();const FRotator Rotation=Client->GetViewRotation();const FIntPoint Size=V->GetSizeXY();
    if(!Force&&Eye==BuilderPointEye&&Rotation==BuilderPointRotation&&Size==BuilderPointSize)return;
    BuilderPointEye=Eye;BuilderPointRotation=Rotation;BuilderPointSize=Size;
    const FRotationMatrix Axes(Rotation);const FVector Forward=Axes.GetUnitAxis(EAxis::X),Right=Axes.GetUnitAxis(EAxis::Y),Up=Axes.GetUnitAxis(EAxis::Z);
    const double Scale=100000/Client->Plan->RadiusMeters,Pixels=FMath::Clamp(O->PointSizePixels,1.f,24.f);
    using namespace UE::Geometry;FDynamicMesh3 Geometry;Geometry.EnableAttributes();auto* Attributes=Geometry.Attributes();Attributes->EnablePrimaryColors();
    const int32 Count=FMath::Min(8192,FMath::Min(O->BodyMeters.Num(),O->Colors.Num()));
    for(int32 I=0;I<Count;++I)
    {
        const FVector Normal=O->BodyMeters[I].GetSafeNormal(),P=O->BodyMeters[I]*Scale+Normal*100;
        if(FVector::DotProduct(Normal,Eye-P)<=0)continue;
        const double Depth=FVector::DotProduct(P-Eye,Forward);if(Depth<=0)continue;
        // Exact square billboard expansion used by Unreal's DrawPoint: its
        // screen size, canonical anchor and one-display-metre clearance are preserved.
        const double Half=Pixels*Depth/FMath::Max(1,Size.X);const FVector X=Right*Half,Y=Up*Half;const auto& C=O->Colors[I];
        const int32 Base=Geometry.VertexCount();
        for(const auto& Corner:{P-X-Y,P+X-Y,P+X+Y,P-X+Y})
        {
            Geometry.AppendVertex(Corner);Attributes->PrimaryNormals()->AppendElement(FVector3f(-Forward));Attributes->PrimaryColors()->AppendElement(FVector4f(C.R,C.G,C.B,1));
        }
        for(const FIndex3i Triangle:{FIndex3i(Base,Base+1,Base+2),FIndex3i(Base,Base+2,Base+3)})
        {const int32 Id=Geometry.AppendTriangle(Triangle);if(Id>=0){Attributes->PrimaryNormals()->SetTriangle(Id,Triangle);Attributes->PrimaryColors()->SetTriangle(Id,Triangle);}}
    }
    BuilderPoints->SetMesh(MoveTemp(Geometry));
}

void SCLPlanetPreview::SetBuilderOverlay(TSharedPtr<const FCLPlanetBuilderOverlay> Overlay)
{
    if(!Client)return;
    if(Overlay&&!Overlay->MeshBodyMeters.IsEmpty()&&!Overlay->MeshIndices.IsEmpty()&&Overlay->MeshBodyMeters.Num()<=16384&&Overlay->MeshColors.Num()==Overlay->MeshBodyMeters.Num()&&Overlay->MeshIndices.Num()<=98304)
    {
        if(!BuilderMesh)
        {
            BuilderMesh.Reset(NewObject<UDynamicMeshComponent>(GetTransientPackage()));BuilderMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);BuilderMesh->SetCastShadow(false);BuilderMesh->bSelectable=false;
            BuilderMaterial.Reset(NewObject<UMaterial>(BuilderMesh.Get()));BuilderMaterial->BlendMode=BLEND_Translucent;BuilderMaterial->SetShadingModel(MSM_Unlit);BuilderMaterial->TwoSided=false;
            auto* Color=NewObject<UMaterialExpressionVertexColor>(BuilderMaterial.Get());BuilderMaterial->GetExpressionCollection().AddExpression(Color);
            auto* Ink=NewObject<UMaterialExpressionEyeAdaptationInverse>(BuilderMaterial.Get());Ink->LightValueInput.Connect(0,Color);BuilderMaterial->GetExpressionCollection().AddExpression(Ink);
            BuilderMaterial->TranslucencyPass=MTP_BeforeDOF;BuilderMaterial->bEnableResponsiveAA=true;
            BuilderMaterial->GetEditorOnlyData()->EmissiveColor.Connect(0,Ink);BuilderMaterial->GetEditorOnlyData()->Opacity.Connect(4,Color);BuilderMaterial->PostEditChange();
            BuilderMesh->SetMaterial(0,BuilderMaterial.Get());BuilderMesh->SetVertexColorSpaceTransformMode(EDynamicMeshVertexColorTransformMode::NoTransform);Scene->AddComponent(BuilderMesh.Get(),FTransform::Identity);
        }
        using namespace UE::Geometry;
        auto Build=[&](UDynamicMeshComponent& Component)
        {
            FDynamicMesh3 Geometry;Geometry.EnableAttributes();auto* Attributes=Geometry.Attributes();Attributes->EnablePrimaryColors();
            TArray<int32> Remap;Remap.Init(INDEX_NONE,Overlay->MeshBodyMeters.Num());
            auto Vertex=[&](int32 I)
            {
                if(Remap[I]!=INDEX_NONE)return Remap[I];const auto& P=Overlay->MeshBodyMeters[I];const auto& C=Overlay->MeshColors[I];
                const int32 Id=Geometry.AppendVertex(P);Remap[I]=Id;
                Attributes->PrimaryNormals()->AppendElement(FVector3f(P.GetSafeNormal()));
                Attributes->PrimaryColors()->AppendElement(FVector4f(C.R,C.G,C.B,Overlay->bUseMeshOpacity?C.A:.18f));return Id;
            };
            const int32 Begin=FMath::Clamp(Overlay->ForegroundTriangleStart,0,Overlay->MeshIndices.Num()/3),End=FMath::Clamp(Begin+Overlay->ForegroundTriangleCount,Begin,Overlay->MeshIndices.Num()/3);
            for(int32 T=0;T<Overlay->MeshIndices.Num()/3;++T)
            {
                if(T>=Begin&&T<End)continue;
                const int32 A=Overlay->MeshIndices[T*3],B=Overlay->MeshIndices[T*3+1],C=Overlay->MeshIndices[T*3+2];
                if(!Remap.IsValidIndex(A)||!Remap.IsValidIndex(B)||!Remap.IsValidIndex(C))continue;
                // Payload winding is mathematical; Unreal front faces are clockwise.
                const FIndex3i Triangle(Vertex(A),Vertex(C),Vertex(B));const int32 Id=Geometry.AppendTriangle(Triangle);
                if(Id>=0){Attributes->PrimaryNormals()->SetTriangle(Id,Triangle);Attributes->PrimaryColors()->SetTriangle(Id,Triangle);}
            }
            const bool Visible=Geometry.TriangleCount()>0;Component.SetMesh(MoveTemp(Geometry));if(Client->Plan)Component.SetWorldScale3D(FVector(100000/Client->Plan->RadiusMeters));Component.SetVisibility(Visible);
        };
        Build(*BuilderMesh.Get());
    }
    else if(BuilderMesh)BuilderMesh->SetVisibility(false);
    Client->StudioScene->SunDirection=Overlay?Overlay->SunDirection:TOptional<FVector>();Client->StudioScene->AimLights(Client->GetViewRotation());
    TArray<FCLPlanetBuilderFlowAnimation> Animations;
    if(Overlay)
    {
        TSet<int32> Used;
        for(const auto& Flow:Overlay->Flows)
        {
            if(Animations.Num()>=256)break;
            int32 Best=INDEX_NONE;double Score=1.e100;
            // Match same-pressure loops spatially, not by their extraction order.
            for(int32 I=0;I<Client->FlowAnimations.Num();++I)
            {
                const auto& Old=Client->FlowAnimations[I].Flow;if(Used.Contains(I)||Old.Family!=Flow.Family||Old.BodyMeters.IsEmpty())continue;
                double D=1.e100;for(const auto& P:Old.BodyMeters)D=FMath::Min(D,(P.GetSafeNormal()-Flow.BodyMeters[0].GetSafeNormal()).SizeSquared());
                if(D<Score&&D<.25){Best=I;Score=D;}
            }
            FCLPlanetBuilderFlowAnimation Animation;if(Best!=INDEX_NONE){Used.Add(Best);Animation=MoveTemp(Client->FlowAnimations[Best]);}
            Animation.SetFlow(Flow);Animations.Add(MoveTemp(Animation));
        }
        for(int32 I=0;I<Client->FlowAnimations.Num()&&Animations.Num()<256;++I)if(!Used.Contains(I))
        {auto Animation=MoveTemp(Client->FlowAnimations[I]);for(auto& H:Animation.Heads)H.Retiring=true;if(!Animation.Heads.IsEmpty())Animations.Add(MoveTemp(Animation));}
    }
    Client->FlowAnimations=MoveTemp(Animations);Client->BuilderOverlay=MoveTemp(Overlay);UpdateBuilderPoints(true);Client->Invalidate();
}


#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_COMPLEX_AUTOMATION_TEST(FCLPlacedFitRenderedTest,"Catalyst.Landform.PlanetBuilder.TerrainRelativeBlendRendered",EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
void FCLPlacedFitRenderedTest::GetTests(TArray<FString>& Names,TArray<FString>& Commands)const
{
    Names.Add(TEXT("Reference"));Commands.Add(TEXT("reference"));
    if(FPaths::FileExists(FPaths::ProjectSavedDir()/TEXT("LandformTerrainFit/session.json"))){Names.Add(TEXT("CurrentReview"));Commands.Add(TEXT("review"));}
}
bool FCLPlacedFitRenderedTest::RunTest(const FString& Parameter)
{
    FString Error;auto R=FCLPlanetCompiler::TectonicBase();R.BaseSurfaceNormalized=.75;
    if(Parameter==TEXT("review"))
    {
        FString Text;FFileHelper::LoadFileToString(Text,*(FPaths::ProjectSavedDir()/TEXT("LandformTerrainFit/session.json")));TSharedPtr<FJsonObject> O;
        if(!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text),O)||!FCLPlanetRecipe::StaticStruct()->ImportText(*O->GetStringField(TEXT("recipe")),&R,nullptr,PPF_None,GWarn,TEXT("Current terrain review")))return false;
    }
    else
    {
        auto* Source=LoadObject<UCLTerrainTypeAsset>(nullptr,TEXT("/CatalystLandform/TerrainTypes/DA_MountainRidgesSpherical"));if(!Source)return false;
        FCLTerrainRegion Region;Region.Id=FGuid::NewGuid();Region.Name=TEXT("Relative mountain relief");Region.bPlacedLandform=true;R.TerrainRegions.Add(Region);
        if(!Source->TerrainType.ApplyToRegion(R,Region.Id,Error)){AddError(Error);return false;}
    }
    const auto Plan=FCLPlanetCompiler::Compile(R,Error);if(!Plan){AddError(Error);return false;}
    auto Before=MakeShared<FCLCompiledPlanetRecipe>(*Plan);
    for(auto& Region:Before->Regions)if(Region.bPlacedLandform)
    {
        Region.ReliefDatumMeters=Region.Field->BaseHeightMeters;
        for(const auto& L:Region.Field->Layers)if(L.Operation==ECLTerrainOperation::Noise&&L.Blend==ECLNoiseBlend::Override)Region.ReliefDatumMeters=L.Minimum;
    }
    const auto& Placement=Plan->Regions.Last().Placement;const FVector Up=Placement.Orientation.GetAxisZ(),Along=Placement.Orientation.GetAxisX();
    const auto W=SNew(SCLPlanetPreview);const auto Window=SNew(SWindow).Title(FText::FromString(TEXT("Native terrain-relative stamp comparison"))).ClientSize(FVector2D(1100,850))[W];FSlateApplication::Get().AddWindow(Window,true);Window->SlatePrepass();
    W->SetGuides(R.RadialGuides,false);W->SetGlobeGrid(false);
    struct FState{int32 Stage=0;double Start=FPlatformTime::Seconds(),Ready=0;TArray<TSharedPtr<const FCLCompiledPlanetRecipe>> Plans;};auto State=MakeShared<FState>();State->Plans={Before,Plan,Plan->PlacedSurface};W->Rebuild(State->Plans[0]);
    const FString Directory=FPaths::ProjectSavedDir()/TEXT("LandformTerrainFit")/Parameter;IFileManager::Get().MakeDirectory(*Directory,true);
    FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FCLGlobeAwait>([this,W,Window,State,Directory,Up,Along]
    {
        const double Now=FPlatformTime::Seconds();if(Now-State->Start>180){AddError(TEXT("Native terrain contact review timed out"));FSlateApplication::Get().RequestDestroyWindow(Window);return true;}
        const auto P=State->Plans[State->Stage];if(!W->IsSurfaceReady(P)||W->IsUpdating())return false;
        if(State->Ready==0){W->FrameDirectionForTesting(Up,.7);State->Ready=Now;return false;}
        if(Now-State->Ready<1)return false;
        const auto V=W->GetSceneViewport();V->Invalidate();V->Draw(false);FlushRenderingCommands();TArray<FColor> Pixels;
        if(!TestTrue(TEXT("Read native VPP terrain-contact render"),V->ReadPixels(Pixels)&&!Pixels.IsEmpty())){FSlateApplication::Get().RequestDestroyWindow(Window);return true;}
        TArray64<uint8> PNG;FImageUtils::PNGCompressImageArray(V->GetSizeXY().X,V->GetSizeXY().Y,Pixels,PNG);const TCHAR* Names[]={TEXT("before.png"),TEXT("after.png"),TEXT("ground.png")};
        FFileHelper::SaveArrayToFile(PNG,*(Directory/Names[State->Stage]));
        if(++State->Stage==State->Plans.Num()){FSlateApplication::Get().RequestDestroyWindow(Window);return true;}
        State->Ready=0;W->Rebuild(State->Plans[State->Stage]);return false;
    }));return true;
}
#endif
