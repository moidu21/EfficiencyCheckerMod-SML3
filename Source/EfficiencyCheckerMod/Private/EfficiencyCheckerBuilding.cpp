// ReSharper disable CppUE4CodingStandardNamingViolationWarning
// ReSharper disable CommentTypo

#include "EfficiencyCheckerBuilding.h"
#include "EfficiencyCheckerUpdateSubsystem.h"

#include "Buildables/FGBuildableConveyorBase.h"
#include "Buildables/FGBuildableFactorySimpleProducer.h"
#include "Buildables/FGBuildableManufacturer.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Buildables/FGBuildablePipelineAttachment.h"
#include "Buildables/FGBuildableResourceExtractor.h"
#include "Buildables/FGBuildableResourceSink.h"
#include "Buildables/FGBuildableSplitterSmart.h"
#include "Components/WidgetComponent.h"
#include "EfficiencyCheckerRCO.h"
#include "FGBuildableSubsystem.h"
#include "FGFactoryConnectionComponent.h"
#include "FGPipeConnectionComponent.h"
#include "FGPipeSubsystem.h"
#include "Logic/EfficiencyCheckerLogic.h"
#include "Util/ECMOptimize.h"
#include "Util/ECMLogging.h"

#include <map>

#include "Logic/CollectSettings.h"
#include "Logic/EfficiencyCheckerLogic2.h"
#include "Net/UnrealNetwork.h"
#include "Async/Async.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Subsystems/CommonInfoSubsystem.h"
#include "Util/EfficiencyCheckerConfiguration.h"

#ifndef OPTIMIZE
UE_DISABLE_OPTIMIZATION_SHIP
#endif

namespace
{
	struct FFluidProducerNetworkCache
	{
		TWeakObjectPtr<UWorld> World;
		float RebuiltAt = -TNumericLimits<float>::Max();
		TMap<int32, TArray<TWeakObjectPtr<UFGPipeConnectionComponent>>> ProducerConnectionsByNetwork;
	};

	FFluidProducerNetworkCache FluidProducerNetworkCache;

	void RefreshFluidProducerNetworkCache(UWorld* world, AFGBuildableSubsystem* buildableSubsystem)
	{
		if (!IsValid(world) || !IsValid(buildableSubsystem))
		{
			return;
		}

		const float now = world->GetTimeSeconds();
		if (FluidProducerNetworkCache.World.Get() == world &&
			now >= FluidProducerNetworkCache.RebuiltAt &&
			now - FluidProducerNetworkCache.RebuiltAt < 2.0f)
		{
			return;
		}

		FluidProducerNetworkCache.World = world;
		FluidProducerNetworkCache.RebuiltAt = now;
		FluidProducerNetworkCache.ProducerConnectionsByNetwork.Empty();

		for (AFGBuildable* buildable : buildableSubsystem->GetAllBuildablesRef())
		{
			if (!IsValid(buildable))
			{
				continue;
			}

			const bool isDedicatedProducer =
				Cast<AFGBuildableResourceExtractor>(buildable) != nullptr ||
				Cast<AFGBuildableFactorySimpleProducer>(buildable) != nullptr;
			const bool isManufacturer = Cast<AFGBuildableManufacturer>(buildable) != nullptr;
			if (!isDedicatedProducer && !isManufacturer)
			{
				continue;
			}

			TInlineComponentArray<UFGPipeConnectionComponent*> pipeConnections(buildable);
			for (UFGPipeConnectionComponent* pipeConnection : pipeConnections)
			{
				if (!IsValid(pipeConnection) ||
					(!isDedicatedProducer && pipeConnection->GetPipeConnectionType() != EPipeConnectionType::PCT_PRODUCER))
				{
					continue;
				}

				const int32 networkId = pipeConnection->GetPipeNetworkID();
				if (networkId != INDEX_NONE)
				{
					FluidProducerNetworkCache.ProducerConnectionsByNetwork.FindOrAdd(networkId).Add(pipeConnection);
				}
			}
		}
	}
}

// Sets default values
AEfficiencyCheckerBuilding::AEfficiencyCheckerBuilding()
{
	// Checker state is display data. Lower its discovery priority so a joining
	// client's pawn and nearby gameplay-critical actors are replicated first.
	NetPriority = 0.5f;
	SetNetUpdateFrequency(2.0f);
	SetMinNetUpdateFrequency(0.5f);

	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bAllowTickOnDedicatedServer = true;
	PrimaryActorTick.bStartWithTickEnabled = false;

	PrimaryActorTick.SetTickFunctionEnable(false);

	// //// Set this actor to call Tick() every frame.  You can turn this off to improve performance if you don't need it.
	// mFactoryTickFunction.bCanEverTick = true;
	// mFactoryTickFunction.bAllowTickOnDedicatedServer = true;
	// mFactoryTickFunction.bStartWithTickEnabled = false;
	//
	// mFactoryTickFunction.SetTickFunctionEnable(false);
}

// Called when the game starts or when spawned
void AEfficiencyCheckerBuilding::BeginPlay()
{
	_TAG_NAME = GetName() + TEXT(": ");

	EC_LOG_Display_Condition(getTagName(), TEXT("BeginPlay"));

	Super::BeginPlay();

	auto arrows = GetComponentsByTag(UStaticMeshComponent::StaticClass(), TEXT("DirectionArrow"));
	for (auto arrow : arrows)
	{
		// Cast<UStaticMeshComponent>(arrow)->SetVisibilitySML(false);

		arrow->DestroyComponent();
	}

	TInlineComponentArray<UWidgetComponent*> widgets(this, true);
	for (auto widget : widgets)
	{
		// A checker panel outside visual range must not keep a Blueprint widget
		// ticking on the joining client.
		widget->SetTickWhenOffscreen(false);
		widget->SetCullDistance(15000.0f);
		widget->SetVisibility(true);
	}

	if (HasAuthority())
	{
		if (innerPipelineAttachment && pipelineToSplit)
		{
			auto fluidType = pipelineToSplit->GetFluidDescriptor();

			if (150 < pipelineSplitOffset && pipelineSplitOffset < pipelineToSplit->GetLength() - 150)
			{
				// Split into two pipes
				auto newPipes = AFGBuildablePipeline::Split(pipelineToSplit, pipelineSplitOffset, false, innerPipelineAttachment);

				if (newPipes.Num() > 1)
				{
					auto attachmentPipeConnections = innerPipelineAttachment->GetPipeConnections();

					const auto pipe0OutputCoincident = (
						newPipes[0]->GetPipeConnection1()->GetComponentRotation().Vector() | attachmentPipeConnections[0]->GetComponentRotation().Vector()
					) >= 0;

					// Must connect to the one point the other way around
					newPipes[0]->GetPipeConnection1()->SetConnection(
						pipe0OutputCoincident
							? attachmentPipeConnections[1]
							: attachmentPipeConnections[0]
						);

					// Must connect to the one point the other way around
					newPipes[1]->GetPipeConnection0()->SetConnection(
						pipe0OutputCoincident
							? attachmentPipeConnections[0]
							: attachmentPipeConnections[1]
						);
				}
			}
			else
			{
				// Attach to the nearest edge of the pipe
				const auto closestPipeConnection = pipelineSplitOffset <= 150 ? pipelineToSplit->GetPipeConnection0() : pipelineToSplit->GetPipeConnection1();

				for (auto attachmentConnection : innerPipelineAttachment->GetPipeConnections())
				{
					if (FVector::Dist(attachmentConnection->GetConnectorLocation(), closestPipeConnection->GetConnectorLocation()) < 1)
					{
						closestPipeConnection->SetConnection(attachmentConnection);

						break;
					}
				}
			}

			AFGPipeSubsystem::Get(GetWorld())->TrySetNetworkFluidDescriptor(innerPipelineAttachment->GetPipeConnections()[0]->GetPipeNetworkID(), fluidType);
		}

		pipelineToSplit = nullptr;

		if ((AEfficiencyCheckerConfiguration::configuration.autoUpdate && autoUpdateMode == EAutoUpdateType::AUT_USE_DEFAULT) ||
			autoUpdateMode == EAutoUpdateType::AUT_ENABLED)
		{
			lastUpdated = GetWorld()->GetTimeSeconds();
			updateRequested = lastUpdated + AEfficiencyCheckerConfiguration::configuration.autoUpdateTimeout; // Give a timeout
			SetActorTickEnabled(true);
			SetActorTickInterval(AEfficiencyCheckerConfiguration::configuration.autoUpdateTimeout);
			// mFactoryTickFunction.SetTickFunctionEnable(true);
			// mFactoryTickFunction.TickInterval = autoUpdateTimeout;

			addOnDestroyBindings(pendingBuildables);
			addOnDestroyBindings(connectedBuildables);
			addOnRecipeChangedBindings(connectedBuildables);
			addOnSortRulesChangedDelegateBindings(connectedBuildables);

			checkTick_ = true;
			//checkFactoryTick_ = true;
		}
		else if (CreationTime < GetWorld()->GetTimeSeconds())
		{
			SetActorTickEnabled(true);
			SetActorTickInterval(0);

			doUpdateItem = true;
		}
		else
		{
			updateRequested = GetWorld()->GetTimeSeconds();
			SetActorTickEnabled(true);
			SetActorTickInterval(0);
			mustUpdate_ = true;
		}
	}
}

