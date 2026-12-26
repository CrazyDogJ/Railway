#include "RailwayTrain.h"

#include "Algo/BinarySearch.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Railway.h"
#include "RailwayRouteGeometry.h"
#include "RailwayRoutePlanner.h"
#include "RailwayDataActor.h"
#include "RailwayWorldSubsystem.h"
#include "RailwayTrackPlacement.h"
#include "UObject/ConstructorHelpers.h"
#if WITH_EDITOR
#include "UObject/Script.h"
#endif

ARailwayTrain::ARailwayTrain()
{
    PrimaryActorTick.bCanEverTick = true;
    SetRootComponent(CreateDefaultSubobject<USceneComponent>(TEXT("Root")));
    Body = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Body"));
    Body->SetupAttachment(RootComponent);
    Body->SetCollisionEnabled(ECollisionEnabled::NoCollision);
    static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
    if (Cube.Succeeded()) Body->SetStaticMesh(Cube.Object);
    Body->SetRelativeScale3D(FVector(2.5, 1, 1));
    Body->SetRelativeLocation(FVector(0, 0, 50));

    bReplicates = true;
#if WITH_EDITORONLY_DATA
    bIsSpatiallyLoaded = false;
#endif
    SetReplicatingMovement(false);
}

ARailwayDataActor* ARailwayTrain::GetRailwayData() const
{
    const auto* Registry = GetRailwaySubsystem();
    if (RailwayData)
    {
        if (!IsValid(RailwayData) || RailwayData->GetWorld() != GetWorld()) return nullptr;
        return !HasActorBegunPlay() || (Registry && Registry->DataActors.Contains(RailwayData.Get())) ? RailwayData.Get() : nullptr;
    }
    return Registry ? Registry->FindDataFor(*this) : nullptr;
}

URailwayWorldSubsystem* ARailwayTrain::GetRailwaySubsystem() const
{
    return UWorld::GetSubsystem<URailwayWorldSubsystem>(GetWorld());
}

void ARailwayTrain::InvalidateTraffic()
{
    if (auto* Registry = GetRailwaySubsystem()) Registry->bTrafficDirty = true;
}

bool ARailwayTrain::GetPreviewLocation_Implementation(FRailwayLeg& PreviewLeg, double& TrackDistance) const
{
    PreviewLeg = {};
    TrackDistance = 0;
    const ARailwayDataActor* Data = GetRailwayData();
    if (!Data || !Data->Network.BuildId.IsValid()) return false;
    if (PreviewBuild != Data->Network.BuildId ||
        !FRailwayRouteSettings::StaticStruct()->CompareScriptStruct(&PreviewSettings, &Route, 0))
    {
        PreviewBuild = Data->Network.BuildId;
        PreviewSettings = Route;
        FRailwayPlan Plan;
        FString Error;
        PreviewSection = CompileRouteSettings(Route, Plan, Error) ? Plan.Sections[0] : FRailwaySection();
    }
    PreviewLeg = PreviewSection.Leg;
    TrackDistance = PreviewSection.EntryDistance;
    return Data->Network.Edges.IsValidIndex(PreviewLeg.EdgeIndex);
}

void ARailwayTrain::OnTrainPoseUpdated_Implementation(const FTransform& TrainTransform)
{
    UpdatePreviewRotation();
}

bool ARailwayTrain::UpdatePreviewRotation_Implementation()
{
    return true;
}

#if WITH_EDITOR
void ARailwayTrain::PostRegisterAllComponents()
{
    Super::PostRegisterAllComponents();
    if (GetWorld() && GetWorld()->WorldType == EWorldType::Editor)
        if (auto* Registry = GetRailwaySubsystem()) Registry->RegisterTrain(*this);
}

void ARailwayTrain::PostUnregisterAllComponents()
{
    if (GetWorld() && GetWorld()->WorldType == EWorldType::Editor)
        if (auto* Registry = GetRailwaySubsystem()) Registry->UnregisterTrain(*this);
    Super::PostUnregisterAllComponents();
}

