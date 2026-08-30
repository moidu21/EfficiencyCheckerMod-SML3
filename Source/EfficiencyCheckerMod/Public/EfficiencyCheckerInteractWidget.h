#pragma once

#include "CoreMinimal.h"
#include "UI/FGInteractWidget.h"
#include "Logic/MachineStatusIncludeType.h"
#include "Logic/ProductionDetail.h"

#include "EfficiencyCheckerInteractWidget.generated.h"

/**
 * Runs the Efficiency Checker popup initialization from UFGInteractWidget::Init.
 * In recent game builds mInteractObject is assigned after UUserWidget::Construct,
 * while the legacy Blueprint popup still initializes itself from Construct.
 */
UCLASS()
class EFFICIENCYCHECKERMOD_API UEfficiencyCheckerInteractWidget : public UFGInteractWidget
{
	GENERATED_BODY()

public:
	UEfficiencyCheckerInteractWidget(const FObjectInitializer& objectInitializer);

	virtual void Init_Implementation() override;
	virtual void NativeDestruct() override;
	virtual FReply NativeOnPreviewKeyDown(const FGeometry& inGeometry, const FKeyEvent& inKeyEvent) override;
	virtual FReply NativeOnMouseButtonDown(const FGeometry& inGeometry, const FPointerEvent& inMouseEvent) override;

private:
	UFUNCTION()
	void HandleCheckerUpdate(
		float injectedInput,
		float limitedThroughput,
		float requiredOutput,
		const TArray<TSubclassOf<class UFGItemDescriptor>>& injectedItems,
		const TArray<FProductionDetail>& producers,
		const TArray<FProductionDetail>& consumers,
		bool overflow
		);

	UFUNCTION()
	void HandleTeleportResetInput();

	UFUNCTION()
	void HandleTeleportResetOutput();

	UFUNCTION()
	void HandleTeleportUpdate();

	UFUNCTION()
	void HandleTeleportIncludeUnpoweredChanged(bool IsChecked);

	UFUNCTION()
	void HandleTeleportIncludePausedChanged(bool IsChecked);

	void InitializeNativeControls(class AEfficiencyCheckerBuilding* checker);
	void InitializeTeleportEndpoint(UObject* Endpoint);
	bool InitializeTeleportControls();
	void RequestTeleportRecalculation(bool ResetInput, bool ResetOutput);
	void ApplyTeleportMachineStatusOption(
		EMachineStatusIncludeType Option,
		bool IsChecked);
	void BeginTeleportPendingState(bool ResetInput, bool ResetOutput);
	void RefreshTeleportSnapshot();
	void InvokeBlueprintUpdate(
		float injectedInput,
		float limitedThroughput,
		float requiredOutput,
		const TArray<TSubclassOf<UFGItemDescriptor>>& injectedItems,
		const TArray<FProductionDetail>& producers,
		const TArray<FProductionDetail>& consumers,
		bool overflow
		);
	bool IsInteractionKey(const FKeyEvent& keyEvent) const;

	TWeakObjectPtr<AEfficiencyCheckerBuilding> boundChecker_;
	TWeakObjectPtr<UObject> teleportEndpoint_;
	FTimerHandle teleportRefreshTimer_;
	bool teleportControlsInitialized_ = false;
	bool teleportUpdatingControls_ = false;
	bool teleportInputPending_ = false;
	bool teleportOutputPending_ = false;
	bool teleportMachineStatusPending_ = false;
	int32 teleportDisplayedMachineStatusIncludeType_ =
		TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All);
	uint32 teleportPendingRevision_ = 0;
	double teleportPendingDeadlineSeconds_ = 0.0;
};