void AEfficiencyCheckerBuilding::EndPlay(const EEndPlayReason::Type endPlayReason)
{
	if (UEfficiencyCheckerUpdateSubsystem* Scheduler = UEfficiencyCheckerUpdateSubsystem::Get(this))
	{
		Scheduler->Cancel(this);
	}

	// Do not leave Blueprint widgets (or any other listener) attached to an
	// Efficiency Checker which is being destroyed. A stale listener can make
	// ProcessMulticastDelegate enter an invalid Blueprint callback.
	OnUpdateItem.Clear();

	if (AEfficiencyCheckerLogic::singleton.IsValid())
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT("Removing from list!"));

		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		AEfficiencyCheckerLogic::singleton->allEfficiencyBuildings.Remove(this);
	}

	if (HasAuthority())
	{
		if (innerPipelineAttachment && endPlayReason == EEndPlayReason::Destroyed)
		{
			auto attachmentPipeConnections = innerPipelineAttachment->GetPipeConnections();

			const auto pipeConnection1 = attachmentPipeConnections.Num() > 0 && attachmentPipeConnections[0]->IsConnected()
				                             ? attachmentPipeConnections[0]->GetPipeConnection()
				                             : nullptr;
			const auto pipeConnection2 = attachmentPipeConnections.Num() > 1 && attachmentPipeConnections[1]->IsConnected()
				                             ? attachmentPipeConnections[1]->GetPipeConnection()
				                             : nullptr;

			auto fluidType = pipeConnection1 ? pipeConnection1->GetFluidDescriptor() : nullptr;
			if (!fluidType)
			{
				fluidType = pipeConnection2 ? pipeConnection2->GetFluidDescriptor() : nullptr;
			}

			// Remove the connections
			for (auto connection : attachmentPipeConnections)
			{
				connection->ClearConnection();
			}

			if (pipeConnection1 && pipeConnection2)
			{
				auto dist = FVector::Dist(pipeConnection1->GetConnectorLocation(), pipeConnection2->GetConnectorLocation());

				if (dist <= 1)
				{
					// Connect the pipes
					pipeConnection1->SetConnection(pipeConnection2);

					// Merge the pipes
					TArray<AFGBuildablePipeline*> pipelines;
					pipelines.Add(Cast<AFGBuildablePipeline>(pipeConnection1->GetOwner()));
					pipelines.Add(Cast<AFGBuildablePipeline>(pipeConnection2->GetOwner()));

					auto newPipe = AFGBuildablePipeline::Merge(pipelines);

					if (AFGPipeSubsystem* PipeSubsystem = AFGPipeSubsystem::Get(GetWorld()))
					{
						PipeSubsystem->TrySetNetworkFluidDescriptor(pipeConnection1->GetPipeNetworkID(), fluidType);
					}
				}
			}

			innerPipelineAttachment->Destroy();

			innerPipelineAttachment = nullptr;
		}

		removeOnDestroyBindings(pendingBuildables);
		removeOnDestroyBindings(connectedBuildables);
		removeOnRecipeChangedBindings(connectedBuildables);
		removeOnSortRulesChangedDelegateBindings(connectedBuildables);

		pendingBuildables.Empty();
		connectedBuildables.Empty();
	}

	Super::EndPlay(endPlayReason);
}

void AEfficiencyCheckerBuilding::Tick(float dt)
{
	Super::Tick(dt);

	if (HasAuthority())
	{
		if (checkTick_)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Ticking"));
		}

		if (doUpdateItem)
		{
			// This is the one initial snapshot for a checker restored from a save.
			// Clear the flag before broadcasting so a later, unrelated wake-up of
			// the actor performs a real recalculation instead of resending stale data.
			doUpdateItem = false;
			MarkDisplaySnapshotDirty();
			UpdateItem(
				injectedInput,
				limitedThroughput,
				requiredOutput,
				injectedItems,
				TArray<FProductionDetail>(),
				TArray<FProductionDetail>(),
				overflow
				);
			SetActorTickEnabled(false);
		}
		else if (lastUpdated < updateRequested && updateRequested <= GetWorld()->GetTimeSeconds())
		{
			auto playerIt = GetWorld()->GetPlayerControllerIterator();
			for (; playerIt; ++playerIt)
			{
				if (checkTick_)
				{
					EC_LOG_Display_Condition(*getTagName(), TEXT("Player Controller"));
				}

				const auto pawn = (*playerIt)->GetPawn();
				if (pawn)
				{
					auto playerTranslation = pawn->GetActorLocation();

					if (!((AEfficiencyCheckerConfiguration::configuration.autoUpdate && autoUpdateMode == EAutoUpdateType::AUT_USE_DEFAULT) ||
							autoUpdateMode == EAutoUpdateType::AUT_ENABLED) ||
						FVector::Dist(playerTranslation, GetActorLocation()) <= AEfficiencyCheckerConfiguration::configuration.autoUpdateDistance)
					{
						EC_LOG_Display_Condition(*getTagName(), TEXT("Last Tick"));
						// EC_LOG_Display_Condition(*getTagName(), TEXT("Player Pawn"));
						// EC_LOG_Display_Condition(*getTagName(), TEXT("Translation X = "), playerTranslation.X, TEXT(" / Y = "), playerTranslation.Y,TEXT( " / Z = "), playerTranslation.Z);

						// Check if has pending buildings
						if (!mustUpdate_)
						{
							if (connectedBuildables.Num())
							{
								for (auto pending : pendingBuildables)
								{
									// If building connects to any of connections, it must be updated
									TInlineComponentArray<UFGFactoryConnectionComponent*> components;
									pending->GetComponents(components);

									for (auto component : components)
									{
										const auto connectionComponent = Cast<UFGFactoryConnectionComponent>(component);
										if (!connectionComponent->IsConnected())
										{
											continue;
										}

										if (connectedBuildables.Contains(Cast<AFGBuildable>(connectionComponent->GetConnection()->GetOwner())))
										{
											EC_LOG_Display_Condition(
												*getTagName(),
												TEXT("New building "),
												playerTranslation.X,
												TEXT(" connected to known building "),
												*GetPathNameSafe(connectionComponent->GetConnection()->GetOwner())
												);

											mustUpdate_ = true;
											break;
										}
									}

									if (mustUpdate_)
									{
										break;
									}
								}
							}
							else
							{
								mustUpdate_ = true;
							}
						}

						removeOnDestroyBindings(pendingBuildables);

						pendingBuildables.Empty();

						if (mustUpdate_)
						{
							// Recalculate connections
							Server_UpdateConnectedProduction(true, false, 0, true, false, 0);
						}

						SetActorTickEnabled(false);
						// mFactoryTickFunction.SetTickFunctionEnable(false);

						break;
					}
				}
			}
		}

		checkTick_ = false;
	}
}

// // Called every frame
// void AEfficiencyCheckerBuilding::Factory_Tick(float dt)
// {
//     Super::Factory_Tick(dt);
//
//     if (HasAuthority())
//     {
//         if (checkFactoryTick_)
//         {
//             EC_LOG_Display_Condition(*getTagName(), TEXT("Factory Ticking"));
//             checkFactoryTick_ = false;
//         }
//
//         if (lastUpdated < updateRequested && updateRequested <= GetWorld()->GetTimeSeconds())
//         {
//             EC_LOG_Display_Condition(*getTagName(), TEXT("Last Factory Tick"));
//
//             //Server_UpdateConnectedProduction(injectedInput, limitedThroughput, requiredOutput, injectedItem, dumpConnections);
//
//             //SetActorTickEnabled(false);
//             //mFactoryTickFunction.SetTickFunctionEnable(false);
//         }
//     }
// }