void ARailwayTrain::RefreshPreview(bool bForceNotify)
{
    FEditorScriptExecutionGuard ScriptGuard;
    FRailwayLeg First;
    double Local = 0;
    const ARailwayDataActor* Data = GetRailwayData();
    if (!Data || !GetPreviewLocation(First, Local) || !Data->Network.Edges.IsValidIndex(First.EdgeIndex)) return;
    const FRailwayEdge& Edge = Data->Network.Edges[First.EdgeIndex];
    FTransform Pose;
    if (Data->SampleTrack({Edge.TrackIndex, Local}, Edge.IsReverse(), Pose))
        ApplyTrainPose(Pose, bForceNotify);
}

void ARailwayTrain::OnConstruction(const FTransform& Transform)
{
    Super::OnConstruction(Transform);
    if (GetWorld() && GetWorld()->WorldType == EWorldType::Editor) RefreshPreview();
}
#endif

void ARailwayTrain::BeginPlay()
{
    if (HasAuthority()) SetReplicateMovement(false); // Also override older Blueprint movement defaults.
    if (auto* Registry = GetRailwaySubsystem()) Registry->RegisterTrain(*this);
    Super::BeginPlay();
    const bool bHasPreset = Route.Mode == ERailwayRouteMode::OrderedTracks ? !Route.Tracks.IsEmpty() :
        (Route.Start.Source.Id.IsValid() || Route.Destination.Source.Id.IsValid());
    if (HasAuthority() && bAutoStart && bHasPreset)
    {
        bWaitingForRailwayData = !GetRailwayData();
        if (!bWaitingForRailwayData) StartRoute();
    }
    if (ActivePlan.Sections.IsEmpty()) OnTrainPoseUpdated(GetActorTransform());
}

void ARailwayTrain::EndPlay(const EEndPlayReason::Type Reason)
{
    if (auto* Registry = GetRailwaySubsystem()) Registry->UnregisterTrain(*this);
    Super::EndPlay(Reason);
}

void ARailwayTrain::SetState(const ERailwayState InState)
{
    if (State != InState)
    {
        const auto PrevState = State;
        State = InState;
        InvalidateTraffic();
        OnStateChanged.Broadcast(PrevState, State);
    }
}

void ARailwayTrain::UpdateVelocity(bool /*bReverse*/) const
{
    if (RootComponent)
    {
        RootComponent->ComponentVelocity = GetActorForwardVector() * Speed;
    }
}

bool ARailwayTrain::IsInService() const
{
    return State == ERailwayState::Running || State == ERailwayState::Dwelling;
}

FName ARailwayTrain::GetStationForState(ERailwayState InState) const
{
    FRailwayStation Current;
    if (InState == ERailwayState::Dwelling && ActivePlan.Stops.IsValidIndex(NextStop - 1) &&
        ResolvePlannedStop(ActivePlan.Stops[NextStop - 1], Current)) return Current.Name;
    return NAME_None;
}

void ARailwayTrain::ClearDriverInputs()
{
    DriveInput = 0.f;
    BrakeInput = 0.f;
}

void ARailwayTrain::ResetMotion()
{
    ClearDriverInputs();
    Speed = 0.f;
    Wait = 0;
    ElapsedDwell = 0;
    bPreLeaveSent = false;
}

void ARailwayTrain::InstallPlan(FRailwayPlan&& Plan)
{
    // 版本同时用于网络配对和委托重入检查。跳过表示“尚未发车”的版本零。
    Plan.NetworkRevision = ActivePlan.NetworkRevision + 1;
    if (Plan.NetworkRevision == 0) Plan.NetworkRevision = 1;
    ActivePlan = MoveTemp(Plan);
    bWaitingForRailwayData = false;
    InvalidateTraffic();
}

