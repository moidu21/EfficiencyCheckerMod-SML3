#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "TeleportEfficiencyReplicator.h"
#include "TeleportEfficiencySubsystem.generated.h"

class ACommonInfoSubsystem;
class AFGBuildableFactory;
class UWidgetComponent;

USTRUCT()
struct FECMTeleportPanelBinding
{
	GENERATED_BODY()

	UPROPERTY(Transient)
	TWeakObjectPtr<AFGBuildableFactory> Endpoint;

	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<UWidgetComponent>> Panels;

	ETeleportEfficiencyDomain Domain = ETeleportEfficiencyDomain::Item;
	int64 Frequency = 0;
};

/**
 * Optional TeleportItem integration. It never links against TeleportItem:
 * endpoints and their frequency are discovered through MarcioCommonLibs.
 */
UCLASS()
class EFFICIENCYCHECKERMOD_API UECMTeleportEfficiencySubsystem final
	: public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual bool ShouldCreateSubsystem(UObject* Outer) const override;
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;
	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override;
	virtual bool IsTickable() const override;

	/** Returns the replicated frequency snapshot associated with a TeleportItem endpoint. */
	bool TryGetEndpointSnapshot(
		const UObject* Endpoint,
		FTeleportEfficiencySnapshot& OutSnapshot) const;

	/** Places an endpoint's frequency at the head of the existing batched scheduler. */
	bool RequestEndpointRecalculation(const UObject* Endpoint);

private:
	struct FFrequencyWork
	{
		ETeleportEfficiencyDomain Domain = ETeleportEfficiencyDomain::Item;
		int64 Frequency = 0;
	};

	bool IsCheckerFeatureUnlocked() const;
	void ResolveReplicator();
	void RefreshRegistry();
	void ProcessOneFrequency();
	FTeleportEfficiencySnapshot CalculateFrequency(const FFrequencyWork& Work) const;
	void RefreshPanelsBatch();
	void EnsurePanels(FECMTeleportPanelBinding& Binding);
	void DestroyAllPanels();
	void UpdatePanel(UWidgetComponent* Panel, const FTeleportEfficiencySnapshot* Snapshot) const;

	UPROPERTY(Transient)
	TObjectPtr<AECMTeleportEfficiencyReplicator> Replicator;

	UPROPERTY(Transient)
	TArray<FECMTeleportPanelBinding> PanelBindings;

	TArray<FFrequencyWork> FrequencyWork;
	int32 FrequencyWorkIndex = 0;
	int32 PanelRefreshIndex = 0;
	double NextRegistryRefreshSeconds = 0.0;
	bool WasUnlocked = false;
};
