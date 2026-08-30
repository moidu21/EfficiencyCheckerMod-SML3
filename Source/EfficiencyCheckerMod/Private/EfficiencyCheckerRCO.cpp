#include "EfficiencyCheckerRCO.h"

#include "Logic/EfficiencyCheckerLogic.h"
#include "EfficiencyCheckerEquipment.h"
#include "EfficiencyCheckerBuilding.h"
#include "TeleportEfficiencySubsystem.h"
#include "Engine/World.h"
#include "FGPlayerController.h"
#include "FGCharacterPlayer.h"
#include "Net/UnrealNetwork.h"
#include "Util/ECMOptimize.h"
#include "Util/ECMLogging.h"

#ifndef OPTIMIZE
UE_DISABLE_OPTIMIZATION_SHIP
#endif

namespace
{
	bool IsSafeDisplayRate(const float Value)
	{
		return FMath::IsFinite(Value) && Value >= 0.0f && Value <= 1.0e12f;
	}

	bool CanPlayerInteractWithChecker(
		const UEfficiencyCheckerRCO* RCO,
		const AEfficiencyCheckerBuilding* Checker)
	{
		const AFGCharacterPlayer* Player = RCO ? RCO->GetOwnerPlayerCharacter() : nullptr;
		return IsValid(Player) && IsValid(Checker) &&
			Player->GetWorld() == Checker->GetWorld() &&
			FVector::DistSquared(Player->GetActorLocation(), Checker->GetActorLocation()) <=
				FMath::Square(5000.0f);
	}

	bool CanPlayerInteractWithTeleportEndpoint(
		const UEfficiencyCheckerRCO* RCO,
		const AActor* Endpoint)
	{
		const AFGCharacterPlayer* Player = RCO ? RCO->GetOwnerPlayerCharacter() : nullptr;
		return IsValid(Player) && IsValid(Endpoint) &&
			Player->GetWorld() == Endpoint->GetWorld() &&
			FVector::DistSquared(Player->GetActorLocation(), Endpoint->GetActorLocation()) <=
				FMath::Square(5000.0f);
	}
}

void UEfficiencyCheckerRCO::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(UEfficiencyCheckerRCO, dummy);
}

UEfficiencyCheckerRCO* UEfficiencyCheckerRCO::getRCO(UWorld* world)
{
	if (!IsValid(world))
	{
		return nullptr;
	}

	AFGPlayerController* PlayerController = Cast<AFGPlayerController>(world->GetFirstPlayerController());
	if (!IsValid(PlayerController))
	{
		return nullptr;
	}

	return Cast<UEfficiencyCheckerRCO>(PlayerController->GetRemoteCallObjectOfClass(UEfficiencyCheckerRCO::StaticClass()));
}

void UEfficiencyCheckerRCO::UpdateBuildingRPC_Implementation(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* newBuildable)
{
	if (IsValid(efficiencyChecker) && efficiencyChecker->HasAuthority())
	{
		efficiencyChecker->Server_UpdateBuilding(newBuildable);
	}
}

bool UEfficiencyCheckerRCO::UpdateBuildingRPC_Validate(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* newBuildable)
{
	// A freshly placed or dismantled replicated actor can legitimately be unresolved
	// when this reliable RPC reaches the server. Returning false from an Unreal RPC
	// validator closes the client's connection, so transient object references are
	// handled defensively by the implementation instead.
	return true;
}

void UEfficiencyCheckerRCO::UpdateConnectedProductionRPC_Implementation
(
	AEfficiencyCheckerBuilding* efficiencyChecker,
	bool keepCustomInput,
	bool hasCustomInjectedInput,
	float in_customInjectedInput,
	bool keepCustomOutput,
	bool hasCustomRequiredOutput,
	float in_customRequiredOutput,
	bool includeProductionDetails
)
{
	if (CanPlayerInteractWithChecker(this, efficiencyChecker) && efficiencyChecker->HasAuthority() &&
		(!hasCustomInjectedInput || IsSafeDisplayRate(in_customInjectedInput)) &&
		(!hasCustomRequiredOutput || IsSafeDisplayRate(in_customRequiredOutput)))
	{
		efficiencyChecker->Server_UpdateConnectedProduction(
			keepCustomInput,
			hasCustomInjectedInput,
			in_customInjectedInput,
			keepCustomOutput,
			hasCustomRequiredOutput,
			in_customRequiredOutput,
			includeProductionDetails
			);
	}
}

bool UEfficiencyCheckerRCO::UpdateConnectedProductionRPC_Validate
(
	AEfficiencyCheckerBuilding* efficiencyChecker,
	bool keepCustomInput,
	bool hasCustomInjectedInput,
	float in_customInjectedInput,
	bool keepCustomOutput,
	bool hasCustomRequiredOutput,
	float in_customRequiredOutput,
	bool includeProductionDetails
)
{
	return true;
}

void UEfficiencyCheckerRCO::RemoveBuildingRPC_Implementation(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* buildable)
{
	if (IsValid(efficiencyChecker) && efficiencyChecker->HasAuthority())
	{
		efficiencyChecker->Server_RemoveBuilding(buildable);
	}
}

bool UEfficiencyCheckerRCO::RemoveBuildingRPC_Validate(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* buildable)
{
	return true;
}

void UEfficiencyCheckerRCO::AddPendingBuildingRPC_Implementation(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* buildable)
{
	if (IsValid(efficiencyChecker) && efficiencyChecker->HasAuthority())
	{
		efficiencyChecker->Server_AddPendingBuilding(buildable);
	}
}