void ARailwayTrain::ResetPlan(ERailwayState NewState)
{
    bPosePending = false;
    InstallPlan(FRailwayPlan());
    SectionEnds.Reset();
    ResetMotion();
    Distance = 0;
    Leg = NextStop = 0;
    CurrentStation = NAME_None;
    UpdateVelocity();
    SetState(NewState);
    PublishMoveState(true);
}

bool ARailwayTrain::FailRoute(const FString& Reason)
{
    ResetPlan(ERailwayState::InvalidRoute);
    UE_LOG(LogRailway, Warning, TEXT("%s: %s"), *GetName(), *Reason);
    return false;
}

bool ARailwayTrain::StartRoute()
{
    if (!HasAuthority()) return false;
    FRailwayPlan Plan;
    FString Error;
    if (!CompileRouteSettings(Route, Plan, Error) || !RestartPreparedRouteAtDistance(Plan, 0, Error)) return FailRoute(Error);
    return true;
}

bool ARailwayTrain::BuildRoutePlan(const TArray<FRailwayLeg>& Legs, FRailwayPlan& OutPlan, FString& OutError) const
{
    return Railway::Routing::Build(GetRailwayData(), Legs, TOptional<double>(), OutPlan, OutError);
}

bool ARailwayTrain::FindRoutePlan(const FRailwayTrackLocation& Start, const FRailwayTrackLocation& Destination,
    FRailwayPlan& OutPlan, FString& OutError, bool bStopAtIntermediateStations) const
{
    const ARailwayDataActor* Data = GetRailwayData();
    if (Data) return Data->FindRoutePlan(Start, Destination, OutPlan, OutError, bStopAtIntermediateStations);
    OutPlan = {};
    OutError = TEXT("Select or build this level's railway data");
    return false;
}

bool ARailwayTrain::FindRoutePlanToStation(const FRailwayTrackLocation& Start, int32 StationIndex,
    FRailwayPlan& OutPlan, FString& OutError, bool bStopAtIntermediateStations) const
{
    const ARailwayDataActor* Data = GetRailwayData();
    if (Data) return Data->FindRoutePlanToStation(Start, StationIndex, OutPlan, OutError, bStopAtIntermediateStations);
    OutPlan = {};
    OutError = TEXT("Select or build this level's railway data");
    return false;
}

bool ARailwayTrain::StartPreparedRoute(const FRailwayPlan& Plan, double StartDistance, FString& OutError)
{
    if (!ActivePlan.Sections.IsEmpty()) return ReplacePreparedRoute(Plan, OutError);
    return RestartPreparedRouteAtDistance(Plan, StartDistance, OutError);
}

bool ARailwayTrain::RestartPreparedRouteAtDistance(const FRailwayPlan& Plan, double StartDistance, FString& OutError)
{
    if (!HasAuthority())
    {
        OutError = TEXT("Starting a route requires authority");
        return false;
    }
    FRailwayPreparedPlan Prepared;
    if (!Railway::Routing::Prepare(GetRailwayData(), Plan, StartDistance, Prepared, OutError)) return false;
    for (FRailwayPlannedStop& Stop : Prepared.Plan.Stops) Stop.bServed = false;
    // 严格小于起点的站才算跳过，恰好在起点的多个站仍按顺序服务。
    const int32 StopCursor = Algo::LowerBoundBy(Prepared.Plan.Stops, StartDistance, &FRailwayPlannedStop::Distance);
    const bool bAlreadyAtDestination = Prepared.SectionEnds.Last() == 0.0 && Prepared.Plan.Stops.IsEmpty();
    ResetMotion();
    ActivatePlan(MoveTemp(Prepared), StopCursor,
        bAlreadyAtDestination ? ERailwayState::Finished : ERailwayState::Running);
    return true;
}

