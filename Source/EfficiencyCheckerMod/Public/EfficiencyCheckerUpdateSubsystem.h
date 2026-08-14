#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "EfficiencyCheckerUpdateSubsystem.generated.h"

class AEfficiencyCheckerBuilding;

/** Parameters for one coalesced checker recalculation. */
struct FEfficiencyCheckerUpdateRequest
{
	bool KeepCustomInput = true;
	bool HasCustomInjectedInput = false;
	float CustomInjectedInput = 0.0f;
	bool KeepCustomOutput = true;
	bool HasCustomRequiredOutput = false;
	float CustomRequiredOutput = 0.0f;
	bool IncludeProductionDetails = false;

	void Merge(const FEfficiencyCheckerUpdateRequest& Newer);
};

/**
 * Server-only scheduler for expensive checker graph traversals.
 *
 * Requests for the same checker are coalesced. A bounded number is then
 * processed per world tick, preventing a large save from producing a single
 * CPU and replication spike while players are connecting.
 */
UCLASS()
class EFFICIENCYCHECKERMOD_API UEfficiencyCheckerUpdateSubsystem final : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	static UEfficiencyCheckerUpdateSubsystem* Get(const UObject* WorldContextObject);

	void Enqueue(AEfficiencyCheckerBuilding* Checker, const FEfficiencyCheckerUpdateRequest& Request);
	void Cancel(AEfficiencyCheckerBuilding* Checker);

	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;
	virtual bool IsTickable() const override;
	virtual void Deinitialize() override;

private:
	/** Four graph traversals per frame is fast enough without creating a load spike. */
	static constexpr int32 MaxUpdatesPerTick = 4;
	/** Stop early when graph traversal already consumed this frame's budget. */
	static constexpr double MaxWorkMillisecondsPerTick = 3.0;

	TArray<TWeakObjectPtr<AEfficiencyCheckerBuilding>> Queue;
	TMap<TWeakObjectPtr<AEfficiencyCheckerBuilding>, FEfficiencyCheckerUpdateRequest> Pending;
	int32 QueueHead = 0;
};

