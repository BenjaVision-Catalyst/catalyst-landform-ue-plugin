#pragma once

#include "CoreMinimal.h"
#include "CLBaseVolume.generated.h"

/** Feature sizes and strengths scale with the physical base sphere radius. */
USTRUCT(BlueprintType)
struct CATALYSTLANDFORM_API FCLBaseVolumeSettings
{
    GENERATED_BODY()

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
    double Radius = 0;
    double Relief = 0;
    double Warp = 0;
    double BroadSize = 0;
    double DetailSize = 0;
    double InverseGradientBound = 1;
    uint32 Seed = 0;
};