void ARailwayTrain::ActivatePlan(FRailwayPreparedPlan&& Prepared, int32 StopCursor, ERailwayState NewState)
{
    InstallPlan(MoveTemp(Prepared.Plan));
    SectionEnds = MoveTemp(Prepared.SectionEnds);
    Distance = Prepared.StartDistance;
    Leg = Prepared.StartSection;
    NextStop = StopCursor;
    CurrentStation = GetStationForState(NewState);
    // An arrival/leave delegate may replace the service inside a substep.
    const uint32 Revision = ActivePlan.NetworkRevision;
    if (bDeferringPose) bPosePending = true;
    else ApplyTrainPose(Prepared.StartPose, true);
    if (ActivePlan.NetworkRevision != Revision) return;
    SetState(NewState);
    PublishMoveState(true);
}

bool ARailwayTrain::MakeDirectPlan(const FRailwayPlan& Plan, int32 DestinationStopIndex, FRailwayPlan& OutPlan)
{
    if (!Plan.Stops.IsValidIndex(DestinationStopIndex)) return false;
    const FRailwayPlannedStop Destination = Plan.Stops[DestinationStopIndex];
    OutPlan = Plan;
    OutPlan.Stops.Reset();
    OutPlan.Stops.Add(Destination);
    OutPlan.bFinishAtLastStop = true;
    OutPlan.NetworkRevision = 0;
    return true;
}

bool ARailwayTrain::GoDirectToStop(int32 DestinationStopIndex, FString& OutError)
{
    if (!HasAuthority() || !IsInService() ||
        DestinationStopIndex < NextStop || !ActivePlan.Stops.IsValidIndex(DestinationStopIndex))
    {
        OutError = TEXT("Select an unserved stop on an active server train");
        return false;
    }
    FRailwayPlan Direct = ActivePlan;
    const FRailwayPlannedStop Destination = Direct.Stops[DestinationStopIndex];
    Direct.Stops.SetNum(NextStop);
    Direct.Stops.Add(Destination);
    Direct.bFinishAtLastStop = true;
    InstallPlan(MoveTemp(Direct));
    PublishMoveState(true);
    OutError.Reset();
    return true;
}

bool ARailwayTrain::ChangeRemainingRoute(const TArray<FRailwayLeg>& NewLegs, FString& OutError)
{
    if (!HasAuthority() || !IsInService() ||
        NewLegs.IsEmpty())
    {
        OutError = TEXT("An active server train and a remaining route are required");
        return false;
    }
    int32 SectionIndex;
    double Local;
    const ARailwayDataActor* Data = GetRailwayData();
    if (!Data || !Railway::Geometry::Locate(Data->Network, ActivePlan, SectionEnds, Distance, SectionIndex, Local))
    {
        OutError = TEXT("Cannot locate the train on its current track");
        return false;
    }
    const FRailwayLeg& Current = ActivePlan.Sections[SectionIndex].Leg;
    if (NewLegs[0].EdgeIndex != Current.EdgeIndex)
    {
        OutError = TEXT("The first leg must match the occupied track and direction");
        return false;
    }
    FRailwayPlan RemainingPlan;
    if (!Railway::Routing::Build(GetRailwayData(), NewLegs, TOptional<double>(Local), RemainingPlan, OutError)) return false;

    // Build 已将占用点裁为剩余行程的起点，含恰好在岔口换轨的情况。
    FRailwayPreparedPlan Prepared;
    if (!Railway::Routing::Prepare(GetRailwayData(), MoveTemp(RemainingPlan), 0, Prepared, OutError) ||
        !ContinuePreparedPlan(MoveTemp(Prepared), true, OutError)) return false;
    Route = {};
    Route.Mode = ERailwayRouteMode::OrderedTracks;
    for (const FRailwayLeg& NewLeg : NewLegs)
    {
        const FRailwayEdge& E = Data->Network.Edges[NewLeg.EdgeIndex];
        const FGuid Id = Data->Network.Tracks[E.TrackIndex].Id;
        if (!Route.Tracks.IsEmpty() && Route.Tracks.Last().Track.Id == Id &&
            Route.Tracks.Last().bReverse == E.IsReverse() && Route.Tracks.Last().ExitDistance == E.StartDistance)
            Route.Tracks.Last().ExitDistance = E.EndDistance;
        else
            Route.Tracks.Add({{Id}, E.IsReverse(), E.StartDistance, E.EndDistance});
    }
    return true;
}

