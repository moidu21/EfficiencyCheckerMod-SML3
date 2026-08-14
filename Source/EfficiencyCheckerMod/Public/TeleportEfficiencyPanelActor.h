#pragma once

#include "CoreMinimal.h"
#include "FGUseableInterface.h"
#include "GameFramework/Actor.h"
#include "TeleportEfficiencyPanelActor.generated.h"

class AFGBuildableFactory;
class UWidgetComponent;

/** Local transient interaction surface for a TeleportItem frequency panel. */
UCLASS(Transient, NotBlueprintable)
class EFFICIENCYCHECKERMOD_API AECMTeleportEfficiencyPanelActor final
	: public AActor, public IFGUseableInterface
{
	GENERATED_BODY()

public:
	AECMTeleportEfficiencyPanelActor();
	void Initialize(AFGBuildableFactory* InEndpoint, UClass* InWidgetClass);
	UWidgetComponent* GetPanelComponent() const { return PanelComponent; }

	virtual void UpdateUseState_Implementation(AFGCharacterPlayer*, const FVector&, UPrimitiveComponent*, FUseState&) override;
	virtual void OnUse_Implementation(AFGCharacterPlayer*, const FUseState&) override;
	virtual void OnUseStop_Implementation(AFGCharacterPlayer*, const FUseState&) override;
	virtual bool IsUseable_Implementation() const override;
	virtual bool ShouldBlockInteraction_Implementation(AFGCharacterPlayer*, const FHitResult&) const override;
	virtual void StartIsLookedAt_Implementation(AFGCharacterPlayer*, const FUseState&) override;
	virtual FText GetLookAtDecription_Implementation(AFGCharacterPlayer*, const FUseState&) const override;
	virtual void StopIsLookedAt_Implementation(AFGCharacterPlayer*, const FUseState&) override;
	virtual void RegisterInteractingPlayer_Implementation(AFGCharacterPlayer*) override;
	virtual void UnregisterInteractingPlayer_Implementation(AFGCharacterPlayer*) override;

protected:
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;

private:
	UFUNCTION()
	void HandleEndpointDestroyed(AActor* DestroyedActor);

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> SceneRoot;
	UPROPERTY(Transient)
	TObjectPtr<UWidgetComponent> PanelComponent;
	UPROPERTY(Transient)
	TWeakObjectPtr<AFGBuildableFactory> Endpoint;
};
