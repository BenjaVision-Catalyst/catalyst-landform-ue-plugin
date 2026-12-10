#pragma once

#include "CoreMinimal.h"
#include "CLBaseVolume.generated.h"

/** Feature sizes and strengths scale with the physical base sphere radius. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLBaseVolumeSettings
{
    GENERATED_BODY()

    static constexpr int32 CurrentProfileVersion = 3;

    // Old volume recipes omit this field and retain their original evaluator.
    UPROPERTY()
    int32 ProfileVersion = 1;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume")
    int32 Seed = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax="1"))
    double Character = .5;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin=".005", ClampMax="2"))
    double BroadFeatureRadiusFraction = .38;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin=".001", ClampMax="1"))
    double DetailFeatureRadiusFraction = .045;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax=".3"))
    double ReliefRadiusFraction = .085;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax=".25"))
    double WarpRadiusFraction = .035;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax="1"))
    double BasinStrength = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax="1"))
    double RidgeStrength = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax="1"))
    double ShelfStrength = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Volume", meta=(ClampMin="0", ClampMax="1"))
    double CragStrength = 0;

    void ApplyCharacter(double Value);
};

/** Immutable body-space field. Sample returns a conservative signed distance bound in metres. */
class CATALYSTLANDFORM_API FCLCompiledBaseVolume
{
public:
    static TSharedPtr<const FCLCompiledBaseVolume> Compile(
        const FCLBaseVolumeSettings&, int32 PlanetSeed, double BaseRadius, double OuterRadius, FString&);

    double Sample(const FVector3d& PositionMeters) const;
    double OuterSolidRadius() const { return Radius + Relief; }

private:
    FVector3d WarpPosition(const FVector3d& Position, const FVector3d& BroadPosition) const;
    double SampleLandforms(const FVector3d& Position, const FVector3d& BroadPosition) const;
    double SampleRegionalLandforms(const FVector3d& Position, const FVector3d& BroadPosition) const;

    double Radius = 0;
    double Relief = 0;
    double Warp = 0;
    double BroadSize = 0;
    double DetailSize = 0;
    double InverseGradientBound = 1;
    double BasinStrength = 0;
    double RidgeStrength = 0;
    double ShelfStrength = 0;
    double CragStrength = 0;
    int32 ProfileVersion = 1;
    uint32 Seed = 0;
};