void ARailwayTrain::GetNextStopInfo(double& OutDistanceRemain, FRailwayStation& OutStationInfo) const
{
    OutDistanceRemain = -1;
    OutStationInfo = FRailwayStation();
    if (ActivePlan.Stops.IsValidIndex(NextStop) && ResolvePlannedStop(ActivePlan.Stops[NextStop], OutStationInfo))
        OutDistanceRemain = ActivePlan.Stops[NextStop].Distance - Distance;
}

bool ARailwayTrain::ResolvePlannedStop(const FRailwayPlannedStop& Stop, FRailwayStation& OutStation) const
{
    const ARailwayDataActor* Data = GetRailwayData();
    if (Data && Data->Network.Stations.IsValidIndex(Stop.StationIndex))
    {
        OutStation = Data->Network.Stations[Stop.StationIndex].Definition;
        return true;
    }
    OutStation = FRailwayStation();
    return false;
}

bool ARailwayTrain::SamplePlan(const FRailwayPlan& Plan, double RouteDistance, int32& SectionIndex, double& TrackDistance, FTransform& Pose) const
{
    TArray<double> Ends;
    Railway::Geometry::BuildSectionEnds(Plan, Ends);
    return Railway::Geometry::Sample(GetRailwayData(), Plan, Ends, RouteDistance, SectionIndex, TrackDistance, Pose);
}

bool ARailwayTrain::SampleRoute(double RouteDistance, int32& SectionIndex, double& TrackDistance, FTransform& Pose) const
{
    return Railway::Geometry::Sample(GetRailwayData(), ActivePlan, SectionEnds, RouteDistance, SectionIndex, TrackDistance, Pose);
}

bool ARailwayTrain::UpdateRouteSection()
{
    double TrackDistance;
    const int32 Previous = Leg;
    const ARailwayDataActor* Data = GetRailwayData();
    if (!Data || !Railway::Geometry::Locate(Data->Network, ActivePlan, SectionEnds, Distance, Leg, TrackDistance))
        return FailRoute(FString::Printf(TEXT("Cannot locate active route at %.2f cm"), Distance));
    if (Previous != Leg && IsInService() && ActivePlan.Sections.IsValidIndex(Previous))
    {
        const auto& N = Data->Network;
        const int32 StepIndex = Leg > Previous ? 1 : -1;
        for (int32 I = Previous; I != Leg; I += StepIndex)
        {
            const int32 From = ActivePlan.Sections[I].Leg.EdgeIndex ^ int32(StepIndex < 0);
            const int32 To = ActivePlan.Sections[I + StepIndex].Leg.EdgeIndex ^ int32(StepIndex < 0);
            RememberExit(N, From, To);
            RememberExit(N, To ^ 1, From ^ 1);
        }
    }
    bPosePending = true;
    return true;
}

void ARailwayTrain::ApplyTrainPose(const FTransform& Pose, bool bForceNotify)
{
    TRACE_CPUPROFILER_EVENT_SCOPE(Railway_ApplyTrainPose);
    const bool bMoved = Railway::Placement::ApplyPose(*this, Pose);
    UpdateVelocity();
    if (bMoved || bForceNotify)
    {
        TRACE_CPUPROFILER_EVENT_SCOPE(Railway_OnTrainPoseUpdated);
        OnTrainPoseUpdated(GetActorTransform());
    }
}

void ARailwayTrain::CommitPendingPose()
{
    if (!bPosePending) return;
    bPosePending = false;
    FTransform Pose;
    double TrackDistance;
    int32 Section;
    if (!SampleRoute(Distance, Section, TrackDistance, Pose))
    {
        FailRoute(FString::Printf(TEXT("Cannot sample active route at %.2f cm"), Distance));
        return;
    }
    ApplyTrainPose(Pose);
}

