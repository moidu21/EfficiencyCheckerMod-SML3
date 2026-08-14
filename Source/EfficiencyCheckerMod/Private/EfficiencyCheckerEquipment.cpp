#include "EfficiencyCheckerEquipment.h"

#include "Buildables/FGBuildableConveyorBase.h"
#include "EfficiencyCheckerRCO.h"
#include "FGFactoryConnectionComponent.h"
#include "FGPipeConnectionComponent.h"
#include "FGPlayerController.h"
#include "Logic/EfficiencyCheckerLogic.h"
#include "Util/ECMOptimize.h"
#include "Util/ECMLogging.h"

#include <map>

#include "Buildables/FGBuildableConveyorLift.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Buildables/FGBuildableResourceSink.h"
#include "Logic/CollectSettings.h"
#include "Logic/EfficiencyCheckerLogic2.h"
#include "Subsystems/CommonInfoSubsystem.h"
#include "Util/EfficiencyCheckerConfiguration.h"
#include "Util/MarcioCommonLibsUtils.h"

#ifndef OPTIMIZE
UE_DISABLE_OPTIMIZATION_SHIP
#endif

FString AEfficiencyCheckerEquipment::getAuthorityAndPlayer(const AActor* actor)
{
	return FString(TEXT("Has Authority = ")) +
		(actor->HasAuthority() ? TEXT("true") : TEXT("false")) +
		TEXT(" / Character = ") +
		(actor->GetInstigator() ? *actor->GetInstigator()->GetHumanReadableName() : TEXT("None"));
}

AEfficiencyCheckerEquipment::AEfficiencyCheckerEquipment()
{
}

void AEfficiencyCheckerEquipment::BeginPlay()
{
	Super::BeginPlay();
}

void AEfficiencyCheckerEquipment::PrimaryFirePressed(AFGBuildable* targetBuildable)
{
	EC_LOG_Display_Condition(
		*getTagName(),
		TEXT("PrimaryFirePressed = "),
		*GetPathName(),
		TEXT(" / Target = "),
		*GetPathNameSafe(targetBuildable),
		TEXT(" / "),
		*getAuthorityAndPlayer(this)
		);

	if (HasAuthority())
	{
		PrimaryFirePressed_Server(targetBuildable);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling PrimaryFirePressed at server"));

			rco->PrimaryFirePressedPC(this, targetBuildable);
		}
	}
}