void AEfficiencyCheckerBuilding::SetCustomInjectedInput(bool enabled, float value)
{
	if (HasAuthority())
	{
		Server_SetCustomInjectedInput(enabled, value);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling SetCustomInjectedInput at server"));

			rco->SetCustomInjectedInputRPC(this, enabled, value);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_SetCustomInjectedInput(bool enabled, float value)
{
	if (HasAuthority())
	{
		customInjectedInput = enabled;
		injectedInput = customInjectedInput ? value : 0;
		MarkDisplaySnapshotDirty();
	}
}

void AEfficiencyCheckerBuilding::SetCustomRequiredOutput(bool enabled, float value)
{
	if (HasAuthority())
	{
		Server_SetCustomRequiredOutput(enabled, value);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling SetCustomRequiredOutput at server"));

			rco->SetCustomRequiredOutputRPC(this, enabled, value);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_SetCustomRequiredOutput(bool enabled, float value)
{
	if (HasAuthority())
	{
		customRequiredOutput = enabled;
		requiredOutput = customRequiredOutput ? value : 0;
		MarkDisplaySnapshotDirty();
	}
}

void AEfficiencyCheckerBuilding::SetAutoUpdateMode(EAutoUpdateType in_autoUpdateMode)
{
	if (HasAuthority())
	{
		Server_SetAutoUpdateMode(in_autoUpdateMode);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling SetAutoUpdateMode at server"));

			rco->SetAutoUpdateModeRPC(this, in_autoUpdateMode);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_SetAutoUpdateMode(EAutoUpdateType in_autoUpdateMode)
{
	if (HasAuthority())
	{
		this->autoUpdateMode = in_autoUpdateMode;
		MarkDisplaySnapshotDirty();
	}
}

void AEfficiencyCheckerBuilding::SetMachineStatusIncludeType(int32 in_machineStatusIncludeType)
{
	if (HasAuthority())
	{
		Server_SetMachineStatusIncludeType(in_machineStatusIncludeType);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling SetMachineStatusIncludeType at server"));

			rco->SetMachineStatusIncludeTypeRPC(this, in_machineStatusIncludeType);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_SetMachineStatusIncludeType(int32 in_machineStatusIncludeType)
{
	if (HasAuthority())
	{
		this->machineStatusIncludeType = in_machineStatusIncludeType;
		MarkDisplaySnapshotDirty();
	}
}

void AEfficiencyCheckerBuilding::UpdateBuilding(AFGBuildable* newBuildable)
{
	if (HasAuthority())
	{
		Server_UpdateBuilding(newBuildable);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling UpdateBuilding at server"));

			rco->UpdateBuildingRPC(this, newBuildable);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_UpdateBuilding(AFGBuildable* newBuildable)
{
	if (!IsInGameThread())
	{
		const TWeakObjectPtr<AEfficiencyCheckerBuilding> WeakThis(this);
		const TWeakObjectPtr<AFGBuildable> WeakBuildable(newBuildable);
		AsyncTask(
			ENamedThreads::GameThread,
			[WeakThis, WeakBuildable]()
			{
				if (AEfficiencyCheckerBuilding* StrongThis = WeakThis.Get())
				{
					StrongThis->Server_UpdateBuilding(WeakBuildable.Get());
				}
			}
			);

		return;
	}

	if (HasAuthority())
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT(" OnUpdateBuilding"));

		if (newBuildable)
		{
			Server_AddPendingBuilding(newBuildable);
			// Trigger event to start listening for possible dismantle before checking the usage
			AddOnDestroyBinding(newBuildable);
		}

		// Trigger specific building
		updateRequested = GetWorld()->GetRealTimeSeconds() + AEfficiencyCheckerConfiguration::configuration.autoUpdateTimeout;
		// Give a 5 seconds timeout

		EC_LOG_Display_Condition(TEXT("    Updating "), *GetName());

		SetActorTickEnabled(true);
		SetActorTickInterval(AEfficiencyCheckerConfiguration::configuration.autoUpdateTimeout);
		// mFactoryTickFunction.SetTickFunctionEnable(true);
		// mFactoryTickFunction.TickInterval = autoUpdateTimeout;

		checkTick_ = true;
		//checkFactoryTick_ = true;
		mustUpdate_ = true;
	}
	else
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT(" OnUpdateBuilding - no authority"));
	}

	EC_LOG_Display_Condition(TEXT("===="));
}

void AEfficiencyCheckerBuilding::UpdateBuildings(AFGBuildable* newBuildable)
{
	EC_LOG_Display_Condition(TEXT("EfficiencyCheckerBuilding: UpdateBuildings"));

	if (newBuildable)
	{
		EC_LOG_Display_Condition(TEXT("    New buildable: "), *newBuildable->GetName());

		//TArray<UActorComponent*> components = newBuildable->GetComponentsByClass(UFGFactoryConnectionComponent::StaticClass());
		//for (auto component : components) {
		//	UFGFactoryConnectionComponent* connectionComponent = Cast<UFGFactoryConnectionComponent>(component);

		//	if (connectionComponent->IsConnected()) {
		//		EC_LOG_Display_Condition(TEXT("        - "),  *component->GetName(), TEXT(" is connected to"), * connectionComponent->GetConnection()->GetOwner()->GetName());
		//	}
		//	else {
		//		EC_LOG_Display_Condition(TEXT( "        - "),  *component->GetName(), TEXT(" is not connected"));
		//	}
		//}
	}

	if (!AEfficiencyCheckerLogic::singleton.IsValid())
	{
		return;
	}

	TArray<TWeakObjectPtr<AEfficiencyCheckerBuilding>> efficiencyBuildings;
	{
		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		for (const auto& efficiencyBuilding : AEfficiencyCheckerLogic::singleton->allEfficiencyBuildings)
		{
			if (IsValid(efficiencyBuilding))
			{
				efficiencyBuildings.Add(efficiencyBuilding.Get());
			}
		}
	}

	// Trigger outside the shared lock: UpdateBuilding can start work that takes the
	// same lock again.
	for (const auto& efficiencyBuilding : efficiencyBuildings)
	{
		if (efficiencyBuilding.IsValid())
		{
			efficiencyBuilding->UpdateBuilding(newBuildable);
		}
	}

	EC_LOG_Display_Condition(TEXT("===="));
}

// UFUNCTION(BlueprintCallable, BlueprintPure = false, Category = "EfficiencyChecker")
void AEfficiencyCheckerBuilding::GetConnectedProduction
(
	float& out_injectedInput,
	float& out_limitedThroughput,
	float& out_requiredOutput,
	TSet<TSubclassOf<UFGItemDescriptor>>& out_injectedItems,
	TSet<AFGBuildable*>& connected,
	TArray<FProductionDetail>& producers,
	TArray<FProductionDetail>& consumers,
	bool& in_overflow,
	bool includeProductionDetails
)
{
	EC_LOG_Display_Condition(*getTagName(), *getTagName(), TEXT("GetConnectedProduction"));
	sinkDetected = false;

	CollectSettings collectSettings;
	collectSettings.SetLimitedThroughputPtr(&out_limitedThroughput);
	// collectSettings.SetInjectedItemsPtr(&out_injectedItems);
	collectSettings.SetConnectedPtr(&connected);
	collectSettings.SetMachineStatusIncludeType(machineStatusIncludeType);
	collectSettings.SetResourceForm(resourceForm);
	collectSettings.SetOverflowPtr(&in_overflow);

	//const FString indent(TEXT("    "));
	collectSettings.SetIndent(TEXT("    "));

	//const auto buildableSubsystem = AFGBuildableSubsystem::Get(GetWorld());
	collectSettings.SetBuildableSubsystem(AFGBuildableSubsystem::Get(GetWorld()));

	UFGConnectionComponent* inputConnector = nullptr;
	UFGConnectionComponent* outputConnector = nullptr;
	TSet<int32> fluidNetworkIds;

	// TSet<TSubclassOf<UFGItemDescriptor>> restrictedItems;

	float initialThroughtputLimit = 0;
	// in_overflow = false;
	collectSettings.SetOverflow(false);

	auto commonInfoSubsystem = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(commonInfoSubsystem))
	{
		collectSettings.SetOverflow(true);
		return;
	}

	if (AEfficiencyCheckerConfiguration::configuration.logicVersion < 2 && !AEfficiencyCheckerLogic::singleton.IsValid())
	{
		collectSettings.SetOverflow(true);
		return;
	}

	if (innerPipelineAttachment)
	{
		auto attachmentPipeConnections = innerPipelineAttachment->GetPipeConnections();

		TSubclassOf<UFGItemDescriptor> fluidItem;

		bool firstConnector = true;

		for (auto pipeConnection : attachmentPipeConnections)
		{
			if (!pipeConnection->IsConnected())
			{
				continue;
			}

			// Do not use itself as the starting location
			auto otherPipeConnection = pipeConnection->GetConnection();
			if (auto typedOtherPipeConnection = Cast<UFGPipeConnectionComponent>(otherPipeConnection))
			{
				if (typedOtherPipeConnection->GetPipeNetworkID() != INDEX_NONE)
				{
					fluidNetworkIds.Add(typedOtherPipeConnection->GetPipeNetworkID());
				}
			}

			outputConnector = inputConnector = otherPipeConnection;

			auto pipe = Cast<AFGBuildablePipeline>(otherPipeConnection->GetOwner());

			if (pipe)
			{
				if (firstConnector)
				{
					firstConnector = !firstConnector;

					initialThroughtputLimit = AEfficiencyCheckerLogic::getPipeSpeed(pipe);
				}
				else
				{
					initialThroughtputLimit = FMath::Min(AEfficiencyCheckerLogic::getPipeSpeed(pipe), initialThroughtputLimit);
				}
			}

			fluidItem = pipeConnection->GetFluidDescriptor();

		}

		if (fluidItem)
		{
			collectSettings.GetCurrentFilter().allowedFiltered = true;
			collectSettings.GetCurrentFilter().allowedItems.Add(fluidItem);

			// collectSettings.GetInjectedInput()[fluidItem];
			// collectSettings.GetRequiredOutput()[fluidItem];

			collectSettings.SetResourceForm(UFGItemDescriptor::GetForm(fluidItem));
		}
	}
	else if (resourceForm == EResourceForm::RF_SOLID)
	{
		// The checker is placed one metre away from the monitored conveyor along
		// its local normal. World +Z only points back to a horizontal belt; on a
		// vertical lift it points along the lift and makes reacquisition fail.
		const FVector anchorPoint =
			GetActorLocation() + GetActorRotation().RotateVector(FVector(0, 0, 100));

		EC_LOG_Display_Condition(
			*getTagName(),
			*getTagName(),
			TEXT("Anchor point: X = "),
			anchorPoint.X,
			TEXT(" / Y = "),
			anchorPoint.Y,
			TEXT(" / Z = "),
			anchorPoint.Z
			);

		AFGBuildableConveyorBase* currentConveyor = nullptr;
		FVector currenNearestCoord;

		auto SetCurrentConveyor = [this, &currentConveyor, &inputConnector, &outputConnector, &initialThroughtputLimit](AFGBuildableConveyorBase* Conveyor)
		{
			if (!IsValid(Conveyor))
			{
				return;
			}

			currentConveyor = Conveyor;
			conveyorToMonitor = Conveyor;
			inputConnector = Conveyor->GetConnection0();
			outputConnector = Conveyor->GetConnection1();
			initialThroughtputLimit = AEfficiencyCheckerLogic::getConveyorThroughput(Conveyor);
		};

		if (IsValid(conveyorToMonitor))
		{
			SetCurrentConveyor(conveyorToMonitor.Get());
		}

		// Attaching a splitter or merger to a belt/lift can replace the original
		// conveyor with new segments. The saved reference then becomes invalid.
		// Use the buildable spatial index before collision traces: conveyor lifts
		// intentionally have no primitive collision, so a trace alone cannot find
		// a replacement lift, especially when the attachment is on its height.
		if (!currentConveyor)
		{
			if (const AFGBuildableSubsystem* buildableSubsystem = AFGBuildableSubsystem::Get(GetWorld()))
			{
				constexpr float ConveyorSearchExtent = 300.0f;
				constexpr float ConveyorSnapTolerance = 250.0f;
				TArray<AFGBuildable*> nearbyBuildables;
				buildableSubsystem->GetCollidingBuildablesInBoundingBox(
					nearbyBuildables,
					FBox::BuildAABB(anchorPoint, FVector(ConveyorSearchExtent))
					);

				AFGBuildableConveyorBase* nearestConveyor = nullptr;
				float nearestDistanceSquared = FMath::Square(ConveyorSnapTolerance);

				for (AFGBuildable* nearbyBuildable : nearbyBuildables)
				{
					AFGBuildableConveyorBase* candidate = Cast<AFGBuildableConveyorBase>(nearbyBuildable);
					if (!IsValid(candidate))
					{
						continue;
					}

					FVector candidateLocation;
					FVector candidateDirection;
					const float candidateOffset = candidate->FindOffsetClosestToLocation(anchorPoint);
					candidate->GetLocationAndDirectionAtOffset(
						candidateOffset,
						candidateLocation,
						candidateDirection
						);

					const float distanceSquared = FVector::DistSquared(candidateLocation, anchorPoint);
					if (distanceSquared <= nearestDistanceSquared)
					{
						nearestDistanceSquared = distanceSquared;
						nearestConveyor = candidate;
						currenNearestCoord = candidateLocation;
					}
				}

				if (nearestConveyor)
				{
					SetCurrentConveyor(nearestConveyor);
					EC_LOG_Display_Condition(
						*getTagName(),
						TEXT("Reacquired conveyor/lift from buildable spatial index: "),
						*nearestConveyor->GetName()
						);
				}
			}
		}

		// TArray<AActor*> allBelts;
		//
		// if (IsInGameThread())
		// {
		//     UGameplayStatics::GetAllActorsOfClass(GetWorld(), AFGBuildableConveyorBelt::StaticClass(), allBelts);
		// }

		// Find intersecting belt
		TArray<AActor*> actorsToIgnore;
		actorsToIgnore.Add(this);

		TArray<struct FHitResult> hits;

		UKismetSystemLibrary::SphereTraceMulti(
			GetWorld(),
			anchorPoint,
			// Look from half meter below
			anchorPoint,
			50,
			// to half meter above
			traceChannel,
			false,
			actorsToIgnore,
			EDrawDebugTrace::None,
			hits,
			true
			);

		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);

		for (const auto& hit : hits)
		{
			if (currentConveyor)
			{
				break;
			}

			auto conveyor = Cast<AFGBuildableConveyorBase>(hit.GetActor());
			if (!conveyor)
			{
				continue;
			}

			FVector nearestCoord;
			FVector direction;
			conveyor->GetLocationAndDirectionAtOffset(conveyor->FindOffsetClosestToLocation(anchorPoint), nearestCoord, direction);

			if (FVector::PointsAreNear(nearestCoord, anchorPoint, 50) && (
				!currentConveyor || FVector::Distance(nearestCoord, anchorPoint) < FVector::Distance(currenNearestCoord, anchorPoint)
			))
			{
				currenNearestCoord = nearestCoord;

				auto connection0Location = conveyor->GetConnection0()->GetConnectorLocation();
				auto connection1Location = conveyor->GetConnection1()->GetConnectorLocation();

				if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
				{
					EC_LOG_Display(*getTagName(), TEXT("Found intersecting conveyor "), *conveyor->GetName());
					EC_LOG_Display(
						*getTagName(),
						TEXT("    connection 0: X = "),
						connection0Location.X,
						TEXT(" / Y = "),
						connection0Location.Y,
						TEXT(" / Z = "),
						connection0Location.Z
						);
					EC_LOG_Display(
						*getTagName(),
						TEXT("    connection 1: X = "),
						connection1Location.X,
						TEXT(" / Y = "),
						connection1Location.Y,
						TEXT(" / Z = "),
						connection1Location.Z
						);
					EC_LOG_Display(
						*getTagName(),
						TEXT("    nearest location: X = "),
						nearestCoord.X,
						TEXT(" / Y = "),
						nearestCoord.Y,
						TEXT(" / Z = "),
						nearestCoord.Z
						);
				}

				SetCurrentConveyor(conveyor);
			}
		}

		// if (!currentConveyor)
		// {
		// 	for (auto conveyorActor : AEfficiencyCheckerLogic::singleton->allBelts)
		// 	{
		// 		if (!IsValid(conveyorActor))
		// 		{
		// 			continue;
		// 		}
		//
		// 		auto conveyor = Cast<AFGBuildableConveyorBelt>(conveyorActor);
		//
		// 		if ((currentConveyor && conveyor->CreationTime < currentConveyor->CreationTime))
		// 		{
		// 			EC_LOG_Display_Condition(*getTagName(), TEXT("Conveyor "), *conveyor->GetName(), anchorPoint.X, TEXT(" was skipped"));
		//
		// 			continue;
		// 		}
		//
		// 		FVector nearestCoord;
		// 		FVector direction;
		// 		conveyor->GetLocationAndDirectionAtOffset(conveyor->FindOffsetClosestToLocation(anchorPoint), nearestCoord, direction);
		//
		// 		if (FVector::PointsAreNear(nearestCoord, anchorPoint, 50))
		// 		{
		// 			auto connection0Location = conveyor->GetConnection0()->GetConnectorLocation();
		// 			auto connection1Location = conveyor->GetConnection1()->GetConnectorLocation();
		//
		// 			if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		// 			{
		// 				EC_LOG_Display(*getTagName(), TEXT("Found intersecting conveyor "), *conveyor->GetName());
		// 				EC_LOG_Display(
		// 					*getTagName(),
		// 					TEXT("    connection 0: X = "),
		// 					connection0Location.X,
		// 					TEXT(" / Y = "),
		// 					connection0Location.Y,
		// 					TEXT(" / Z = "),
		// 					connection0Location.Z
		// 					);
		// 				EC_LOG_Display(
		// 					*getTagName(),
		// 					TEXT("    connection 1: X = "),
		// 					connection1Location.X,
		// 					TEXT(" / Y = "),
		// 					connection1Location.Y,
		// 					TEXT(" / Z = "),
		// 					connection1Location.Z
		// 					);
		// 				EC_LOG_Display(
		// 					*getTagName(),
		// 					TEXT("    nearest location: X = "),
		// 					nearestCoord.X,
		// 					TEXT(" / Y = "),
		// 					nearestCoord.Y,
		// 					TEXT(" / Z = "),
		// 					nearestCoord.Z
		// 					);
		// 			}
		//
		// 			currentConveyor = conveyor;
		// 			inputConnector = conveyor->GetConnection0();
		// 			outputConnector = conveyor->GetConnection1();
		//
		// 			initialThroughtputLimit = conveyor->GetSpeed() / 2;
		// 		}
		// 	}
		// }

		if (inputConnector || outputConnector)
		{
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
	}
	else if ((resourceForm == EResourceForm::RF_LIQUID || resourceForm == EResourceForm::RF_GAS) && placementType == EPlacementType::PT_WALL)
	{
		auto anchorPoint = GetActorLocation();

		EC_LOG_Display_Condition(*getTagName(), TEXT("Anchor point: X = "), anchorPoint.X, TEXT(" / Y = "), anchorPoint.Y, TEXT(" / Z = "), anchorPoint.Z);

		AFGBuildablePipeline* currentPipe = nullptr;
		FVector currenNearestCoord;

		// Find intersecting pipe
		TArray<AActor*> actorsToIgnore;
		actorsToIgnore.Add(this);

		TArray<struct FHitResult> hits;

		UKismetSystemLibrary::SphereTraceMulti(
			GetWorld(),
			anchorPoint,
			anchorPoint,
			50,
			traceChannel,
			false,
			actorsToIgnore,
			EDrawDebugTrace::None,
			hits,
			true
			);

		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);

		for (const auto& hit : hits)
		{
			auto pipe = Cast<AFGBuildablePipeline>(hit.GetActor());
			if (!pipe)
			{
				continue;
			}

			auto connection0Location = pipe->GetPipeConnection0()->GetConnectorLocation();
			auto connection1Location = pipe->GetPipeConnection1()->GetConnectorLocation();

			auto atConnection = FVector::PointsAreNear(connection0Location, anchorPoint, 1) ||
				FVector::PointsAreNear(connection1Location, anchorPoint, 1);

			auto closestLocation = false;

			if (!atConnection)
			{
				// Check if the pipe pass throught, instead of connecting with the wall checker
				FVector nearestCoord;
				FVector direction;
				pipe->GetLocationAndDirectionAtOffset(pipe->FindOffsetClosestToLocation(anchorPoint), nearestCoord, direction);

				closestLocation = FVector::PointsAreNear(nearestCoord, anchorPoint, 50) && (
					!currentPipe || FVector::Distance(nearestCoord, anchorPoint) < FVector::Distance(currenNearestCoord, anchorPoint)
				);

				if (closestLocation)
				{
					currenNearestCoord = nearestCoord;
				}
			}

			if (atConnection || closestLocation)
			{
				if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
				{
					EC_LOG_Display(*getTagName(), TEXT("Found connected pipe "), *pipe->GetName());
					EC_LOG_Display(
						*getTagName(),
						TEXT("    connection 0: X = "),
						connection0Location.X,
						TEXT(" / Y = "),
						connection0Location.Y,
						TEXT(" / Z = "),
						connection0Location.Z
						);
					EC_LOG_Display(
						*getTagName(),
						TEXT("    connection 1: X = "),
						connection1Location.X,
						TEXT(" / Y = "),
						connection1Location.Y,
						TEXT(" / Z = "),
						connection1Location.Z
						);
				}

				currentPipe = pipe;
				if (pipe->GetPipeConnection0()->GetPipeNetworkID() != INDEX_NONE)
				{
					fluidNetworkIds.Add(pipe->GetPipeConnection0()->GetPipeNetworkID());
				}
				if (pipe->GetPipeConnection1()->GetPipeNetworkID() != INDEX_NONE)
				{
					fluidNetworkIds.Add(pipe->GetPipeConnection1()->GetPipeNetworkID());
				}
				if (pipe->GetPipeConnection0()->IsConnected())
				{
					outputConnector = inputConnector = pipe->GetPipeConnection0();
				}
				else if (pipe->GetPipeConnection1()->IsConnected())
				{
					outputConnector = inputConnector = pipe->GetPipeConnection1();
				}

				TSubclassOf<UFGItemDescriptor> fluidItem = pipe->GetPipeConnection0()->GetFluidDescriptor();
				if (!fluidItem)
				{
					fluidItem = pipe->GetPipeConnection1()->GetFluidDescriptor();
				}

				if (fluidItem)
				{
					collectSettings.GetCurrentFilter().allowedFiltered = true;
					collectSettings.GetCurrentFilter().allowedItems.Add(fluidItem);

					// collectSettings.GetInjectedInput()[fluidItem];
					// collectSettings.GetRequiredOutput()[fluidItem];

					collectSettings.SetResourceForm(UFGItemDescriptor::GetForm(fluidItem));
				}

				initialThroughtputLimit = AEfficiencyCheckerLogic::getPipeSpeed(pipe);

				if (atConnection)
				{
					break;
				}
			}
		}

		// if (!currentPipe) {
		// 	for (auto pipeActor : AEfficiencyCheckerLogic::singleton->allPipes)
		// 	{
		// 		if (!IsValid(pipeActor))
		// 		{
		// 			continue;
		// 		}
		//
		// 		auto pipe = Cast<AFGBuildablePipeline>(pipeActor);
		//
		// 		if (currentPipe && pipe->CreationTime < currentPipe->CreationTime)
		// 		{
		// 			EC_LOG_Display_Condition(*getTagName(), TEXT("Pipe "), *pipe->GetName(), anchorPoint.X, TEXT(" was skipped"));
		//
		// 			continue;
		// 		}
		//
		// 		auto connection0Location = pipe->GetPipeConnection0()->GetConnectorLocation();
		// 		auto connection1Location = pipe->GetPipeConnection1()->GetConnectorLocation();
		//
		// 		if (FVector::PointsAreNear(connection0Location, anchorPoint, 1) ||
		// 			FVector::PointsAreNear(connection1Location, anchorPoint, 1))
		// 		{
		// 			if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		// 			{
		// 				EC_LOG_Display(*getTagName(), TEXT("Found connected pipe "), *pipe->GetName());
		// 				EC_LOG_Display(
		// 					*getTagName(),
		// 					TEXT("    connection 0: X = "),
		// 					connection0Location.X,
		// 					TEXT(" / Y = "),
		// 					connection0Location.Y,
		// 					TEXT(" / Z = "),
		// 					connection0Location.Z
		// 					);
		// 				EC_LOG_Display(
		// 					*getTagName(),
		// 					TEXT("    connection 1: X = "),
		// 					connection1Location.X,
		// 					TEXT(" / Y = "),
		// 					connection1Location.Y,
		// 					TEXT(" / Z = "),
		// 					connection1Location.Z
		// 					);
		// 			}
		//
		// 			currentPipe = pipe;
		// 			if (pipe->GetPipeConnection0()->IsConnected())
		// 			{
		// 				inputConnector = pipe->GetPipeConnection0();
		// 				outputConnector = pipe->GetPipeConnection0();
		// 			}
		// 			else if (pipe->GetPipeConnection1()->IsConnected())
		// 			{
		// 				inputConnector = pipe->GetPipeConnection1();
		// 				outputConnector = pipe->GetPipeConnection1();
		// 			}
		//
		// 			TSubclassOf<UFGItemDescriptor> fluidItem = pipe->GetPipeConnection0()->GetFluidDescriptor();
		// 			if (! fluidItem)
		// 			{
		// 				fluidItem = pipe->GetPipeConnection1()->GetFluidDescriptor();
		// 			}
		//
		// 			if (fluidItem)
		// 			{
		// 				collectSettings.GetCurrentFilter().allowedFiltered = true;
		// 				collectSettings.GetCurrentFilter().allowedItems.Add(fluidItem);
		//
		// 				collectSettings.GetInjectedInput()[fluidItem];
		// 				collectSettings.GetRequiredOutput()[fluidItem];
		//
		// 				// collectSettings.GetInjectedItems().Add(fluidItem);
		// 			}
		//
		// 			initialThroughtputLimit = AEfficiencyCheckerLogic::getPipeSpeed(pipe);
		//
		// 			break;
		// 		}
		// 	}
		// }
	}

	float limitedThroughputIn = customInjectedInput ? injectedInput : initialThroughtputLimit;
	float limitedThroughputOut = customRequiredOutput ? requiredOutput : initialThroughtputLimit;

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

	if (AEfficiencyCheckerConfiguration::configuration.logicVersion >= 2)
	{
		if (inputConnector)
		{
			if (auto inputPipeConnection = Cast<UFGPipeConnectionComponent>(inputConnector))
			{
				if (inputPipeConnection->GetPipeNetworkID() != INDEX_NONE)
				{
					fluidNetworkIds.Add(inputPipeConnection->GetPipeNetworkID());
				}
			}

			collectSettings.SetConnector(inputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputIn);

			AEfficiencyCheckerLogic2::collectInput(commonInfoSubsystem, collectSettings);

			// The pipe subsystem's network id is authoritative even when a long saved
			// network contains a missing direct component pointer. If the physical walk
			// found no producer, query a short-lived shared index of fluid producers.
			// The cache is rebuilt at most once every two seconds for all checkers, so
			// hundreds of checkers do not each scan every buildable in the world.
			if (!customInjectedInput &&
				!collectSettings.GetOverflow() &&
				collectSettings.GetInjectedInputTotal() <= KINDA_SMALL_NUMBER &&
				!fluidNetworkIds.IsEmpty())
			{
				RefreshFluidProducerNetworkCache(GetWorld(), collectSettings.GetBuildableSubsystem());

				int32 producerPortCount = 0;
				for (const int32 networkId : fluidNetworkIds)
				{
					const auto* producerConnections =
						FluidProducerNetworkCache.ProducerConnectionsByNetwork.Find(networkId);
					if (!producerConnections)
					{
						continue;
					}

					for (const TWeakObjectPtr<UFGPipeConnectionComponent>& weakProducerConnection : *producerConnections)
					{
						UFGPipeConnectionComponent* producerConnection = weakProducerConnection.Get();
						if (!IsValid(producerConnection))
						{
							continue;
						}

						++producerPortCount;
						CollectSettings producerSettings(collectSettings);
						producerSettings.SetConnector(producerConnection, true);
						producerSettings.SetLimitedThroughput(limitedThroughputIn, true);
						producerSettings.SetLevel(0, true);
						producerSettings.SetIndent(TEXT("        "), true);
						AEfficiencyCheckerLogic2::collectInput(commonInfoSubsystem, producerSettings);
					}
				}

				EC_LOG_Display_Condition(
					*getTagName(),
					TEXT("Network-id producer fallback: networks="), fluidNetworkIds.Num(),
					TEXT(" producerPorts="), producerPortCount,
					TEXT(" injected="), collectSettings.GetInjectedInputTotal(), TEXT(" m³/min")
					);
			}

			limitedThroughputIn = collectSettings.GetLimitedThroughput();
			out_injectedInput = collectSettings.GetInjectedInputTotal();

		}

		if (outputConnector && !collectSettings.GetOverflow())
		{
			collectSettings.GetSeenActors().clear();

			collectSettings.SetConnector(outputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputOut);

			AEfficiencyCheckerLogic2::collectOutput(commonInfoSubsystem, collectSettings);

			limitedThroughputOut = collectSettings.GetLimitedThroughput();
			out_requiredOutput = collectSettings.GetRequiredOutputTotal();

			if (collectSettings.GetInjectedInput().empty())
			{
				for (auto entry : collectSettings.GetRequiredOutput())
				{
					// collectSettings.GetInjectedItems().Add(entry.first);
					collectSettings.GetInjectedInput()[entry.first];
				}
			}
		}

		for (const auto& entry : collectSettings.GetInjectedInput())
		{
			out_injectedItems.Add(entry.first);
		}
	}
	else
	{
		if (inputConnector)
		{
			collectSettings.SetConnector(inputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputIn);

			AEfficiencyCheckerLogic::singleton->collectInput(
				commonInfoSubsystem,
				collectSettings.GetResourceForm(),
				collectSettings.GetCustomInjectedInput(),
				inputConnector,
				out_injectedInput,
				collectSettings.GetLimitedThroughput(),
				collectSettings.GetSeenActors(),
				collectSettings.GetConnected(),
				out_injectedItems,
				collectSettings.GetCurrentFilter().allowedItems,
				collectSettings.GetBuildableSubsystem(),
				collectSettings.GetLevel(),
				collectSettings.GetOverflow(),
				collectSettings.GetIndent(),
				collectSettings.GetTimeout(),
				collectSettings.GetMachineStatusIncludeType()
				);

			limitedThroughputIn = collectSettings.GetLimitedThroughput();

			if (injectedItems.Num())
			{
				collectSettings.GetInjectedInput()[*injectedItems.begin()] = out_injectedInput;
			}
		}

		if (outputConnector && !customRequiredOutput && !collectSettings.GetOverflow())
		{
			collectSettings.GetSeenActors().clear();

			collectSettings.SetConnector(outputConnector);
			collectSettings.SetLimitedThroughput(limitedThroughputOut);

			AEfficiencyCheckerLogic::singleton->collectOutput(
				commonInfoSubsystem,
				collectSettings.GetResourceForm(),
				collectSettings.GetConnector(),
				out_requiredOutput,
				collectSettings.GetLimitedThroughput(),
				collectSettings.GetSeenActors(),
				collectSettings.GetConnected(),
				out_injectedItems,
				collectSettings.GetBuildableSubsystem(),
				collectSettings.GetLevel(),
				collectSettings.GetOverflow(),
				collectSettings.GetIndent(),
				collectSettings.GetTimeout(),
				collectSettings.GetMachineStatusIncludeType()
				);

			limitedThroughputOut = collectSettings.GetLimitedThroughput();

			if (injectedItems.Num())
			{
				collectSettings.GetRequiredOutput()[*injectedItems.begin()] = out_requiredOutput;
			}
		}
	}

	if (IS_EC_LOG_LEVEL(ELogVerbosity::Log) && !inputConnector && !outputConnector)
	{
		if (resourceForm == EResourceForm::RF_SOLID)
		{
			EC_LOG_Display(*getTagName(), TEXT("GetConnectedProduction: no intersecting belt"));
		}
		else
		{
			EC_LOG_Display(*getTagName(), TEXT("GetConnectedProduction: no intersecting pipe"));
		}
	}

	// The Sink is an unlimited consumer, so it has no meaningful numerical
	// Required Output. Keep the normal numeric value intact and expose a
	// dedicated state for UI code instead.
	for (const auto& seenActor : collectSettings.GetSeenActors())
	{
		if (IsValid(seenActor.first) && Cast<AFGBuildableResourceSink>(seenActor.first))
		{
			sinkDetected = true;
			connected.Add(Cast<AFGBuildable>(seenActor.first));
			break;
		}
	}

	out_limitedThroughput = FMath::Min(limitedThroughputIn, limitedThroughputOut);

	EC_LOG_Display_Condition(TEXT("===="));
}

void AEfficiencyCheckerBuilding::UpdateConnectedProduction
(
	const bool keepCustomInput,
	const bool hasCustomInjectedInput,
	float in_customInjectedInput,
	const bool keepCustomOutput,
	const bool hasCustomRequiredOutput,
	float in_customRequiredOutput,
	bool includeProductionDetails
)
{
	if (HasAuthority())
	{
		Server_UpdateConnectedProduction(
			keepCustomInput,
			hasCustomInjectedInput,
			in_customInjectedInput,
			keepCustomOutput,
			hasCustomRequiredOutput,
			in_customRequiredOutput,
			includeProductionDetails
			);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling UpdateConnectedProduction at server"));

			rco->UpdateConnectedProductionRPC(
				this,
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
}

void AEfficiencyCheckerBuilding::Server_UpdateConnectedProduction
(
	const bool keepCustomInput,
	const bool hasCustomInjectedInput,
	float in_customInjectedInput,
	const bool keepCustomOutput,
	const bool hasCustomRequiredOutput,
	float in_customRequiredOutput,
	bool includeProductionDetails
)
{
	if (!IsInGameThread())
	{
		const TWeakObjectPtr<AEfficiencyCheckerBuilding> WeakThis(this);
		AsyncTask(
			ENamedThreads::GameThread,
			[WeakThis, keepCustomInput, hasCustomInjectedInput, in_customInjectedInput, keepCustomOutput, hasCustomRequiredOutput, in_customRequiredOutput, includeProductionDetails]()
			{
				if (AEfficiencyCheckerBuilding* StrongThis = WeakThis.Get())
				{
					StrongThis->Server_UpdateConnectedProduction(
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
			);

		return;
	}

	if (HasAuthority())
	{
		FEfficiencyCheckerUpdateRequest Request;
		Request.KeepCustomInput = keepCustomInput;
		Request.HasCustomInjectedInput = hasCustomInjectedInput;
		Request.CustomInjectedInput = in_customInjectedInput;
		Request.KeepCustomOutput = keepCustomOutput;
		Request.HasCustomRequiredOutput = hasCustomRequiredOutput;
		Request.CustomRequiredOutput = in_customRequiredOutput;
		Request.IncludeProductionDetails = includeProductionDetails;

		if (UEfficiencyCheckerUpdateSubsystem* Scheduler = UEfficiencyCheckerUpdateSubsystem::Get(this))
		{
			Scheduler->Enqueue(this, Request);
		}
		else
		{
			ExecuteScheduledUpdate(
				keepCustomInput,
				hasCustomInjectedInput,
				in_customInjectedInput,
				keepCustomOutput,
				hasCustomRequiredOutput,
				in_customRequiredOutput,
				includeProductionDetails);
		}
	}
	else
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT("Server_UpdateConnectedProduction - no authority"));
	}
}

void AEfficiencyCheckerBuilding::ExecuteScheduledUpdate
(
	const bool keepCustomInput,
	const bool hasCustomInjectedInput,
	float in_customInjectedInput,
	const bool keepCustomOutput,
	const bool hasCustomRequiredOutput,
	float in_customRequiredOutput,
	bool includeProductionDetails
)
{
	if (HasAuthority())
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT("ExecuteScheduledUpdate"));

		limitedThroughput = 0;

		const TSet<TObjectPtr<AFGBuildable>> connectionsToUnbind(connectedBuildables);

		connectedBuildables.Empty();
		TSet<AFGBuildable*> newConnectedBuildables;

		if (!keepCustomInput)
		{
			customInjectedInput = hasCustomInjectedInput;

			if (customInjectedInput)
			{
				injectedInput = in_customInjectedInput;
			}
		}

		if (! customInjectedInput)
		{
			injectedInput = 0;
		}

		if (!keepCustomOutput)
		{
			customRequiredOutput = hasCustomRequiredOutput;

			if (customRequiredOutput)
			{
				requiredOutput = in_customRequiredOutput;
			}
		}

		if (!customRequiredOutput)
		{
			requiredOutput = 0;
		}

		TSet<TSubclassOf<UFGItemDescriptor>> injectedItemsSet;

		overflow = false;

		TArray<FProductionDetail> producers;
		TArray<FProductionDetail> consumers;

		float tempInjectedInput = 0;
		float tempRequiredOutput = 0;

		GetConnectedProduction(
			tempInjectedInput,
			limitedThroughput,
			tempRequiredOutput,
			injectedItemsSet,
			newConnectedBuildables,
			producers,
			consumers,
			overflow,
			includeProductionDetails
			);

		for (AFGBuildable* ConnectedBuildable : newConnectedBuildables)
		{
			if (IsValid(ConnectedBuildable))
			{
				connectedBuildables.Add(ConnectedBuildable);
			}
		}

		if (!customInjectedInput)
		{
			injectedInput = tempInjectedInput;
		}
		if (!customRequiredOutput)
		{
			requiredOutput = tempRequiredOutput;
		}

		injectedItems = injectedItemsSet.Array();

		// Some modded connections can temporarily expose an inventory entry whose
		// descriptor class is null. Never replicate that value to the popup: its
		// Blueprint ultimately asks the descriptor for its display name.
		const int32 removedInvalidInjectedItems = injectedItems.RemoveAll(
			[](const TSubclassOf<UFGItemDescriptor>& itemClass)
			{
				return !IsValid(itemClass.Get());
			}
		);

		if (removedInvalidInjectedItems > 0)
		{
			UE_LOG(
				LogEfficiencyChecker,
				Warning,
				TEXT("%s: ignored %d injected item(s) with a null descriptor class"),
				*GetName(),
				removedInvalidInjectedItems
			);
		}

		lastUpdated = GetWorld()->GetTimeSeconds();
		updateRequested = 0;

		SetActorTickEnabled(false);
		//mFactoryTickFunction.SetTickFunctionEnable(false);

		if ((AEfficiencyCheckerConfiguration::configuration.autoUpdate && autoUpdateMode == EAutoUpdateType::AUT_USE_DEFAULT) ||
			autoUpdateMode == EAutoUpdateType::AUT_ENABLED)
		{
			// Remove bindings for all that are on connectionsToUnbind but not on connectedBuildables
			const auto bindingsToRemove = connectionsToUnbind.Difference(connectedBuildables);
			removeOnDestroyBindings(bindingsToRemove);
			removeOnRecipeChangedBindings(bindingsToRemove);
			removeOnSortRulesChangedDelegateBindings(bindingsToRemove);

			// Add bindings for all that are on connectedBuildables but not on connectionsToUnbind
			const auto bindingsToAdd = connectedBuildables.Difference(connectionsToUnbind);
			addOnDestroyBindings(bindingsToAdd);
			addOnRecipeChangedBindings(bindingsToAdd);
			addOnSortRulesChangedDelegateBindings(bindingsToAdd);
		}

		MarkDisplaySnapshotDirty();

		// Send the Sink state in the same display snapshot as the displayed
		// values. Property replication may otherwise reach a client after
		// UpdateItem, causing the widget to refresh while sinkDetected is still
		// false. The public event keeps its existing Blueprint signature.
		UpdateItem(
			injectedInput,
			limitedThroughput,
			sinkDetected ? -1.0f : requiredOutput,
			injectedItems,
			producers,
			consumers,
			overflow
			);
	}
	else
	{
		EC_LOG_Display_Condition(*getTagName(), TEXT("ExecuteScheduledUpdate - no authority"));
	}

	EC_LOG_Display_Condition(TEXT("===="));
}

void AEfficiencyCheckerBuilding::addOnDestroyBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		if (IsValid(building))
		{
			AddOnDestroyBinding(building.Get());
		}
	}
}

void AEfficiencyCheckerBuilding::removeOnDestroyBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		if (IsValid(building))
		{
			RemoveOnDestroyBinding(building.Get());
		}
	}
}

void AEfficiencyCheckerBuilding::addOnSortRulesChangedDelegateBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		const auto smart = Cast<AFGBuildableSplitterSmart>(building.Get());
		if (smart)
		{
			AddOnSortRulesChangedDelegateBinding(smart);
		}
	}
}

