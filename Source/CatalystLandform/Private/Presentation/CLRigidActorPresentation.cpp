#include "Presentation/CLRigidActorPresentation.h"
#include "Presentation/CLPlanetProjection.h"
#include "Presentation/CLPresentationTransform.h"
#include "Components/MeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Engine/World.h"
#include "GroomComponent.h"
#include "UObject/UnrealType.h"

struct FCLRigidActorPresentation::FImpl
{
    struct FVisual
    {
        TWeakObjectPtr<UMeshComponent> Source, Copy;
        bool MainPass=true, DepthPass=true, Shadow=true;
        bool bFollowGroomAttachment = false;
        bool bUseGroomSkinSpace = false;
        uint64 LastGroomUpdate = MAX_uint64;
        EVisibilityBasedAnimTickOption AnimTick=EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
    };
    TWeakObjectPtr<AActor> Source, Actor;
    TArray<FVisual> Visuals;
    double NextDiscovery=0;
    bool bReplaceSource = true;
    void Restore(FVisual& V)
    {
        if(auto* C=V.Source.Get(); C && bReplaceSource)
        {
            C->SetRenderInMainPass(V.MainPass);C->SetRenderInDepthPass(V.DepthPass);C->SetCastShadow(V.Shadow);
            if(auto* S=Cast<USkeletalMeshComponent>(C))S->VisibilityBasedAnimTickOption=V.AnimTick;
        }
        if(auto* C=V.Copy.Get())C->DestroyComponent();
    }
    bool Discover(FString& Error)
    {
        auto* RootSource=Source.Get();auto* Owner=Actor.Get();
        if(!RootSource||!Owner){Error=TEXT("Rigid presentation source retired");return false;}
        TArray<AActor*> Actors{RootSource};
        TArray<AActor*> Attached;
        RootSource->GetAttachedActors(Attached, true, true);
        for (AActor* Candidate : Attached)
        {
            // Follow actual component attachments. Stale child lists may also
            // contain actors from earlier attachment or movement-base changes.
            for (AActor* Parent = Candidate->GetAttachParentActor(); Parent; Parent = Parent->GetAttachParentActor())
            {
                if (Parent == RootSource)
                {
                    Actors.Add(Candidate);
                    break;
                }
            }
        }
        for(auto* A:Actors)
        {
            TInlineComponentArray<UMeshComponent*> Components(A);
            for(auto* C:Components)
            {
                if(!C->IsRegistered()||(!C->IsA<USkeletalMeshComponent>()&&!C->IsA<UStaticMeshComponent>()&&!C->IsA<UGroomComponent>()))continue;
                if(Visuals.ContainsByPredicate([&](const FVisual& V){return V.Source.Get()==C;}))continue;
                // Hidden animation/equipment drivers remain canonical and never acquire a visible copy.
                if(!C->IsVisible()||C->bHiddenInGame)continue;
                if(Visuals.Num()>=256){Error=TEXT("Rigid actor presentation exceeds 256 visual components");return false;}
                // Never duplicate a live component: transient animation/deformer/groom
                // instances belong to the canonical mesh and must not enter another actor.
                auto* Copy=NewObject<UMeshComponent>(Owner,C->GetClass(),MakeUniqueObjectName(Owner,C->GetClass(),C->GetFName()),RF_Transient);
                for(TFieldIterator<FProperty> It(C->GetClass());It;++It)
                {
                    auto* P=*It;
                    if(!P->HasAnyPropertyFlags(CPF_Edit)||P->HasAnyPropertyFlags(CPF_Transient|CPF_InstancedReference|CPF_ContainsInstancedReference))continue;
                    // Do not copy native structs such as BodyInstance or tick functions:
                    // their unreflected members can contain live physics/tick ownership.
                    const auto Value=[](const FProperty* V){return V->IsA<FNumericProperty>()||V->IsA<FBoolProperty>()||V->IsA<FEnumProperty>()||V->IsA<FNameProperty>()||V->IsA<FStrProperty>()||V->IsA<FObjectPropertyBase>();};
                    const auto* Array=CastField<FArrayProperty>(P);
                    if(Value(P)||(Array&&Value(Array->Inner)))P->CopyCompleteValue_InContainer(Copy,C);
                }
                if(auto* Groom=Cast<UGroomComponent>(Copy))
                {
                    const auto* Original=CastChecked<UGroomComponent>(C);
                    Groom->GroomGroupsDesc=Original->GroomGroupsDesc;
                    Groom->SimulationSettings=Original->SimulationSettings;
                    if (!bReplaceSource)
                    {
                        // Keep the groom's guide deformation in both views, but
                        // evaluate it relative to the same head pose. World
                        // forces and portal motion would bend the copies differently.
                        auto& Settings = Groom->SimulationSettings;
                        Settings.SolverSettings.bEnableSimulation = !Settings.bOverrideSettings
                            || Settings.SolverSettings.bEnableSimulation;
                        Settings.bOverrideSettings = true;
                        Settings.SimulationSetup.bLocalSimulation = true;
                        Settings.SimulationSetup.LinearVelocityScale = 0.f;
                        Settings.SimulationSetup.AngularVelocityScale = 0.f;
                        Settings.ExternalForces.GravityVector = FVector::ZeroVector;
                        Settings.ExternalForces.AirVelocity = FVector::ZeroVector;
                    }
                }
                const auto& Data=C->GetCustomPrimitiveData().Data;
                if(!Data.IsEmpty())Copy->SetCustomPrimitiveDataFloatArray(0,Data);
                // A follower consumes the source's final pose, including facial processing.
                // It never evaluates a second main or post-process animation graph.
                if(auto* Skin=Cast<USkeletalMeshComponent>(Copy))
                {
                    Skin->SetEnableAnimation(false);Skin->SetDisablePostProcessBlueprint(true);Skin->SetAnimInstanceClass(nullptr);
                    Skin->MorphTargetWeights=CastChecked<USkeletalMeshComponent>(C)->MorphTargetWeights;
                    Skin->VisibilityBasedAnimTickOption=EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
                    Skin->SetComponentTickEnabled(false);
                }
                Copy->ClearFlags(RF_Transactional);Copy->SetFlags(RF_Transient);Copy->SetIsReplicated(false);
                Copy->DetachFromComponent(FDetachmentTransformRules::KeepWorldTransform);
                Copy->SetAbsolute(true,true,true);Copy->SetupAttachment(Owner->GetRootComponent());
                Copy->SetCollisionEnabled(ECollisionEnabled::NoCollision);Copy->SetGenerateOverlapEvents(false);
                Copy->SetSimulatePhysics(false);Copy->SetCanEverAffectNavigation(false);
                Owner->AddInstanceComponent(Copy);
                FVisual V;V.Source=C;V.Copy=Copy;V.MainPass=C->bRenderInMainPass;V.DepthPass=C->bRenderInDepthPass;V.Shadow=C->CastShadow;
                if (bReplaceSource)
                {
                    if (auto* Skin = Cast<USkeletalMeshComponent>(C))
                    {
                        V.AnimTick = Skin->VisibilityBasedAnimTickOption;
                        Skin->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;
                    }
                    C->SetRenderInMainPass(false);
                    C->SetRenderInDepthPass(false);
                    C->SetCastShadow(false);
                }
                Visuals.Add(V);
            }
        }
        // Groom binding finds its skeletal parent in this visual actor, never a simulation mesh.
        for(auto& V:Visuals)if(auto* C=V.Copy.Get();C&&!C->IsRegistered())
        {
            auto* Original=V.Source.Get();auto* Parent=Original?Original->GetAttachParent():nullptr;
            if (auto* Link = Visuals.FindByPredicate([&](const FVisual& P){return P.Source.Get() == Parent;}))
            {
                C->SetupAttachment(Link->Copy.Get(), Original->GetAttachSocketName());
                if (auto* Groom = Cast<UGroomComponent>(C); !bReplaceSource && Groom)
                {
                    // A bound groom already follows the face skin. Keep its
                    // presentation in that space so the facial attachment
                    // cannot introduce separate motion at the portal.
                    V.bUseGroomSkinSpace = Groom->BindingAsset && Groom->GroomAsset
                        && Groom->GroomAsset->GetBindingType(0, 0) == EGroomBindingType::Skinning;
                    if (V.bUseGroomSkinSpace)
                    {
                        Groom->AttachmentName.Reset();
                        C->SetupAttachment(Link->Copy.Get());
                    }
                    C->SetAbsolute(false, false, false);
                    C->SetRelativeTransform(V.bUseGroomSkinSpace ? FTransform::Identity : Original->GetRelativeTransform());
                    V.bFollowGroomAttachment = true;
                }
            }
            // Disabled-animation meshes must allocate their own reference buffers
            // during registration before becoming followers (UE 5.8 ResetToRefPose).
            C->RegisterComponent();
            if (V.bFollowGroomAttachment)
                C->SetComponentTickEnabled(false);
            if(auto* Skin=Cast<USkeletalMeshComponent>(C))
                Skin->SetLeaderPoseComponent(CastChecked<USkeletalMeshComponent>(Original),true,false);
        }
        Error.Reset();return true;
    }
};
FCLRigidActorPresentation::FCLRigidActorPresentation():Impl(MakeUnique<FImpl>()){}
TUniquePtr<FCLRigidActorPresentation> FCLRigidActorPresentation::TryCreate(AActor& Source,FString& Error,bool bReplaceSource)
{
    if(!Source.GetWorld()||Source.IsActorBeingDestroyed()){Error=TEXT("Rigid presentation needs a live world actor");return nullptr;}
    TUniquePtr<FCLRigidActorPresentation> P(new FCLRigidActorPresentation());P->Impl->Source=&Source;
    P->Impl->bReplaceSource = bReplaceSource;
    FActorSpawnParameters Params;Params.ObjectFlags|=RF_Transient;Params.SpawnCollisionHandlingOverride=ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
    auto* Actor=Source.GetWorld()->SpawnActor<AActor>(AActor::StaticClass(),FTransform::Identity,Params);P->Impl->Actor=Actor;
    if(!Actor){Error=TEXT("Cannot create visual presentation actor");return nullptr;}
    Actor->SetReplicates(false);Actor->Tags.Add(TEXT("CL.RenderOnly"));
    auto* Root=NewObject<USceneComponent>(Actor);Actor->SetRootComponent(Root);Root->SetMobility(EComponentMobility::Movable);Root->RegisterComponent();
    if(!P->Impl->Discover(Error))return nullptr;
    return P;
}
FCLRigidActorPresentation::~FCLRigidActorPresentation()
{
    for(auto& V:Impl->Visuals)Impl->Restore(V);
    if(auto* A=Impl->Actor.Get())A->Destroy();
}
bool FCLRigidActorPresentation::Update(const FCLPlanetProjection& Projection,FString& Error)
{
    return UpdateMapped(Projection, FTransform::Identity, Error);
}