void AEfficiencyCheckerEquipment::PrimaryFirePressed_Server(AFGBuildable* targetBuildable)
{
	if (!HasAuthority())
	{
		return;
	}

	sinkDetected = false;

	CollectSettings collectSettings;
	collectSettings.SetMachineStatusIncludeType(machineStatusIncludeType);

	// float injectedInput = 0;
	// float requiredOutput = 0;

	UFGConnectionComponent* inputConnector = nullptr;
	UFGConnectionComponent* outputConnector = nullptr;

	// TSet<TSubclassOf<UFGItemDescriptor>> restrictedItems;

	// auto resourceForm = EResourceForm::RF_INVALID;

	// TSet<AFGBuildable*> connected;
	//const auto buildableSubsystem = AFGBuildableSubsystem::Get(GetWorld());
	collectSettings.SetBuildableSubsystem(AFGBuildableSubsystem::Get(GetWorld()));
	//const FString indent(TEXT("    "));
	collectSettings.SetIndent(TEXT("    "));
	TSet<TSubclassOf<UFGItemDescriptor>> injectedItemsSet;

	float initialThroughtputLimit = 0;
	//bool overflow = false;

	auto commonInfoSubsystem = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(commonInfoSubsystem))
	{
		EC_LOG_Warning(TEXT("CommonInfoSubsystem is not available"));
		return;
	}

	if (targetBuildable)
	{
		auto conveyor = Cast<AFGBuildableConveyorBase>(targetBuildable);
		if (conveyor)
		{
			inputConnector = conveyor->GetConnection0();
			outputConnector = conveyor->GetConnection1();

			initialThroughtputLimit = AEfficiencyCheckerLogic::getConveyorThroughput(conveyor);

			collectSettings.SetResourceForm(EResourceForm::RF_SOLID);

			TArray<TSubclassOf<UFGItemDescriptor>> allItems;
			UFGBlueprintFunctionLibrary::Cheat_GetAllDescriptors(allItems);

			for (auto item : allItems)
			{
				if (!item ||
					// !UFGBlueprintFunctionLibrary::CanBeOnConveyor(item) ||
					UFGItemDescriptor::GetForm(item) != EResourceForm::RF_SOLID ||
					commonInfoSubsystem->wildCardItemDescriptors.Contains(item) ||
					commonInfoSubsystem->overflowItemDescriptors.Contains(item) ||
					commonInfoSubsystem->noneItemDescriptors.Contains(item) ||
					commonInfoSubsystem->anyUndefinedItemDescriptors.Contains(item)
					)
				{
					continue;
				}

				collectSettings.GetCurrentFilter().allowedFiltered = true;
				collectSettings.GetCurrentFilter().allowedItems.Add(item);
			}
		}
		else
		{
			auto pipe = Cast<AFGBuildablePipeline>(targetBuildable);
			if (pipe)
			{
				if (pipe->GetPipeConnection0()->IsConnected())
				{
					inputConnector = pipe->GetPipeConnection0();
					outputConnector = pipe->GetPipeConnection0();
				}
				else if (pipe->GetPipeConnection1()->IsConnected())
				{
					inputConnector = pipe->GetPipeConnection1();
					outputConnector = pipe->GetPipeConnection1();
				}

				initialThroughtputLimit = AEfficiencyCheckerLogic::getPipeSpeed(pipe);

				TSubclassOf<UFGItemDescriptor> fluidItem = pipe->GetPipeConnection0()->GetFluidDescriptor();
				if (!fluidItem)
				{
					fluidItem = pipe->GetPipeConnection1()->GetFluidDescriptor();
				}

				if (fluidItem)
				{
					collectSettings.GetCurrentFilter().allowedFiltered = true;
					collectSettings.GetCurrentFilter().allowedItems.Add(fluidItem);

					collectSettings.GetInjectedInput()[fluidItem];
					collectSettings.GetRequiredOutput()[fluidItem];
					//collectSettings.GetInjectedItems().Add(fluidItem);

					collectSettings.SetResourceForm(UFGItemDescriptor::GetForm(fluidItem));
				}
			}
			else
			{
				return;
			}
		}
	}

	float limitedThroughputIn = initialThroughtputLimit;
	float limitedThroughputOut = initialThroughtputLimit;

	time_t t = time(NULL);
	// time_t timeout = t + (time_t)AEfficiencyCheckerConfiguration::configuration.updateTimeout;
	collectSettings.SetTimeout(t + (time_t)AEfficiencyCheckerConfiguration::configuration.updateTimeout);

	EC_LOG_Warning_Condition(
		FUNCTIONSTR TEXT(": time = "),
		t,
		TEXT(" / timeout = "),
		collectSettings.GetTimeout(),
		TEXT(" / updateTimeout = "),
		AEfficiencyCheckerConfiguration::configuration.updateTimeout
		);

	collectSettings.SetConnector(inputConnector);

	if (AEfficiencyCheckerConfiguration::configuration.logicVersion >= 2)
	{
		if (inputConnector)
		{
			// if (targetBuildable)
			// {
			// 	targetBuildable->PlayBuildEffects(this->GetInstigator());
			// 	targetBuildable->ExecutePlayBuildEffects();
			// }

			collectSettings.SetConnector(inputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputIn);

			AEfficiencyCheckerLogic2::collectInput(commonInfoSubsystem, collectSettings);

			limitedThroughputIn = collectSettings.GetLimitedThroughput();
		}

		if (outputConnector && !collectSettings.GetOverflow())
		{
			collectSettings.GetSeenActors().clear();
			collectSettings.SetIndent(TEXT("    "));
			collectSettings.SetLevel(0);

			collectSettings.SetConnector(outputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputOut);

			AEfficiencyCheckerLogic2::collectOutput(commonInfoSubsystem, collectSettings);

			limitedThroughputOut = collectSettings.GetLimitedThroughput();
		}
	}
	else
	{
		if (inputConnector)
		{
			collectSettings.SetConnector(inputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputIn);

			float injectedInput = 0;

			AEfficiencyCheckerLogic::collectInput(
				commonInfoSubsystem,
				collectSettings.GetResourceForm(),
				collectSettings.GetCustomInjectedInput(),
				inputConnector,
				injectedInput,
				collectSettings.GetLimitedThroughput(),
				collectSettings.GetSeenActors(),
				collectSettings.GetConnected(),
				injectedItemsSet,
				collectSettings.GetCurrentFilter().allowedItems,
				collectSettings.GetBuildableSubsystem(),
				collectSettings.GetLevel(),
				collectSettings.GetOverflow(),
				collectSettings.GetIndent(),
				collectSettings.GetTimeout(),
				collectSettings.GetMachineStatusIncludeType()
				);

			limitedThroughputIn = collectSettings.GetLimitedThroughput();

			if (injectedItemsSet.Num())
			{
				collectSettings.GetInjectedInput()[*injectedItemsSet.begin()] = injectedInput;
			}
		}

		if (outputConnector && !collectSettings.GetOverflow())
		{
			collectSettings.GetSeenActors().clear();
			collectSettings.SetIndent(TEXT("    "));
			collectSettings.SetLevel(0);

			float requiredOutput = 0;

			collectSettings.SetConnector(outputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputOut);

			AEfficiencyCheckerLogic::collectOutput(
				commonInfoSubsystem,
				collectSettings.GetResourceForm(),
				collectSettings.GetConnector(),
				requiredOutput,
				collectSettings.GetLimitedThroughput(),
				collectSettings.GetSeenActors(),
				collectSettings.GetConnected(),
				injectedItemsSet,
				collectSettings.GetBuildableSubsystem(),
				collectSettings.GetLevel(),
				collectSettings.GetOverflow(),
				collectSettings.GetIndent(),
				collectSettings.GetTimeout(),
				collectSettings.GetMachineStatusIncludeType()
				);

			limitedThroughputOut = collectSettings.GetLimitedThroughput();

			if (injectedItemsSet.Num())
			{
				collectSettings.GetRequiredOutput()[*injectedItemsSet.begin()] = requiredOutput;
			}
		}
	}

	if (collectSettings.GetInjectedInput().empty())
	{
		for (auto entry : collectSettings.GetRequiredOutput())
		{
			collectSettings.GetInjectedInput()[entry.first];
		}
	}

	for (auto entry : collectSettings.GetInjectedInput())
	{
		injectedItemsSet.Add(entry.first);
	}

	// collectOutput records every actor it reaches, including terminal actors
	// such as the AWESOME Sink. This also works through TeleportItem receivers.
	for (const auto& seenActor : collectSettings.GetSeenActors())
	{
		if (IsValid(seenActor.first) && Cast<AFGBuildableResourceSink>(seenActor.first))
		{
			sinkDetected = true;
			break;
		}
	}

	if (inputConnector || outputConnector)
	{
		ShowStatsWidget(
			collectSettings.GetInjectedInputTotal(),
			FMath::Min(limitedThroughputIn, limitedThroughputOut),
			// The RPC keeps its original signature for Blueprint compatibility.
			// A negative value is used only on this internal call as a Sink marker.
			sinkDetected ? -1.0f : collectSettings.GetRequiredOutputTotal(),
			injectedItemsSet.Array(),
			collectSettings.GetOverflow()
			);
	}
}

