#include "RailwayTrain.h"

#include "Engine/World.h"
#include "GameFramework/GameStateBase.h"
#include "Net/UnrealNetwork.h"
#include "RailwayRouteGeometry.h"

void ARailwayTrain::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
    Super::GetLifetimeReplicatedProps(OutLifetimeProps);
    DOREPLIFETIME(ThisClass, ActivePlan);
    DOREPLIFETIME(ThisClass, TrainMoveState);
    DOREPLIFETIME(ThisClass, DriveMode);
    DOREPLIFETIME(ThisClass, Turnouts);
    DOREPLIFETIME(ThisClass, DriveInput);
    DOREPLIFETIME(ThisClass, BrakeInput);
}

void ARailwayTrain::PublishMoveState(bool bForce)
{
    if (!HasAuthority()) return;
    const bool bTrackChanged = NotifiedPlanRevision != ActivePlan.NetworkRevision || NotifiedLeg != Leg;
    NotifiedLeg = Leg;
    if (NotifiedPlanRevision != ActivePlan.NetworkRevision || NotifiedStop != NextStop || NotifiedState != State)
    {
        NotifiedPlanRevision = ActivePlan.NetworkRevision;
        NotifiedStop = NextStop;
        NotifiedState = State;
        OnRailwayTimetableChanged.Broadcast();
    }
    if (bTrackChanged) OnRailwayTrackChanged.Broadcast();
    if (GetNetMode() == NM_Standalone) return;
    const double Now = GetWorld()->GetTimeSeconds();
    const double DwellEnd = State == ERailwayState::Dwelling ? Now + Wait : 0;
    const bool bDwellEdited = State == ERailwayState::Dwelling &&
        (Wait > 0 || TrainMoveState.DwellEndTime > Now) && !FMath::IsNearlyEqual(DwellEnd, TrainMoveState.DwellEndTime, .02);
    // A parked train may skip every subsequent motion tick. Never rate-limit
    // the last position or the zero velocity that ends interpolation.
    const bool bStopped = Speed == 0 && (TrainMoveState.Speed != 0 || TrainMoveState.Distance != Distance);
    const bool bTransition = bStopped || TrainMoveState.PlanRevision != ActivePlan.NetworkRevision ||
        TrainMoveState.State != State || TrainMoveState.NextStop != NextStop ||
        TrainMoveState.StationName != CurrentStation || bDwellEdited;

    // 巡航按配置的频率发送；换线和停站游标变化立即发送。
    const bool bSendMotion = Speed != 0 && (State == ERailwayState::Running || State == ERailwayState::Idle);
    if (!bForce && !bTransition &&
        (!bSendMotion || Now - TrainMoveState.ServerTime < 1.0 / FMath::Clamp(SnapshotRateHz, 1.f, 60.f)))
        return;

    TrainMoveState.PlanRevision = ActivePlan.NetworkRevision;
    TrainMoveState.ServerTime = Now;
    TrainMoveState.Distance = Distance;
    TrainMoveState.Speed = Speed;
    TrainMoveState.State = State;
    TrainMoveState.NextStop = NextStop;
    TrainMoveState.DwellEndTime = DwellEnd;
    TrainMoveState.StationName = CurrentStation;
    if (bForce || bTransition) ForceNetUpdate();
}

void ARailwayTrain::OnRep_ActivePlan()
{
    bClientPresentationPending = true;
    ++TimetableUpdateSerial;
    Railway::Geometry::BuildSectionEnds(ActivePlan, SectionEnds);
    OnRailwayTimetableChanged.Broadcast();
}

void ARailwayTrain::OnRep_TrainMoveState()
{
    MoveBuffer.Push(TrainMoveState);
    bClientPresentationPending = true;
}

void ARailwayTrain::TickClientPresentation()
{
    if (!bClientPresentationPending && Wait <= 0) return;
    const AGameStateBase* Clock = GetWorld()->GetGameState();
    if (!Clock) return;

    const double RequestedTime = Clock->GetServerWorldTimeSeconds() - FMath::Clamp(InterpolationDelay, 0.f, .5f);
    if (!bClientPresentationPending)
    {
        Wait = FMath::Max(0.0, TrainMoveState.DwellEndTime - FMath::Max(TrainMoveState.ServerTime, RequestedTime));
        return;
    }
    FRailwayMoveState Sample;
    // 两个 RepNotify 的顺序没有保证，在显示时按版本配对。
    if (!MoveBuffer.Sample(ActivePlan.NetworkRevision, RequestedTime, Sample)) return;

    const bool bPlanChanged = PresentedPlanRevision != Sample.PlanRevision;
    const bool bNeedsPose = !ActivePlan.Sections.IsEmpty() && (bPlanChanged || Sample.Distance != Distance);
    FTransform Pose;
    int32 SectionIndex = Leg;
    if (!ActivePlan.Sections.IsEmpty())
    {
        double TrackDistance;
        if (bNeedsPose && !SampleRoute(Sample.Distance, SectionIndex, TrackDistance, Pose)) return;
    }
    else if (Sample.State != ERailwayState::Idle && Sample.State != ERailwayState::InvalidRoute)
    {
        return;
    }
    else SectionIndex = 0;

    const bool bTrackChanged = bPlanChanged || Leg != SectionIndex;
    const bool bNewTimetable = bPlanChanged || NextStop != Sample.NextStop || State != Sample.State;
    MoveBuffer.MarkPresented(Sample.ServerTime);
    bClientPresentationPending = Sample.ServerTime < TrainMoveState.ServerTime;
    PresentedPlanRevision = Sample.PlanRevision;
    Leg = SectionIndex;
    Distance = Sample.Distance;
    Speed = Sample.Speed;
    NextStop = Sample.NextStop;
    const bool bDwelling = Sample.State == ERailwayState::Dwelling;
    Wait = bDwelling ? FMath::Max(0.0, Sample.DwellEndTime - FMath::Max(Sample.ServerTime, RequestedTime)) : 0;
    CurrentStation = bDwelling ? Sample.StationName : NAME_None;
    if (bNeedsPose) ApplyTrainPose(Pose, bPlanChanged);
    else UpdateVelocity();
    SetState(Sample.State);
    if (bNewTimetable) OnRailwayTimetableChanged.Broadcast();
    if (bTrackChanged) OnRailwayTrackChanged.Broadcast();
}