bool FCLRigidActorPresentation::UpdateMapped(const FCLPlanetProjection& Projection, const FTransform& Mapping, FString& Error)
{
    auto* Source=Impl->Source.Get();if(!Source||Source->IsActorBeingDestroyed()){Error=TEXT("Rigid presentation source retired");return false;}
    const double Now=Source->GetWorld()->GetTimeSeconds();
    for(int32 I=Impl->Visuals.Num()-1;I>=0;--I)if(!Impl->Visuals[I].Source.IsValid()||!Impl->Visuals[I].Copy.IsValid())
    {Impl->Restore(Impl->Visuals[I]);Impl->Visuals.RemoveAt(I);}
    if(Now>=Impl->NextDiscovery){if(!Impl->Discover(Error))return false;Impl->NextDiscovery=Now+.25;}
    const auto Canonical=Source->GetActorTransform();FVector Position=FVector::ZeroVector;FQuat Rotation=FQuat::Identity;
    const FTransform Mapped = Canonical * Mapping;
    const bool Inside = FCLPresentationTransform::TryProjectCamera(
        Projection, Mapped.GetLocation(), Mapped.GetRotation(), Position, Rotation);
    const FTransform Presented(Rotation,Position,Canonical.GetScale3D());
    if(Inside)Impl->Actor->SetActorTransform(Presented);
    for(auto& V:Impl->Visuals)
    {
        auto* C=V.Source.Get();auto* Copy=V.Copy.Get();if(!C||!Copy)continue;
        Copy->SetVisibility(C->IsVisible(),false);Copy->SetHiddenInGame(!Inside||C->bHiddenInGame||C->GetOwner()->IsHidden(),false);
        if(!Inside)continue;
        if (!Impl->bReplaceSource)
        {
            // The two portal views share appearance updates, including dynamic face materials.
            for (int32 Index = 0; Index < C->GetNumMaterials(); ++Index)
            {
                UMaterialInterface* Material = C->GetMaterial(Index);
                if (Copy->GetMaterial(Index) != Material)
                    Copy->SetMaterial(Index, Material);
            }
        }
        // One rigid frame for the whole assembly preserves body/clothing/hair/equipment relationships.
        if (V.bFollowGroomAttachment)
        {
            auto* Groom = CastChecked<UGroomComponent>(Copy);
            if (!V.bUseGroomSkinSpace)
                Groom->SetRelativeTransform(C->GetRelativeTransform());
            if (V.LastGroomUpdate != GFrameCounter)
            {
                // Swap the groom's skinning buffers after publishing its face
                // pose. The normal tick runs before the portal projection.
                Groom->TickComponent(0.f, LEVELTICK_All, &Groom->PrimaryComponentTick);
                V.LastGroomUpdate = GFrameCounter;
            }
        }
        else
            Copy->SetWorldTransform(C->GetComponentTransform().GetRelativeTransform(Canonical) * Presented,
                false, nullptr, ETeleportType::TeleportPhysics);
        if(auto* Skin=Cast<USkeletalMeshComponent>(Copy))
        {
            const auto* Original=CastChecked<USkeletalMeshComponent>(C);
            // Snapshot final morph values; no animation instance exists on the copy.
            Skin->MorphTargetWeights=Original->MorphTargetWeights;
            Skin->ActiveMorphTargets=Original->ActiveMorphTargets;
            Skin->UpdateLODStatus();Skin->MarkRenderDynamicDataDirty();
        }
        Copy->SetCastShadow(V.Shadow);Copy->SetRenderInMainPass(V.MainPass);Copy->SetRenderInDepthPass(V.DepthPass);
    }
    if(!Source->GetActorTransform().Equals(Canonical,0)){Error=TEXT("Presentation changed canonical actor pose");return false;}
    Error.Reset();return true;
}
void FCLRigidActorPresentation::GetSourcePrimitives(TArray<TWeakObjectPtr<UPrimitiveComponent>>& Out) const
{
    for (const auto& Visual : Impl->Visuals)
    {
        if (auto* Source = Visual.Source.Get())
            Out.AddUnique(Source);
    }
}

int32 FCLRigidActorPresentation::NumVisuals()const{return Impl->Visuals.Num();}
AActor* FCLRigidActorPresentation::GetVisualActor()const{return Impl->Actor.Get();}