AFGBuildable* AEfficiencyCheckerEquipment::CheckValidHit(AActor* actor, EResourceForm& out_form)
{
	out_form = EResourceForm::RF_INVALID;

	if (!actor)
	{
		return nullptr;
	}
	else if (actor->IsA(AFGBuildablePipeline::StaticClass()))
	{
		out_form = EResourceForm::RF_LIQUID;
	}
	else if (actor->IsA(AFGBuildableConveyorBase::StaticClass()) ||
		actor->IsA(AFGBuildableConveyorLift::StaticClass()))
	{
		out_form = EResourceForm::RF_SOLID;
	}
	else
	{
		return nullptr;
	}

	if (actor)
	{
		if (auto playerController = Cast<AFGPlayerController>(GetInstigatorController()))
		{
			if (playerController->WasInputKeyJustPressed(EKeys::NumPadZero))
			{
				UMarcioCommonLibsUtils::DumpUnknownClass(actor);
			}
		}
	}

	return Cast<AFGBuildable>(actor);
}

void AEfficiencyCheckerEquipment::ShowStatsWidget_Implementation
(
	float in_injectedInput,
	float in_limitedThroughput,
	float in_requiredOutput,
	const TArray<TSubclassOf<UFGItemDescriptor>>& in_injectedItems,
	bool in_overflow
)
{
	// Set these values before broadcasting the legacy five-parameter event.
	// Existing Blueprint bindings remain valid and can synchronously query the
	// two BlueprintPure accessors from their current event graph.
	sinkDetected = in_requiredOutput < 0;
	lastRequiredOutput = sinkDetected ? 0 : in_requiredOutput;

	EC_LOG_Display_Condition(
		*getTagName(),
		TEXT("Broadcasting ShowStats = "),
		*GetPathName()
		);

	OnShowStatsWidget.Broadcast(in_injectedInput, in_limitedThroughput, lastRequiredOutput, in_injectedItems, in_overflow);
}

FText AEfficiencyCheckerEquipment::GetRequiredOutputDisplayText() const
{
	return sinkDetected
		? FText::FromString(TEXT("Sink detected"))
		: FText::AsNumber(lastRequiredOutput);
}

#ifndef OPTIMIZE
UE_ENABLE_OPTIMIZATION_SHIP
#endif