bool UEfficiencyCheckerRCO::AddPendingBuildingRPC_Validate(AEfficiencyCheckerBuilding* efficiencyChecker, AFGBuildable* buildable)
{
	return true;
}

void UEfficiencyCheckerRCO::SetCustomInjectedInputRPC_Implementation(AEfficiencyCheckerBuilding* efficiencyChecker, bool enabled, float value)
{
	if (CanPlayerInteractWithChecker(this, efficiencyChecker) && efficiencyChecker->HasAuthority() &&
		(!enabled || IsSafeDisplayRate(value)))
	{
		efficiencyChecker->SetCustomInjectedInput(enabled, value);
	}
}

bool UEfficiencyCheckerRCO::SetCustomInjectedInputRPC_Validate(AEfficiencyCheckerBuilding* efficiencyChecker, bool enabled, float value)
{
	return true;
}

void UEfficiencyCheckerRCO::SetCustomRequiredOutputRPC_Implementation(AEfficiencyCheckerBuilding* efficiencyChecker, bool enabled, float value)
{
	if (CanPlayerInteractWithChecker(this, efficiencyChecker) && efficiencyChecker->HasAuthority() &&
		(!enabled || IsSafeDisplayRate(value)))
	{
		efficiencyChecker->SetCustomRequiredOutput(enabled, value);
	}
}

bool UEfficiencyCheckerRCO::SetCustomRequiredOutputRPC_Validate(AEfficiencyCheckerBuilding* efficiencyChecker, bool enabled, float value)
{
	return true;
}

void UEfficiencyCheckerRCO::SetAutoUpdateModeRPC_Implementation(class AEfficiencyCheckerBuilding* efficiencyChecker, EAutoUpdateType autoUpdateMode)
{
	if (CanPlayerInteractWithChecker(this, efficiencyChecker) && efficiencyChecker->HasAuthority() &&
		autoUpdateMode != EAutoUpdateType::AUT_INVALID)
	{
		efficiencyChecker->SetAutoUpdateMode(autoUpdateMode);
	}
}

bool UEfficiencyCheckerRCO::SetAutoUpdateModeRPC_Validate(class AEfficiencyCheckerBuilding* efficiencyChecker, EAutoUpdateType autoUpdateMode)
{
	return true;
}

void UEfficiencyCheckerRCO::SetMachineStatusIncludeTypeRPC_Implementation(class AEfficiencyCheckerBuilding* efficiencyChecker, int32 machineStatusIncludeType)
{
	if (CanPlayerInteractWithChecker(this, efficiencyChecker) && efficiencyChecker->HasAuthority() &&
		(machineStatusIncludeType & ~TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All)) == 0)
	{
		efficiencyChecker->SetMachineStatusIncludeType(machineStatusIncludeType);
	}
}

bool UEfficiencyCheckerRCO::SetMachineStatusIncludeTypeRPC_Validate(class AEfficiencyCheckerBuilding* efficiencyChecker, int32 machineStatusIncludeType)
{
	return true;
}

void UEfficiencyCheckerRCO::RecalculateTeleportFrequencyRPC_Implementation(AActor* TeleportEndpoint)
{
	if (!CanPlayerInteractWithTeleportEndpoint(this, TeleportEndpoint))
	{
		return;
	}

	if (UECMTeleportEfficiencySubsystem* Subsystem =
		TeleportEndpoint->GetWorld()->GetSubsystem<UECMTeleportEfficiencySubsystem>())
	{
		Subsystem->RequestEndpointRecalculation(TeleportEndpoint);
	}
}

bool UEfficiencyCheckerRCO::RecalculateTeleportFrequencyRPC_Validate(AActor*)
{
	// Invalid or stale replicated references are ignored by the implementation;
	// never disconnect a client for a building dismantled in the same frame.
	return true;
}

void UEfficiencyCheckerRCO::SetTeleportMachineStatusIncludeTypeRPC_Implementation(
	AActor* TeleportEndpoint,
	const int32 IncludeType)
{
	const int32 ValidMask =
		TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All);
	if (!CanPlayerInteractWithTeleportEndpoint(this, TeleportEndpoint) ||
		(IncludeType & ~ValidMask) != 0)
	{
		return;
	}

	if (UECMTeleportEfficiencySubsystem* Subsystem =
		TeleportEndpoint->GetWorld()->GetSubsystem<UECMTeleportEfficiencySubsystem>())
	{
		Subsystem->SetEndpointMachineStatusIncludeType(TeleportEndpoint, IncludeType);
	}
}

bool UEfficiencyCheckerRCO::SetTeleportMachineStatusIncludeTypeRPC_Validate(
	AActor*,
	int32)
{
	return true;
}

void UEfficiencyCheckerRCO::PrimaryFirePressedPC_Implementation(class AEfficiencyCheckerEquipment* efficiencyCheckerEquip, AFGBuildable* targetBuildable)
{
	if (IsValid(efficiencyCheckerEquip) && efficiencyCheckerEquip->HasAuthority())
	{
		efficiencyCheckerEquip->PrimaryFirePressed_Server(targetBuildable);
	}
}

bool UEfficiencyCheckerRCO::PrimaryFirePressedPC_Validate(class AEfficiencyCheckerEquipment* efficiencyCheckerEquip, AFGBuildable* targetBuildable)
{
	return true;
}

#ifndef OPTIMIZE
UE_ENABLE_OPTIMIZATION_SHIP
#endif