bool ARailwayTrain::CanReverseFromTerminus() const
{
    return DriveMode == ERailwayDriveMode::Manual && BrakeInput == 0 &&
        (ActivePlan.bCabReversed ? -DriveInput : DriveInput) < 0 && Distance > 0 && !ActivePlan.Sections.IsEmpty();
}

bool ARailwayTrain::CanSkipMotion() const
{
    if (Speed != 0 || bWaitingForRailwayData) return false;
    const bool bTraction = DriveMode == ERailwayDriveMode::Manual && DriveInput != 0 && BrakeInput == 0;
    switch (State)
    {
    case ERailwayState::Idle:
    case ERailwayState::InvalidRoute:
        return !bTraction;
    case ERailwayState::Finished:
        return !CanReverseFromTerminus();
    case ERailwayState::Running:
        // Even at zero speed a stop at the current distance must still be served.
        if (DriveMode != ERailwayDriveMode::Manual || bTraction) return false;
        return Distance < (ActivePlan.Stops.IsValidIndex(NextStop) ?
            ActivePlan.Stops[NextStop].Distance : GetServiceEndDistance());
    default:
        return false;
    }
}

void ARailwayTrain::SimulateMotion(double DeltaSeconds)
{
    TRACE_CPUPROFILER_EVENT_SCOPE(Railway_SimulateMotion);
    TGuardValue<bool> Defer(bDeferringPose, true);
    if (bWaitingForRailwayData)
    {
        if (!GetRailwayData()) return;
        StartRoute();
    }
    if (State == ERailwayState::Finished && CanReverseFromTerminus())
        SetState(ERailwayState::Running);
    if (State == ERailwayState::Dwelling && !RefreshDwell()) return;

    while (DeltaSeconds > 0)
    {
        // Consume a whole stationary interval at once. Keep the original substeps
        // for the pre-departure threshold, departure and any remaining travel.
        if (State == ERailwayState::Dwelling)
        {
            const bool bLastStop = ActivePlan.bFinishAtLastStop && NextStop == ActivePlan.Stops.Num();
            const bool bWaitingForDriver = bPreLeaveSent && !bLastStop && DriveMode == ERailwayDriveMode::Manual &&
                (DriveInput == 0 || BrakeInput > 0) && (NextStop != ActivePlan.Stops.Num() || Distance != GetRouteLength());
            if (bWaitingForDriver || bLastStop ||
                (Wait > DeltaSeconds && (bPreLeaveSent || Wait - DeltaSeconds > FMath::Max(0.f, PreStationLeaveTime))))
            {
                AdvanceDwell(DeltaSeconds);
                break;
            }
        }
        const double Dt = FMath::Min(DeltaSeconds, 1.0 / 60.0);
        if (IsInService()) Step(Dt);
        else if ((State == ERailwayState::Idle || State == ERailwayState::InvalidRoute) &&
            (Speed != 0 || (DriveMode == ERailwayDriveMode::Manual && DriveInput != 0 && BrakeInput == 0)))
        {
            if (State == ERailwayState::InvalidRoute) SetState(ERailwayState::Idle);
            StepFree(Dt);
            if (State == ERailwayState::InvalidRoute) break;
        }
        else break;
        DeltaSeconds -= Dt;
    }
}

void ARailwayTrain::Tick(float DeltaSeconds)
{
    Super::Tick(DeltaSeconds);
#if WITH_EDITOR
    if (GetWorld()->WorldType == EWorldType::Editor)
    {
        RefreshPreview(false);
        return;
    }
#endif
    if (HasAuthority())
    {
        if (CanSkipMotion())
        {
            if (NotifiedStop == INDEX_NONE || NotifiedState != State) PublishMoveState(false);
            return;
        }
        SimulateMotion(DeltaSeconds);
        CommitPendingPose();
        PublishMoveState(false);
    }
    else
    {
        TickClientPresentation();
    }
}