void AEfficiencyCheckerBuilding::removeOnSortRulesChangedDelegateBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		const auto smart = Cast<AFGBuildableSplitterSmart>(building.Get());
		if (smart)
		{
			RemoveOnSortRulesChangedDelegateBinding(smart);
		}
	}
}

void AEfficiencyCheckerBuilding::addOnRecipeChangedBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		const auto manufacturer = Cast<AFGBuildableManufacturer>(building.Get());
		if (manufacturer)
		{
			AddOnRecipeChangedBinding(manufacturer);
		}
	}
}

void AEfficiencyCheckerBuilding::removeOnRecipeChangedBindings(const TSet<TObjectPtr<AFGBuildable>>& buildings)
{
	for (const TObjectPtr<AFGBuildable>& building : buildings)
	{
		const auto manufacturer = Cast<AFGBuildableManufacturer>(building.Get());
		if (manufacturer)
		{
			RemoveOnRecipeChangedBinding(manufacturer);
		}
	}
}

void AEfficiencyCheckerBuilding::RemoveBuilding(AFGBuildable* buildable)
{
	if (HasAuthority())
	{
		Server_RemoveBuilding(buildable);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling RemoveBuilding at server"));

			rco->RemoveBuildingRPC(this, buildable);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_RemoveBuilding(AFGBuildable* buildable)
{
	if (HasAuthority())
	{
		pendingBuildables.Remove(buildable);
		connectedBuildables.Remove(buildable);

		if (conveyorToMonitor.Get() == buildable)
		{
			conveyorToMonitor = nullptr;
		}
	}
}

void AEfficiencyCheckerBuilding::setPendingPotentialCallback(class AFGBuildableFactory* buildable, float potential)
{
	if (!AEfficiencyCheckerLogic::singleton.IsValid())
	{
		return;
	}

	EC_LOG_Display_Condition(
		TEXT("SetPendingPotential of building "),
		*GetPathNameSafe(buildable),
		TEXT(" to "),
		potential
		);

	TArray<TWeakObjectPtr<AEfficiencyCheckerBuilding>> efficiencyBuildings;
	{
		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		for (const auto& efficiencyBuilding : AEfficiencyCheckerLogic::singleton->allEfficiencyBuildings)
		{
			if (IsValid(efficiencyBuilding) && efficiencyBuilding->HasAuthority() && efficiencyBuilding->connectedBuildables.Contains(buildable))
			{
				efficiencyBuildings.Add(efficiencyBuilding.Get());
			}
		}
	}

	for (const auto& efficiencyBuilding : efficiencyBuildings)
	{
		if (efficiencyBuilding.IsValid())
		{
			efficiencyBuilding->Server_UpdateConnectedProduction(true, false, 0, true, false, 0);
		}
	}
}

void AEfficiencyCheckerBuilding::setPendingProductionBoostCallback(class AFGBuildableFactory* buildable, float productionBoost)
{
	if (!AEfficiencyCheckerLogic::singleton.IsValid())
	{
		return;
	}

	EC_LOG_Display_Condition(
		TEXT("setPendingProductionBoost of building "),
		*GetPathNameSafe(buildable),
		TEXT(" to "),
		productionBoost
		);

	TArray<TWeakObjectPtr<AEfficiencyCheckerBuilding>> efficiencyBuildings;
	{
		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		for (const auto& efficiencyBuilding : AEfficiencyCheckerLogic::singleton->allEfficiencyBuildings)
		{
			if (IsValid(efficiencyBuilding) && efficiencyBuilding->HasAuthority() && efficiencyBuilding->connectedBuildables.Contains(buildable))
			{
				efficiencyBuildings.Add(efficiencyBuilding.Get());
			}
		}
	}

	for (const auto& efficiencyBuilding : efficiencyBuildings)
	{
		if (efficiencyBuilding.IsValid())
		{
			efficiencyBuilding->Server_UpdateConnectedProduction(true, false, 0, true, false, 0);
		}
	}
}

void AEfficiencyCheckerBuilding::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, injectedItems);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, injectedInput);
	DOREPLIFETIME(AEfficiencyCheckerBuilding, customInjectedInput);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, limitedThroughput);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, requiredOutput);
	DOREPLIFETIME(AEfficiencyCheckerBuilding, customRequiredOutput);
	DOREPLIFETIME(AEfficiencyCheckerBuilding, sinkDetected);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, overflow);
	DOREPLIFETIME(AEfficiencyCheckerBuilding, displayRevision);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, autoUpdateMode);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, machineStatusIncludeType);

	DOREPLIFETIME(AEfficiencyCheckerBuilding, innerPipelineAttachment);

	// DOREPLIFETIME(AEfficiencyCheckerBuilding, connectedBuildables);

	// DOREPLIFETIME(AEfficiencyCheckerBuilding, pendingBuildables);
}

