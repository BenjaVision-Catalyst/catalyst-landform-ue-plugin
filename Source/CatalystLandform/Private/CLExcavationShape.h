#pragma once

#include "CoreMinimal.h"
#include "Shape/VoxelShape.h"
#include "CLExcavationShape.generated.h"

// Transient immutable VPP snapshot. Adjacent regions include the same
// boundary samples. A region edge is never a surface in the excavation.
USTRUCT(meta=(Hidden))
struct FCLExcavationShape final : public FVoxelShape
{
    GENERATED_BODY()
    GENERATED_VIRTUAL_STRUCT_BODY()

    static constexpr int32 Divisions = 4;
    static constexpr int32 Width = 8 * Divisions;
    static constexpr int32 Stride = Width + 1;
    static constexpr int32 Count = Stride * Stride * Stride;

    UPROPERTY()
    double Step = 0.;

    // Signed distances in 1/256ths of a grid interval.
    UPROPERTY()
    TArray<int16> Field;

    virtual FVoxelBox GetLocalBounds() const override;
    virtual void Sample(TVoxelArrayView<float> Distances, const FVoxelDoubleVectorBuffer& Positions) const override;
    float Distance(const FVector& P) const;
    static int32 Index(int32 X, int32 Y, int32 Z) { return X + Stride * (Y + Stride * Z); }
};
