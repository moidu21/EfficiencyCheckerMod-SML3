#include "EfficiencyCheckerUpdateSubsystem.h"

#include "EfficiencyCheckerBuilding.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"

void FEfficiencyCheckerUpdateRequest::Merge(const FEfficiencyCheckerUpdateRequest& Newer)
{
	// A request explicitly changing a custom override must not be erased by a
	// later automatic refresh which merely asks to keep the current override.
	if (!Newer.KeepCustomInput)
	{
		KeepCustomInput = false;
		HasCustomInjectedInput = Newer.HasCustomInjectedInput;
		CustomInjectedInput = Newer.CustomInjectedInput;
	}
	if (!Newer.KeepCustomOutput)
	{
		KeepCustomOutput = false;
		HasCustomRequiredOutput = Newer.HasCustomRequiredOutput;
		CustomRequiredOutput = Newer.CustomRequiredOutput;
	}
	IncludeProductionDetails |= Newer.IncludeProductionDetails;
}

UEfficiencyCheckerUpdateSubsystem* UEfficiencyCheckerUpdateSubsystem::Get(
	const UObject* WorldContextObject)
{
	if (!IsValid(WorldContextObject) || !GEngine)
	{
		return nullptr;
	}
	UWorld* World = GEngine->GetWorldFromContextObject(
		WorldContextObject, EGetWorldErrorMode::ReturnNull);
	return World ? World->GetSubsystem<UEfficiencyCheckerUpdateSubsystem>() : nullptr;
}

void UEfficiencyCheckerUpdateSubsystem::Enqueue(
	AEfficiencyCheckerBuilding* Checker,
	const FEfficiencyCheckerUpdateRequest& Request)
{
	if (!IsValid(Checker) || !Checker->HasAuthority())
	{
		return;
	}

	const TWeakObjectPtr<AEfficiencyCheckerBuilding> Key(Checker);
	if (FEfficiencyCheckerUpdateRequest* Existing = Pending.Find(Key))
	{
		Existing->Merge(Request);
		return;
	}

	Pending.Add(Key, Request);
	Queue.Add(Key);
}

void UEfficiencyCheckerUpdateSubsystem::Cancel(AEfficiencyCheckerBuilding* Checker)
{
	if (Checker)
	{
		Pending.Remove(TWeakObjectPtr<AEfficiencyCheckerBuilding>(Checker));
	}
}

void UEfficiencyCheckerUpdateSubsystem::Tick(float DeltaTime)
{
	UWorld* World = GetWorld();
	if (!World || World->GetNetMode() == NM_Client)
	{
		return;
	}

	const double StartSeconds = FPlatformTime::Seconds();
	int32 Processed = 0;
	while (QueueHead < Queue.Num() && Processed < MaxUpdatesPerTick)
	{
		const TWeakObjectPtr<AEfficiencyCheckerBuilding> Key = Queue[QueueHead++];
		FEfficiencyCheckerUpdateRequest Request;
		if (!Pending.RemoveAndCopyValue(Key, Request))
		{
			continue;
		}

		if (AEfficiencyCheckerBuilding* Checker = Key.Get())
		{
			Checker->ExecuteScheduledUpdate(
				Request.KeepCustomInput,
				Request.HasCustomInjectedInput,
				Request.CustomInjectedInput,
				Request.KeepCustomOutput,
				Request.HasCustomRequiredOutput,
				Request.CustomRequiredOutput,
				Request.IncludeProductionDetails);
			++Processed;
		}

		if (Processed > 0 &&
			(FPlatformTime::Seconds() - StartSeconds) * 1000.0 >= MaxWorkMillisecondsPerTick)
		{
			break;
		}
	}

	// Compact only occasionally. This keeps dequeue O(1) while avoiding an
	// ever-growing array when a server runs for days.
	if (QueueHead > 1024 && QueueHead * 2 >= Queue.Num())
	{
		Queue.RemoveAt(0, QueueHead, EAllowShrinking::No);
		QueueHead = 0;
	}
}

TStatId UEfficiencyCheckerUpdateSubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UEfficiencyCheckerUpdateSubsystem, STATGROUP_Tickables);
}

bool UEfficiencyCheckerUpdateSubsystem::IsTickable() const
{
	const UWorld* World = GetWorld();
	return !IsTemplate() && World && World->GetNetMode() != NM_Client && Pending.Num() > 0;
}

void UEfficiencyCheckerUpdateSubsystem::Deinitialize()
{
	Queue.Empty();
	Pending.Empty();
	QueueHead = 0;
	Super::Deinitialize();
}