void AEfficiencyCheckerBuilding::AddPendingBuilding(AFGBuildable* buildable)
{
	if (HasAuthority())
	{
		Server_AddPendingBuilding(buildable);
	}
	else
	{
		auto rco = UEfficiencyCheckerRCO::getRCO(GetWorld());
		if (rco)
		{
			EC_LOG_Display_Condition(*getTagName(), TEXT("Calling AddPendingBuilding at server"));

			rco->AddPendingBuildingRPC(this, buildable);
		}
	}
}

void AEfficiencyCheckerBuilding::Server_AddPendingBuilding(AFGBuildable* buildable)
{
	if (HasAuthority())
	{
		pendingBuildables.Add(buildable);
	}
}

FText AEfficiencyCheckerBuilding::GetRequiredOutputDisplayText() const
{
	return sinkDetected
		? FText::FromString(TEXT("Sink detected"))
		: FText::AsNumber(requiredOutput);
}

void AEfficiencyCheckerBuilding::BroadcastCurrentSnapshot()
{
	const TArray<FProductionDetail> emptyDetails;
	UpdateItem_Implementation(
		injectedInput,
		limitedThroughput,
		sinkDetected ? -1.0f : requiredOutput,
		injectedItems,
		emptyDetails,
		emptyDetails,
		overflow
		);
}

