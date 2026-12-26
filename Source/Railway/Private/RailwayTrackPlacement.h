#pragma once

#include "CoreMinimal.h"

class AActor;
namespace Railway::Placement
{
    bool ApplyPose(AActor& Actor, const FTransform& Pose, double PositionTolerance = .0001, double RotationTolerance = .000001);
}