void AEfficiencyCheckerBuilding::MarkDisplaySnapshotDirty()
{
	if (!HasAuthority())
	{
		return;
	}

	++displayRevision;
	FlushNetDormancy();
	ForceNetUpdate();
}

void AEfficiencyCheckerBuilding::OnRep_DisplayRevision()
{
	BroadcastCurrentSnapshot();
}

void AEfficiencyCheckerBuilding::UpdateItem_Implementation
(
	float in_injectedInput,
	float in_limitedThroughput,
	float in_requiredOutput,
	const TArray<TSubclassOf<UFGItemDescriptor>>& in_injectedItems,
	const TArray<FProductionDetail>& in_producers,
	const TArray<FProductionDetail>& in_consumers,
	bool in_overflow
)
{
	// Decode the internal marker before synchronously broadcasting the
	// Blueprint event. IsSinkDetected() is therefore already correct when the
	// popup handles OnUpdateItem on every peer.
	sinkDetected = in_requiredOutput < 0.0f;
	const float eventRequiredOutput = sinkDetected ? 0.0f : in_requiredOutput;

	// NetMulticast parameters may contain null classes when another mod changes
	// an inventory or destroys a connected building during the scan. Sanitize
	// the payload before invoking Blueprint listeners.
	TArray<TSubclassOf<UFGItemDescriptor>> validInjectedItems = in_injectedItems;
	validInjectedItems.RemoveAll(
		[](const TSubclassOf<UFGItemDescriptor>& itemClass)
		{
			return !IsValid(itemClass.Get());
		}
	);

	TArray<FProductionDetail> validProducers = in_producers;
	validProducers.RemoveAll(
		[](const FProductionDetail& detail)
		{
			return !IsValid(detail.buildingType.Get());
		}
	);

	TArray<FProductionDetail> validConsumers = in_consumers;
	validConsumers.RemoveAll(
		[](const FProductionDetail& detail)
		{
			return !IsValid(detail.buildingType.Get());
		}
	);

	if (!OnUpdateItem.IsBound())
	{
		return;
	}

	OnUpdateItem.Broadcast(
		in_injectedInput,
		in_limitedThroughput,
		eventRequiredOutput,
		validInjectedItems,
		validProducers,
		validConsumers,
		in_overflow
		);
}

#ifndef OPTIMIZE
UE_ENABLE_OPTIMIZATION_SHIP
#endif
