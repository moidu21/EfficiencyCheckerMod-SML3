#include "Logic/EfficiencyCheckerLogic2.h"
#include "Util/ECMOptimize.h"
#include "Util/Helpers.h"
#include "EfficiencyCheckerBuilding.h"
#include "FGBuildableSubsystem.h"
#include "FGRailroadSubsystem.h"
#include "FGRailroadTimeTable.h"
#include "FGTrain.h"
#include "FGTrainStationIdentifier.h"
#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildableAttachmentSplitter.h"
#include "Buildables/FGBuildableConveyorAttachment.h"
#include "Buildables/FGBuildableConveyorBase.h"
#include "Buildables/FGBuildableConveyorBelt.h"
#include "Buildables/FGBuildableDockingStation.h"
#include "Buildables/FGBuildableDroneStation.h"
#include "Buildables/FGBuildableFrackingActivator.h"
#include "Buildables/FGBuildableGeneratorFuel.h"
#include "Buildables/FGBuildableGeneratorNuclear.h"
#include "Buildables/FGBuildableManufacturer.h"
#include "Buildables/FGBuildablePipeline.h"
#include "Buildables/FGBuildablePipelineAttachment.h"
#include "Buildables/FGBuildableRailroadStation.h"
#include "Buildables/FGBuildableResourceExtractor.h"
#include "Buildables/FGBuildableStorage.h"
#include "Buildables/FGBuildableTrainPlatform.h"
#include "Buildables/FGBuildableTrainPlatformCargo.h"
#include "Kismet/GameplayStatics.h"
#include "Logic/CollectSettings.h"
#include "Logic/EfficiencyCheckerLogic.h"
#include "Resources/FGEquipmentDescriptor.h"
#include "Util/ECMLogging.h"
#include "Util/EfficiencyCheckerConfiguration.h"

#include <set>

#include "FGBuildablePowerBooster.h"
#include "FGTrainPlatformConnection.h"
#include "UFGItemDescriptorPowerBoosterFuel.h"
#include "Buildables/FGBuildableFactorySimpleProducer.h"
#include "Buildables/FGBuildablePipelinePump.h"
#include "Buildables/FGBuildablePortal.h"
#include "Buildables/FGBuildableSplitterSmart.h"
#include "FGPipeConnectionComponent.h"
#include "Reflection/BlueprintReflectionLibrary.h"
#include "Reflection/ReflectionHelper.h"
#include "Resources/FGItemDescriptorNuclearFuel.h"
#include "Subsystems/CommonInfoSubsystem.h"
#include "Util/MarcioCommonLibsUtils.h"

#ifndef OPTIMIZE
UE_DISABLE_OPTIMIZATION_SHIP
#endif

bool (*AEfficiencyCheckerLogic2::containsActor)(const std::map<AActor*, TSet<TSubclassOf<UFGItemDescriptor>>>& seenActors, AActor* actor) = &AEfficiencyCheckerLogic::containsActor;
bool (*AEfficiencyCheckerLogic2::actorContainsItem)
	(const std::map<AActor*, TSet<TSubclassOf<UFGItemDescriptor>>>& seenActors, AActor* actor, const TSubclassOf<UFGItemDescriptor>& item) = &
	AEfficiencyCheckerLogic::actorContainsItem;
// void (*AEfficiencyCheckerLogic2::addAllItemsToActor)
// 	(std::map<AActor*, TSet<TSubclassOf<UFGItemDescriptor>>>& seenActors, AActor* actor, const TSet<TSubclassOf<UFGItemDescriptor>>& items) = &
// 	AEfficiencyCheckerLogic::addAllItemsToActor;

float (*AEfficiencyCheckerLogic2::getPipeSpeed)(class AFGBuildablePipeline* pipe) = &AEfficiencyCheckerLogic::getPipeSpeed;
EPipeConnectionType (*AEfficiencyCheckerLogic2::getConnectedPipeConnectionType)
	(class UFGPipeConnectionComponent* component) = &AEfficiencyCheckerLogic::getConnectedPipeConnectionType;

void AEfficiencyCheckerLogic2::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	Super::EndPlay(EndPlayReason);
}

void lodAttachmentConnector(CollectSettings& collectSettings, UFGConnectionComponent* connection)
{
	EC_LOG_Display_Condition(
		/**getTimeStamp(),*/
		*collectSettings.GetIndent(),
		TEXT("    Collecting from "),
		*connection->GetName()
		);
}

namespace
{
	constexpr float PipeEndpointSearchTolerance = 5.0f;
	constexpr float PipeEndpointCellSize = 10.0f;
	// Branch depth, not conveyor length: linear belts and lifts are handled by the
	// iterative part of the walker. Large balancer trees can nevertheless exceed
	// the legacy value of 100, so keep a generous cycle-safety ceiling and let the
	// existing actor/item visited sets and wall-clock timeout do the normal stop.
	constexpr int32 MaximumTraversalDepth = 512;

	struct FPipeEndpointSpatialCache
	{
		TWeakObjectPtr<UWorld> World;
		float RebuiltAt = -TNumericLimits<float>::Max();
		TMap<FIntVector, TArray<TWeakObjectPtr<UFGPipeConnectionComponent>>> ConnectionsByCell;
	};

	FPipeEndpointSpatialCache PipeEndpointSpatialCache;

	bool IsBlockedSplitterOutput(UFGFactoryConnectionComponent* output)
	{
		if (!IsValid(output) || !output->IsConnected())
		{
			return true;
		}

		UFGFactoryConnectionComponent* remote = output->GetConnection();
		AFGBuildableConveyorBase* conveyor = IsValid(remote)
			? Cast<AFGBuildableConveyorBase>(remote->GetOwner())
			: nullptr;
		if (!IsValid(conveyor))
		{
			return false;
		}

		// Conveyor chains own their items instead of the individual belt/lift
		// segments. Reading the first segment therefore often reports free space
		// even when the complete branch is backed up. Query the chain itself when
		// available, which is also what the factory simulation uses for insertion.
		const AFGConveyorChainActor* ConveyorChain = conveyor->GetConveyorChainActor();
		const float AvailableInputSpace = IsValid(ConveyorChain)
			? ConveyorChain->GetCachedAvailableSpace_Threadsafe()
			: conveyor->GetCachedAvailableSpace_Threadsafe();
		const bool CannotAcceptItem =
			FMath::IsFinite(AvailableInputSpace) &&
			AvailableInputSpace <= AFGBuildableConveyorBase::ITEM_SPACING + KINDA_SMALL_NUMBER;
		return conveyor->IsStalled() || CannotAcceptItem;
	}

	float GetSmartSplitterBranchShare(
		ACommonInfoSubsystem* commonInfoSubsystem,
		AFGBuildableSplitterSmart* smartSplitter,
		const std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
		UFGFactoryConnectionComponent* currentOutput,
		const TSubclassOf<UFGItemDescriptor>& item)
	{
		if (!IsValid(commonInfoSubsystem) || !IsValid(smartSplitter) || !IsValid(currentOutput) || !item)
		{
			return 0.0f;
		}

		std::map<int32, UFGFactoryConnectionComponent*> outputsByIndex;
		for (const auto& outputEntry : outputComponents)
		{
			const int32 outputIndex =
				UMarcioCommonLibsUtils::getIndexFromName(outputEntry.first->GetName()) - 1;
			if (outputIndex >= 0)
			{
				outputsByIndex[outputIndex] = outputEntry.first;
			}
		}

		TSet<int32> exactOutputs;
		TSet<int32> wildcardOutputs;
		TSet<int32> anyUndefinedOutputs;
		TSet<int32> overflowOutputs;
		for (const FSplitterSortRule& rule : smartSplitter->GetSortRules())
		{
			if (!rule.ItemClass || outputsByIndex.find(rule.OutputIndex) == outputsByIndex.end())
			{
				continue;
			}

			if (rule.ItemClass == item)
			{
				exactOutputs.Add(rule.OutputIndex);
			}
			else if (commonInfoSubsystem->wildCardItemDescriptors.Contains(rule.ItemClass))
			{
				wildcardOutputs.Add(rule.OutputIndex);
			}
			else if (commonInfoSubsystem->anyUndefinedItemDescriptors.Contains(rule.ItemClass))
			{
				anyUndefinedOutputs.Add(rule.OutputIndex);
			}
			else if (commonInfoSubsystem->overflowItemDescriptors.Contains(rule.ItemClass))
			{
				overflowOutputs.Add(rule.OutputIndex);
			}
		}

		// The game excludes wildcard/undefined outputs when an explicit rule exists
		// for the item. Overflow is only selected when every primary destination is
		// unavailable, so a stalled branch no longer consumes a share of the input.
		TSet<int32> primaryOutputs = exactOutputs;
		if (primaryOutputs.IsEmpty())
		{
			primaryOutputs.Append(wildcardOutputs);
			primaryOutputs.Append(anyUndefinedOutputs);
		}

		auto GetActiveOutputs = [&outputsByIndex, currentOutput](const TSet<int32>& candidates)
		{
			TSet<int32> activeOutputs;
			for (const int32 outputIndex : candidates)
			{
				const auto outputIt = outputsByIndex.find(outputIndex);
				if (outputIt != outputsByIndex.end() &&
					(outputIt->second == currentOutput || !IsBlockedSplitterOutput(outputIt->second)))
				{
					activeOutputs.Add(outputIndex);
				}
			}
			return activeOutputs;
		};

		TSet<int32> activeOutputs = GetActiveOutputs(primaryOutputs);
		if (activeOutputs.IsEmpty())
		{
			activeOutputs = GetActiveOutputs(overflowOutputs);
		}
		if (activeOutputs.IsEmpty())
		{
			return 0.0f;
		}

		const int32 currentOutputIndex =
			UMarcioCommonLibsUtils::getIndexFromName(currentOutput->GetName()) - 1;
		return activeOutputs.Contains(currentOutputIndex)
			? 1.0f / static_cast<float>(activeOutputs.Num())
			: 0.0f;
	}

	UFGFactoryConnectionComponent* ResolveLocalOutput(
		const std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
		UFGConnectionComponent* traversalConnector)
	{
		auto* factoryConnector = Cast<UFGFactoryConnectionComponent>(traversalConnector);
		if (!IsValid(factoryConnector))
		{
			return nullptr;
		}

		if (outputComponents.find(factoryConnector) != outputComponents.end())
		{
			return factoryConnector;
		}

		// Modded conveyor chains can leave the traversal on the remote half of
		// the connection. Resolve it back to the splitter output before applying
		// filters or branch shares; otherwise operator[] creates an unrestricted
		// phantom output and a Smart Splitter can report a zero share.
		for (const auto& outputEntry : outputComponents)
		{
			if (outputEntry.first->GetConnection() == factoryConnector)
			{
				return outputEntry.first;
			}
		}

		return nullptr;
	}

	FIntVector GetPipeEndpointCell(const FVector& location)
	{
		return FIntVector(
			FMath::FloorToInt(location.X / PipeEndpointCellSize),
			FMath::FloorToInt(location.Y / PipeEndpointCellSize),
			FMath::FloorToInt(location.Z / PipeEndpointCellSize)
			);
	}

	void RefreshPipeEndpointSpatialCache(UWorld* world)
	{
		if (!IsValid(world))
		{
			return;
		}

		const float now = world->GetTimeSeconds();
		if (PipeEndpointSpatialCache.World.Get() == world &&
			now >= PipeEndpointSpatialCache.RebuiltAt &&
			now - PipeEndpointSpatialCache.RebuiltAt < 2.0f)
		{
			return;
		}

		AFGBuildableSubsystem* buildableSubsystem = AFGBuildableSubsystem::Get(world);
		if (!IsValid(buildableSubsystem))
		{
			return;
		}

		PipeEndpointSpatialCache.World = world;
		PipeEndpointSpatialCache.RebuiltAt = now;
		PipeEndpointSpatialCache.ConnectionsByCell.Empty();

		for (AFGBuildable* buildable : buildableSubsystem->GetAllBuildablesRef())
		{
			if (!IsValid(buildable))
			{
				continue;
			}

			TInlineComponentArray<UFGPipeConnectionComponent*> pipeConnections(buildable);
			for (UFGPipeConnectionComponent* pipeConnection : pipeConnections)
			{
				if (!IsValid(pipeConnection))
				{
					continue;
				}

				const FVector location = pipeConnection->GetConnectorLocation(false);
				PipeEndpointSpatialCache.ConnectionsByCell.FindOrAdd(GetPipeEndpointCell(location)).Add(pipeConnection);
			}
		}
	}

	UFGPipeConnectionComponent* FindSpatiallySnappedPipeConnection(UFGPipeConnectionComponent* component)
	{
		if (!IsValid(component) || !IsValid(component->GetWorld()))
		{
			return nullptr;
		}

		RefreshPipeEndpointSpatialCache(component->GetWorld());

		const FVector location = component->GetConnectorLocation(false);
		const FVector normal = component->GetConnectorNormal().GetSafeNormal();
		const FIntVector originCell = GetPipeEndpointCell(location);
		UFGPipeConnectionComponent* closestConnection = nullptr;
		float closestDistanceSquared = FMath::Square(PipeEndpointSearchTolerance);

		for (int32 x = -1; x <= 1; ++x)
		{
			for (int32 y = -1; y <= 1; ++y)
			{
				for (int32 z = -1; z <= 1; ++z)
				{
					const FIntVector cell = originCell + FIntVector(x, y, z);
					const TArray<TWeakObjectPtr<UFGPipeConnectionComponent>>* candidates =
						PipeEndpointSpatialCache.ConnectionsByCell.Find(cell);
					if (candidates == nullptr)
					{
						continue;
					}

					for (const TWeakObjectPtr<UFGPipeConnectionComponent>& candidatePtr : *candidates)
					{
						UFGPipeConnectionComponent* candidate = candidatePtr.Get();
						if (!IsValid(candidate) || candidate == component ||
							candidate->GetOwner() == component->GetOwner())
						{
							continue;
						}

						const float distanceSquared = FVector::DistSquared(
							location,
							candidate->GetConnectorLocation(false)
							);
						const float facing = FVector::DotProduct(
							normal,
							candidate->GetConnectorNormal().GetSafeNormal()
							);

						if (distanceSquared <= closestDistanceSquared && facing <= -0.9f)
						{
							closestDistanceSquared = distanceSquared;
							closestConnection = candidate;
						}
					}
				}
			}
		}

		return closestConnection;
	}
}

/**
 * Inline pipe attachments (notably pumps/valves and rebuilt pipe sections) can
 * occasionally leave two compatible connection components geometrically snapped
 * together while the replicated direct connection pointer is null.  The fluid
 * simulation can still expose the neighbouring pipe network, but a graph walk
 * based only on IsConnected()/GetConnection() stops at that invisible seam.
 *
 * Only recover a compatible component at the exact connector location (5 cm
 * tolerance).  This deliberately does not bridge visibly separated/open pipes.
 */
UFGPipeConnectionComponent* resolvePipeConnection(UFGPipeConnectionComponent* component)
{
	if (!IsValid(component))
	{
		return nullptr;
	}

	if (UFGPipeConnectionComponent* directConnection = component->GetPipeConnection(); IsValid(directConnection))
	{
		return directConnection;
	}

	// FindCompatibleOverlappingConnection can return the component passed as the
	// search origin.  Exclude it explicitly; otherwise a visually seamless pair
	// of pipe ends is never considered after loading a save where the replicated
	// direct pointer was lost.
	TSet<UFGPipeConnectionComponentBase*> ignoredConnections;
	ignoredConnections.Add(component);

	UFGPipeConnectionComponent* overlappingConnection = nullptr;
	for (int32 attempt = 0; attempt < 8 && !IsValid(overlappingConnection); ++attempt)
	{
		auto candidate = Cast<UFGPipeConnectionComponent>(
			UFGPipeConnectionComponentBase::FindCompatibleOverlappingConnection(
				component,
				component->GetConnectorLocation(false),
				nullptr,
				PipeEndpointSearchTolerance,
				ignoredConnections
				)
			);

		if (!IsValid(candidate))
		{
			break;
		}

		ignoredConnections.Add(candidate);
		const float facing = FVector::DotProduct(
			component->GetConnectorNormal().GetSafeNormal(),
			candidate->GetConnectorNormal().GetSafeNormal()
			);
		if (candidate->GetOwner() != component->GetOwner() && facing <= -0.9f)
		{
			overlappingConnection = candidate;
		}
	}

	// Some old saves contain coincident ends with stale/different network IDs.
	// Compatibility rejects those even though they are only millimetres apart.
	// The raw overlap fallback remains deliberately strict: another owner,
	// opposite-facing connector and at most 5 cm from the current endpoint.
	for (int32 attempt = 0; attempt < 8 && !IsValid(overlappingConnection); ++attempt)
	{
		auto candidate = Cast<UFGPipeConnectionComponent>(
			UFGPipeConnectionComponentBase::FindOverlappingConnection(
				component,
				component->GetConnectorLocation(false),
				nullptr,
				PipeEndpointSearchTolerance,
				ignoredConnections
				)
			);

		if (!IsValid(candidate))
		{
			break;
		}

		ignoredConnections.Add(candidate);
		const float facing = FVector::DotProduct(
			component->GetConnectorNormal().GetSafeNormal(),
			candidate->GetConnectorNormal().GetSafeNormal()
			);
		if (candidate->GetOwner() != component->GetOwner() && facing <= -0.9f &&
			FVector::DistSquared(component->GetConnectorLocation(false), candidate->GetConnectorLocation(false)) <= FMath::Square(PipeEndpointSearchTolerance))
		{
			overlappingConnection = candidate;
		}
	}

	// FindOverlappingConnection only sees components registered in its local
	// overlap query.  On long, loaded networks some old pipe ends are absent from
	// that query even though their transforms are exactly snapped.  Search a
	// world-wide spatial index of every buildable pipe endpoint as the final,
	// strictly bounded fallback.
	if (!IsValid(overlappingConnection))
	{
		overlappingConnection = FindSpatiallySnappedPipeConnection(component);
	}

	if (IsValid(overlappingConnection))
	{
		EC_LOG_Display_Condition(
			TEXT("Recovered overlapping pipe link: "),
			*component->GetOwner()->GetName(), TEXT("."), *component->GetName(),
			TEXT(" -> "), *overlappingConnection->GetOwner()->GetName(), TEXT("."), *overlappingConnection->GetName()
			);

		return overlappingConnection;
	}

	const int32 networkId = component->GetPipeNetworkID();
	const FVector connectorLocation = component->GetConnectorLocation(false);
	EC_LOG_Display_Condition(
		TEXT("Unresolved direct pipe endpoint: "),
		*component->GetOwner()->GetName(), TEXT("."), *component->GetName(),
		TEXT(" network "), networkId, TEXT(" at "), *connectorLocation.ToString()
		);

	return nullptr;
}

// Teleport endpoints are a hard graph boundary: only a connection registered by
// the fluid simulation is allowed to enter/leave the virtual frequency. Using
// the geometric recovery here can keep a dismantled pipe visible to the checker
// for several refreshes after the game has already disconnected it.
UFGPipeConnectionComponent* resolveDirectPipeConnection(UFGPipeConnectionComponent* component)
{
	if (!IsValid(component) || !component->IsConnected())
	{
		return nullptr;
	}

	UFGPipeConnectionComponent* directConnection = component->GetPipeConnection();
	return IsValid(directConnection) ? directConnection : nullptr;
}

inline void applyDiscounts(const FString& indent, const MAP_ITEM_FLOAT& itemsToDiscount, MAP_ITEM_FLOAT& itemAmountMap, EResourceForm form)
{
	for (const auto& entry : itemsToDiscount)
	{
		if (itemAmountMap.find(entry.first) == itemAmountMap.end())
		{
			// The given item is not being used
			continue;
		}

		EC_LOG_Display_Condition(
			*indent,
			TEXT("Discounting "),
			entry.second,
			form == EResourceForm::RF_LIQUID || form == EResourceForm::RF_GAS ? TEXT(" m³/minute") : TEXT(" items/minute")
			);

		itemAmountMap[entry.first] -= entry.second;
	}
}

void AEfficiencyCheckerLogic2::collectInput(ACommonInfoSubsystem* commonInfoSubsystem, CollectSettings& collectSettings)
{
	if (!commonInfoSubsystem)
	{
		return;
	}

	MAP_ITEM_FLOAT itemsToDiscount;

	// auto applyDiscounts = [&itemsToDiscount, &collectSettings]()
	// {
	// 	for (const auto& entry : itemsToDiscount)
	// 	{
	// 		if (collectSettings.GetInjectedInput().find(entry.first) == collectSettings.GetInjectedInput().end())
	// 		{
	// 			// Given item is not being injected
	// 			continue;
	// 		}
	//
	// 		EC_LOG_Display_Condition(
	// 			*collectSettings.GetIndent(),
	// 			TEXT("Discounting "),
	// 			entry.second,
	// 			collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS
	// 			? TEXT(" m³/minute")
	// 			: TEXT(" items/minute")
	// 			);
	//
	// 		collectSettings.GetInjectedInput()[entry.first] -= entry.second;
	// 	}
	// };

	for (;;)
	{
		if (!collectSettings.GetConnector())
		{
			return;
		}

		auto owner = collectSettings.GetConnector()->GetOwner();

		if (!owner || collectSettings.GetSeenActors().find(owner) != collectSettings.GetSeenActors().end())
		{
			return;
		}

		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout!"));

			collectSettings.SetOverflow(true);
			return;
		}

		const auto fullClassName = GetPathNameSafe(owner->GetClass());

		if (collectSettings.GetLevel() > MaximumTraversalDepth)
		{
			EC_LOG_Error_Condition(
				FUNCTIONSTR TEXT(": level is too deep: "),
				collectSettings.GetLevel(),
				TEXT("; "),
				*owner->GetName(),
				TEXT(" / "),
				*fullClassName
				);

			collectSettings.SetOverflow(true);

			return;
		}

		EC_LOG_Display_Condition(
			/**getTimeStamp(),*/
			*collectSettings.GetIndent(),
			TEXT("collectInput at level "),
			collectSettings.GetLevel(),
			TEXT(": "),
			*owner->GetName(),
			TEXT(" / "),
			*fullClassName,
			TEXT(" (connection "),
			*collectSettings.GetConnector()->GetName(),
			TEXT(")")
			);

		collectSettings.GetSeenActors()[owner];

		{
			const auto manufacturer = Cast<AFGBuildableManufacturer>(owner);

			if (manufacturer)
			{
				handleManufacturer(
					commonInfoSubsystem,
					manufacturer,
					collectSettings,
					true
					);

				return;
			}
		}

		{
			const auto extractor = Cast<AFGBuildableResourceExtractor>(owner);
			if (extractor)
			{
				handleExtractor(
					commonInfoSubsystem,
					extractor,
					collectSettings
					);

				return;
			}
		}

		if (collectSettings.GetResourceForm() == EResourceForm::RF_SOLID)
		{
			if (const auto conveyor = Cast<AFGBuildableConveyorBase>(owner))
			{
				// The initial limit for a belt is its own speed
				collectSettings.GetConnected().Add(conveyor);

				collectSettings.SetConnector(conveyor->GetConnection0()->GetConnection());

				collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), AEfficiencyCheckerLogic::getConveyorThroughput(conveyor)));

				EC_LOG_Display_Condition(*collectSettings.GetIndent(), *conveyor->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" items/minute"));

				continue;
			}

			if (commonInfoSubsystem->IsCounterLimiter(owner))
			{
				auto buildable = Cast<AFGBuildable>(owner);

				addAllItemsToActor(collectSettings, buildable);

				collectSettings.GetConnected().Add(buildable);

				std::map<UFGFactoryConnectionComponent*, FComponentFilter> inputComponents, outputComponents;

				getFactoryConnectionComponents(buildable, inputComponents, outputComponents);

				if (inputComponents.empty())
				{
					// Nowhere to go
					return;
				}

				collectSettings.SetConnector(inputComponents.begin()->first->GetConnection());

				auto limitRate = FReflectionHelper::GetPropertyValue<FFloatProperty>(buildable, TEXT("mPerMinuteLimitRate"));

				if (limitRate >= 0)
				{
					collectSettings.SetLimitedThroughput(
						FMath::Min(
							collectSettings.GetLimitedThroughput(),
							limitRate
							)
						);
				}

				EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" items/minute"));

				continue;
			}

			AFGBuildable* buildable = nullptr;

			std::map<UFGFactoryConnectionComponent*, FComponentFilter> inputComponents, outputComponents;
			const bool isItemTeleportReceiver = commonInfoSubsystem->IsItemTeleportReceiver(owner);

			if (!buildable && commonInfoSubsystem->IsUndergroundSplitter(owner))
			{
				if (auto undergroundBelt = Cast<AFGBuildableStorage>(owner))
				{
					buildable = undergroundBelt;

					handleUndergroundBeltsComponents(commonInfoSubsystem, undergroundBelt, collectSettings, inputComponents, outputComponents);
				}
			}

			// A receiver has no physical link to its emitters. Rebuild its logical
			// inputs from every emitter using the same TeleportItem frequency.
			if (!buildable && isItemTeleportReceiver)
			{
				if (auto itemTeleportReceiver = Cast<AFGBuildableFactory>(owner))
				{
					buildable = itemTeleportReceiver;
					handleItemTeleport(commonInfoSubsystem, itemTeleportReceiver, collectSettings, inputComponents, outputComponents, true);
				}
			}

			if (!AEfficiencyCheckerConfiguration::configuration.ignoreStorageTeleporter &&
				!buildable && commonInfoSubsystem->IsStorageTeleporter(owner))
			{
				if (auto storageTeleporter = Cast<AFGBuildableFactory>(owner))
				{
					buildable = storageTeleporter;

					handleStorageTeleporter(commonInfoSubsystem, storageTeleporter, collectSettings, inputComponents, outputComponents, true);
				}
			}

			if (!buildable && commonInfoSubsystem->IsModularLoadBalancer(owner))
			{
				if (auto modularLoadBalancer = FReflectionHelper::GetObjectPropertyValue<AFGBuildableFactory>(owner, TEXT("GroupLeader")))
				{
					buildable = modularLoadBalancer;

					handleModularLoadBalancerComponents(modularLoadBalancer, collectSettings, inputComponents, outputComponents, true);
				}
			}

			if (!buildable)
			{
				if (auto splitterSmart = Cast<AFGBuildableSplitterSmart>(owner))
				{
					buildable = splitterSmart;

					handleSmartSplitterComponents(commonInfoSubsystem, splitterSmart, collectSettings, inputComponents, outputComponents, true);
				}
			}

			if (!buildable)
			{
				buildable = Cast<AFGBuildableConveyorAttachment>(owner);
				if (buildable)
				{
					getFactoryConnectionComponents(buildable, inputComponents, outputComponents);
				}
			}

			if (!buildable)
			{
				if (auto storageContainer = Cast<AFGBuildableStorage>(owner))
				{
					buildable = storageContainer;

					handleContainerComponents(
						commonInfoSubsystem,
						storageContainer,
						storageContainer->GetStorageInventory(),
						collectSettings,
						inputComponents,
						outputComponents,
						true
						);
				}
			}

			if (!buildable)
			{
				if (auto cargoPlatform = Cast<AFGBuildableTrainPlatformCargo>(owner))
				{
					buildable = cargoPlatform;

					handleTrainPlatformCargoBelt(commonInfoSubsystem, cargoPlatform, collectSettings, inputComponents, outputComponents, true);
				}
			}

			if (!buildable)
			{
				if (auto dockingStation = Cast<AFGBuildableDockingStation>(owner))
				{
					buildable = dockingStation;

					handleContainerComponents(
						commonInfoSubsystem,
						dockingStation,
						dockingStation->GetInventory(),
						collectSettings,
						inputComponents,
						outputComponents,
						true,
						[](class UFGFactoryConnectionComponent* component)
						{
							return !component->GetName().Equals(TEXT("Input0"), ESearchCase::IgnoreCase);
						}
						);
				}
			}

			if (!buildable)
			{
				if (auto droneStation = Cast<AFGBuildableDroneStation>(owner))
				{
					buildable = droneStation;

					handleDroneStation(
						commonInfoSubsystem,
						droneStation,
						collectSettings,
						inputComponents,
						outputComponents,
						true
						);
				}
			}

			if (buildable)
			{
				UFGFactoryConnectionComponent* LocalOutput = ResolveLocalOutput(
					outputComponents, collectSettings.GetConnector());

				// Update filter
				if (LocalOutput)
				{
					collectSettings.SetCurrentFilter(
						FComponentFilter::combineFilters(
							collectSettings.GetCurrentFilter(),
							outputComponents.at(LocalOutput)
							)
						);
				}

				if (!isItemTeleportReceiver && inputComponents.size() == 1 && outputComponents.size() == 1)
				{
					collectSettings.GetConnected().Add(buildable);

					collectSettings.SetConnector(inputComponents.begin()->first->GetConnection());

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" skipped"));

					collectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), inputComponents.begin()->second));

					// Check if anything can still POSSIBLY flow through
					if (collectSettings.GetCurrentFilter().allowedFiltered && collectSettings.GetCurrentFilter().allowedItems.IsEmpty())
					{
						// Is filtered and has no "pass-through" item. Stop crawling
						return;
					}

					continue;
				}

				if (inputComponents.size() == 0)
				{
					// Nothing is being inputed. Bail
					EC_LOG_Error_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" has no input"));
				}
				else
				{
					struct FInputBranchResult
					{
						MAP_ITEM_FLOAT InjectedInput;
						MAP_ACTOR_ITEM_FLOAT ProducerRates;
						float Capacity = 0.0f;
						TSet<AActor*> Actors;
						FVector SinkLocation = FVector::ZeroVector;
					};

					TArray<FInputBranchResult> inputBranches;
					const MAP_ACTOR_ITEM branchBaseSeenActors = collectSettings.GetSeenActors();
					// Analyse every fan-in independently. Sharing SeenActors while walking
					// merger inputs makes a reconverged second branch stop at the shared
					// actor but retain its initial belt limit, which double-counts capacity.
					const bool analyseIndependentBranches =
						isItemTeleportReceiver || inputComponents.size() > 1;
					bool firstConnection = true;
					float limitedThroughput = 0.0f;

					for (const auto& connectionEntry : inputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						auto connection = connectionEntry.first;

						if (connection == collectSettings.GetConnector())
						{
							continue;
						}

						if (!connection->IsConnected())
						{
							continue;
						}

						// if (dockingStation && connection->GetName().Equals(TEXT("Input0"), ESearchCase::IgnoreCase))
						// {
						// 	continue;
						// }

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(connection->GetConnection(), true);
						// A remote emitter is not limited by the belt after the receiver. Its
						// complete physical input network (belts, lifts, mergers, splitters,
						// storages and filters) establishes the branch capacity.
						tempCollectSettings.SetLimitedThroughput(
							isItemTeleportReceiver ? TNumericLimits<float>::Max() : collectSettings.GetLimitedThroughput(),
							true
							);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), connectionEntry.second), true);

						if (analyseIndependentBranches)
						{
							// Branches are grouped again below when their upstream actor sets
							// overlap. This covers physical mergers as well as TeleportItem fan-in.
							tempCollectSettings.SetInjectedInput(MAP_ITEM_FLOAT(), true);
							tempCollectSettings.SetProducerRates(MAP_ACTOR_ITEM_FLOAT(), true);
							tempCollectSettings.SetSeenActors(branchBaseSeenActors, true);
						}

						collectInput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (analyseIndependentBranches)
						{
							FInputBranchResult& branch = inputBranches.AddDefaulted_GetRef();
							branch.InjectedInput = tempCollectSettings.GetInjectedInput();
							branch.ProducerRates = tempCollectSettings.GetProducerRates();
							branch.Capacity = tempCollectSettings.GetLimitedThroughput();
							if (!FMath::IsFinite(branch.Capacity) || branch.Capacity >= TNumericLimits<float>::Max() / 2.0f)
							{
								branch.Capacity = FMath::Max(0.0f, tempCollectSettings.GetInjectedInputTotal());
							}
							else
							{
								branch.Capacity = FMath::Max(0.0f, branch.Capacity);
							}
							branch.SinkLocation = connection->GetOwner()->GetActorLocation();

							for (const auto& seenEntry : tempCollectSettings.GetSeenActors())
							{
								if (branchBaseSeenActors.find(seenEntry.first) == branchBaseSeenActors.end())
								{
									branch.Actors.Add(seenEntry.first);
								}
							}
						}
						else if (firstConnection)
						{
							limitedThroughput = tempCollectSettings.GetLimitedThroughput();
							firstConnection = false;
						}
						else
						{
							limitedThroughput += tempCollectSettings.GetLimitedThroughput();
						}
					}

					if (analyseIndependentBranches)
					{
						// Union branches that visited at least one common physical actor. A
						// disjoint emitter remains its own cluster and is simply added.
						TArray<int32> parents;
						TMap<AActor*, int32> firstBranchByActor;
						for (int32 branchIndex = 0; branchIndex < inputBranches.Num(); ++branchIndex)
						{
							parents.Add(branchIndex);
						}

						const auto findRoot = [&parents](int32 index)
						{
							int32 root = index;
							while (parents[root] != root)
							{
								root = parents[root];
							}
							while (parents[index] != index)
							{
								const int32 next = parents[index];
								parents[index] = root;
								index = next;
							}
							return root;
						};

						for (int32 branchIndex = 0; branchIndex < inputBranches.Num(); ++branchIndex)
						{
							for (AActor* actor : inputBranches[branchIndex].Actors)
							{
								if (int32* otherBranch = firstBranchByActor.Find(actor))
								{
									const int32 rootA = findRoot(branchIndex);
									const int32 rootB = findRoot(*otherBranch);
									if (rootA != rootB)
									{
										parents[rootA] = rootB;
									}
								}
								else
								{
									firstBranchByActor.Add(actor, branchIndex);
								}
							}
						}

						struct FInputBranchCluster
						{
							MAP_ITEM_FLOAT Sources;
							MAP_ACTOR_ITEM_FLOAT ProducerNominalRates;
							MAP_ACTOR_ITEM_FLOAT ProducerContributions;
							float DownstreamCapacity = 0.0f;
							TSet<AActor*> CommonActors;
							TSet<AActor*> AllActors;
							FVector SinkLocationSum = FVector::ZeroVector;
							int32 BranchCount = 0;
						};

						TMap<int32, FInputBranchCluster> clusters;
						for (int32 branchIndex = 0; branchIndex < inputBranches.Num(); ++branchIndex)
						{
							FInputBranchResult& branch = inputBranches[branchIndex];
							FInputBranchCluster& cluster = clusters.FindOrAdd(findRoot(branchIndex));
							if (cluster.BranchCount == 0)
							{
								cluster.CommonActors = branch.Actors;
							}
							else
							{
								cluster.CommonActors = cluster.CommonActors.Intersect(branch.Actors);
							}
							cluster.AllActors.Append(branch.Actors);
							cluster.DownstreamCapacity += branch.Capacity;
							cluster.SinkLocationSum += branch.SinkLocation;
							cluster.BranchCount++;

							for (const auto& injectedEntry : branch.InjectedInput)
							{
								float& sourceAmount = cluster.Sources[injectedEntry.first];
								sourceAmount = FMath::Max(sourceAmount, FMath::Max(0.0f, injectedEntry.second));
							}

							// Preserve producer identity while converting this branch's final
							// item total into per-producer contributions. Contributions from
							// multiple paths are added later and capped at the producer's
							// nominal rate, so two halves recombine to 100% while a primary and
							// an overflow path can never count the same machine twice.
							MAP_ITEM_FLOAT branchNominalTotals;
							for (const auto& producerEntry : branch.ProducerRates)
							{
								for (const auto& itemEntry : producerEntry.second)
								{
									const float nominalRate = FMath::Max(0.0f, itemEntry.second);
									branchNominalTotals[itemEntry.first] += nominalRate;
									float& clusterNominal = cluster.ProducerNominalRates[producerEntry.first][itemEntry.first];
									clusterNominal = FMath::Max(clusterNominal, nominalRate);
								}
							}
							for (const auto& producerEntry : branch.ProducerRates)
							{
								for (const auto& itemEntry : producerEntry.second)
								{
									const float nominalTotal = branchNominalTotals[itemEntry.first];
									const auto injectedIt = branch.InjectedInput.find(itemEntry.first);
									const float branchItemRate = injectedIt != branch.InjectedInput.end()
										? FMath::Max(0.0f, injectedIt->second) : 0.0f;
									const float branchShare = nominalTotal > UE_KINDA_SMALL_NUMBER
										? FMath::Clamp(branchItemRate / nominalTotal, 0.0f, 1.0f) : 0.0f;
									cluster.ProducerContributions[producerEntry.first][itemEntry.first] +=
										FMath::Max(0.0f, itemEntry.second) * branchShare;
								}
							}
						}

						limitedThroughput = 0.0f;
						for (auto& clusterEntry : clusters)
						{
							FInputBranchCluster& cluster = clusterEntry.Value;
							if (!cluster.ProducerNominalRates.empty())
							{
								cluster.Sources.clear();
								for (const auto& producerEntry : cluster.ProducerNominalRates)
								{
									for (const auto& itemEntry : producerEntry.second)
									{
										const float nominalRate = FMath::Max(0.0f, itemEntry.second);
										const auto contributionProducerIt = cluster.ProducerContributions.find(producerEntry.first);
										float contribution = 0.0f;
										if (contributionProducerIt != cluster.ProducerContributions.end())
										{
											const auto contributionItemIt = contributionProducerIt->second.find(itemEntry.first);
											if (contributionItemIt != contributionProducerIt->second.end())
											{
												contribution = contributionItemIt->second;
											}
										}
										cluster.Sources[itemEntry.first] += FMath::Min(nominalRate, FMath::Max(0.0f, contribution));
										float& parentNominal = collectSettings.GetProducerRates()[producerEntry.first][itemEntry.first];
										parentNominal = FMath::Max(parentNominal, nominalRate);
									}
								}
							}
							float clusterCapacity = cluster.DownstreamCapacity;

							// Select the closest common splitter-like actor and crawl once from
							// its upstream side. This gives the real shared upstream bottleneck
							// (including mergers and parallel belts) without duplicating it for
							// every emitter branch.
							AFGBuildable* commonDivergence = nullptr;
							UFGFactoryConnectionComponent* divergenceInput = nullptr;
							float closestDistanceSquared = TNumericLimits<float>::Max();
							const FVector averageSinkLocation = cluster.BranchCount > 0
								? cluster.SinkLocationSum / static_cast<float>(cluster.BranchCount)
								: FVector::ZeroVector;

							for (AActor* actor : cluster.CommonActors)
							{
								auto candidate = Cast<AFGBuildable>(actor);
								if (!IsValid(candidate))
								{
									continue;
								}

								std::map<UFGFactoryConnectionComponent*, FComponentFilter> candidateInputs, candidateOutputs;
								getFactoryConnectionComponents(candidate, candidateInputs, candidateOutputs);
								const bool IsDistributionNode =
									Cast<AFGBuildableConveyorAttachment>(candidate) != nullptr ||
									Cast<AFGBuildableStorage>(candidate) != nullptr ||
									commonInfoSubsystem->IsModularLoadBalancer(candidate);
								if (!IsDistributionNode || candidateInputs.empty() || candidateOutputs.size() < 2)
								{
									continue;
								}

								const float distanceSquared = FVector::DistSquared(candidate->GetActorLocation(), averageSinkLocation);
								if (distanceSquared < closestDistanceSquared)
								{
									for (const auto& inputEntry : candidateInputs)
									{
										if (inputEntry.first->IsConnected())
										{
											commonDivergence = candidate;
											divergenceInput = inputEntry.first;
											closestDistanceSquared = distanceSquared;
											break;
										}
									}
								}
							}

							if (commonDivergence && divergenceInput && cluster.BranchCount > 1)
							{
								CollectSettings upstreamCollectSettings(collectSettings);
								// Start on the remote side of the divergence input. Entering through
								// one of its outputs would apply that output's splitter share again,
								// undercounting a reconverged network (for example 780 -> 2x480 ->
								// merger) as a single 390 branch.
								upstreamCollectSettings.SetConnector(divergenceInput->GetConnection(), true);
								upstreamCollectSettings.SetInjectedInput(MAP_ITEM_FLOAT(), true);
								upstreamCollectSettings.SetSeenActors(branchBaseSeenActors, true);
								upstreamCollectSettings.SetLimitedThroughput(TNumericLimits<float>::Max(), true);
								upstreamCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
								upstreamCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
								collectInput(commonInfoSubsystem, upstreamCollectSettings);

								const float upstreamCapacity = upstreamCollectSettings.GetLimitedThroughput();
								if (FMath::IsFinite(upstreamCapacity) && upstreamCapacity < TNumericLimits<float>::Max() / 2.0f)
								{
									clusterCapacity = FMath::Min(clusterCapacity, FMath::Max(0.0f, upstreamCapacity));
								}
								if (cluster.ProducerNominalRates.empty() && !upstreamCollectSettings.GetInjectedInput().empty())
								{
									// Both downstream branches see the same producers after a split.
									// Use the single upstream crawl so those producers are neither
									// duplicated nor reduced by a per-output allocation twice.
									cluster.Sources = upstreamCollectSettings.GetInjectedInput();
								}
								for (const auto& seenEntry : upstreamCollectSettings.GetSeenActors())
								{
									if (branchBaseSeenActors.find(seenEntry.first) == branchBaseSeenActors.end())
									{
										cluster.AllActors.Add(seenEntry.first);
									}
								}
							}

							for (const auto& sourceEntry : cluster.Sources)
							{
								// Injected input is producer rate; throughput is reported separately.
								// Clamping the former to the latter made both panel fields identical
								// whenever a belt was the bottleneck.
								collectSettings.GetInjectedInput()[sourceEntry.first] += FMath::Max(0.0f, sourceEntry.second);
							}

							limitedThroughput += clusterCapacity;
							for (AActor* actor : cluster.AllActors)
							{
								collectSettings.GetSeenActors()[actor];
							}
						}
					}

					collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), limitedThroughput));

					// A standard splitter distributes items round-robin over the outputs
					// that can currently accept them. The generic checker logic below
					// subtracts the complete demand of every sibling branch, which can
					// incorrectly reduce the teleporter branch to zero (30 -> 15/15 was
					// reported as 0). Model the splitter directly instead. A conveyor
					// whose input cannot accept another item is excluded, matching the
					// splitter's skip-blocked-output behaviour even for chained belts.
					const bool IsStandardSplitter =
						Cast<AFGBuildableAttachmentSplitter>(buildable) != nullptr &&
						Cast<AFGBuildableSplitterSmart>(buildable) == nullptr;
					AFGBuildableSplitterSmart* SmartSplitter =
						Cast<AFGBuildableSplitterSmart>(buildable);
					if (IsStandardSplitter || IsValid(SmartSplitter))
					{
						auto* CurrentOutput = LocalOutput;
						if (IsStandardSplitter)
						{
							int32 ActiveOutputCount = 0;
							bool CurrentOutputIsActive = false;
							for (const auto& OutputEntry : outputComponents)
							{
								// The belt leading to the endpoint can legitimately look full or
								// stalled between two teleport absorption cycles. It is the branch
								// currently being measured, so never discard it from the splitter
								// allocation. Stall/fullness is only used to remove sibling outputs.
								if (OutputEntry.first != CurrentOutput &&
									IsBlockedSplitterOutput(OutputEntry.first))
								{
									continue;
								}
								++ActiveOutputCount;
								CurrentOutputIsActive |= OutputEntry.first == CurrentOutput;
							}

							if (!CurrentOutputIsActive || ActiveOutputCount <= 0)
							{
								for (auto& InjectedEntry : collectSettings.GetInjectedInput())
								{
									InjectedEntry.second = 0.0f;
								}
								collectSettings.SetLimitedThroughput(0.0f);
							}
							else if (ActiveOutputCount > 1)
							{
								const float BranchShare = 1.0f / static_cast<float>(ActiveOutputCount);
								for (auto& InjectedEntry : collectSettings.GetInjectedInput())
								{
									InjectedEntry.second *= BranchShare;
								}
								collectSettings.SetLimitedThroughput(
									collectSettings.GetLimitedThroughput() * BranchShare);
							}
						}
						else
						{
							float MaximumBranchShare = 0.0f;
							for (auto& InjectedEntry : collectSettings.GetInjectedInput())
							{
								const float BranchShare = GetSmartSplitterBranchShare(
									commonInfoSubsystem,
									SmartSplitter,
									outputComponents,
									CurrentOutput,
									InjectedEntry.first);
								InjectedEntry.second *= BranchShare;
								MaximumBranchShare = FMath::Max(MaximumBranchShare, BranchShare);
							}
							collectSettings.SetLimitedThroughput(
								collectSettings.GetLimitedThroughput() * MaximumBranchShare);
						}

						collectSettings.GetConnected().Add(buildable);
						return;
					}

					for (const auto& connectionEntry : outputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						auto connection = connectionEntry.first;

						if (connection == collectSettings.GetConnector())
						{
							continue;
						}

						if (!connection->IsConnected())
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(connection->GetConnection(), true);
						tempCollectSettings.SetLimitedThroughput(0, true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), connectionEntry.second), true);
						tempCollectSettings.SetInjectedInput(collectSettings.GetInjectedInput());
						tempCollectSettings.SetRequiredOutputPtr(nullptr);
						tempCollectSettings.SetSeenActors(collectSettings.GetSeenActors(), true);
						// tempCollectSettings.SetInjectedItems(tempCollectSettings.GetCurrentFilter().allowedItems, true);

						collectOutput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (tempCollectSettings.GetRequiredOutputTotal() > 0)
						{
							EC_LOG_Display_Condition(*tempCollectSettings.GetIndent(), TEXT("Discounting "), tempCollectSettings.GetRequiredOutputTotal(), TEXT(" items/minute"));

							for (const auto& entry : tempCollectSettings.GetRequiredOutput())
							{
								if (!collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, entry.first))
								{
									continue;
								}

								itemsToDiscount[entry.first] += entry.second;
							}
						}
					}

					applyDiscounts(collectSettings.GetIndent(), itemsToDiscount, collectSettings.GetInjectedInput(), collectSettings.GetResourceForm());
				}

				collectSettings.GetConnected().Add(buildable);

				return;
			}
		}

		if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
		{
			TSet<class UFGPipeConnectionComponent*> anyDirectionComponents, inputComponents, outputComponents;

			auto pipeline = Cast<AFGBuildablePipeline>(owner);
			auto pipeConnection = Cast<UFGPipeConnectionComponent>(collectSettings.GetConnector());

			// Pumps (and valves derived from the pump class) are directional for the
			// fluid simulation, but they are always a two-port pass-through for graph
			// discovery. Cross the opposite port explicitly so an upstream scan never
			// stops because a Blueprint changed a port's Producer/Consumer metadata.
			if (auto pipePump = Cast<AFGBuildablePipelinePump>(owner))
			{
				UFGPipeConnectionComponent* oppositeConnection = nullptr;
				for (UFGPipeConnectionComponent* connection : pipePump->GetPipeConnections())
				{
					if (IsValid(connection) && IsValid(resolvePipeConnection(connection)) && connection != pipeConnection)
					{
						oppositeConnection = connection;
						break;
					}
				}

				if (oppositeConnection)
				{
					const float pumpThroughput = pipePump->GetFlowLimit() * 60.0f;
					if (FMath::IsFinite(pumpThroughput) && pumpThroughput >= 0.0f)
					{
						collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), pumpThroughput));
					}

					collectSettings.GetConnected().Add(pipePump);
					collectSettings.SetConnector(resolvePipeConnection(oppositeConnection));
					continue;
				}
			}

			AFGBuildable* buildable = nullptr;

			{
				if (auto fluidIntegrant = Cast<IFGFluidIntegrantInterface>(owner))
				{
					buildable = Cast<AFGBuildable>(fluidIntegrant);

					if (commonInfoSubsystem->IsFluidTeleportReceiver(owner))
					{
						handleFluidTeleport(
							commonInfoSubsystem,
							Cast<AFGBuildableFactory>(owner),
							collectSettings,
							anyDirectionComponents,
							inputComponents,
							outputComponents,
							true
							);
					}
					else
					{
						handleFluidIntegrant(
							fluidIntegrant,
							collectSettings,
							anyDirectionComponents,
							inputComponents,
							outputComponents
							);
					}
				}
			}

			if (!buildable)
			{
				if (auto cargoPlatform = Cast<AFGBuildableTrainPlatformCargo>(owner))
				{
					buildable = cargoPlatform;

					handleTrainPlatformCargoPipe(
						cargoPlatform,
						collectSettings,
						inputComponents,
						outputComponents,
						true
						);
				}
			}

			if (buildable)
			{
				auto allConnections = anyDirectionComponents.Union(inputComponents).Union(outputComponents);
				auto firstAnyDirection = getFirstItem(allConnections);

				if (allConnections.IsEmpty())
				{
					// No more connections. Bail
					EC_LOG_Error_Condition(*collectSettings.GetIndent(), *owner->GetName(), TEXT(" has no other connection"));
				}
				else if (allConnections.Num() == 1 &&
					(!anyDirectionComponents.IsEmpty() ||
						(pipeConnection->GetPipeConnectionType() == EPipeConnectionType::PCT_PRODUCER &&
							firstAnyDirection->GetPipeConnectionType() == EPipeConnectionType::PCT_CONSUMER))
					)
				{
					// Just pass-through
					collectSettings.GetConnected().Add(buildable);

					collectSettings.SetConnector(resolvePipeConnection(firstAnyDirection));

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" skipped"));

					continue;
				}
				else
				{
					bool firstConnection = true;
					float limitedThroughput = 0;

					auto firstActor = collectSettings.GetSeenActors().size() == 1;

					for (auto connection : anyDirectionComponents.Union(inputComponents))
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						if (connection == pipeConnection && !firstActor)
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(resolvePipeConnection(connection), true);
						tempCollectSettings.SetLimitedThroughput(collectSettings.GetLimitedThroughput(), true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);

						collectInput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (pipeline)
						{
							collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), tempCollectSettings.GetLimitedThroughput()));
						}
						else if (firstConnection)
						{
							limitedThroughput = tempCollectSettings.GetLimitedThroughput();
							firstConnection = false;
						}
						else
						{
							limitedThroughput += tempCollectSettings.GetLimitedThroughput();
						}
					}

					if (!pipeline && !firstConnection)
					{
						collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), limitedThroughput));
					}

					for (auto connection : outputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						if (connection->GetPipeConnectionType() != EPipeConnectionType::PCT_CONSUMER)
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(resolvePipeConnection(connection), true);
						tempCollectSettings.SetLimitedThroughput(0, true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetInjectedInputPtr(nullptr);
						tempCollectSettings.SetRequiredOutputPtr(nullptr);
						tempCollectSettings.SetSeenActors(collectSettings.GetSeenActors(), true);

						collectOutput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (tempCollectSettings.GetInjectedInputTotal() > 0)
						{
							if (!collectSettings.GetCustomInjectedInput() && !collectSettings.GetInjectedInput().empty())
							{
								auto item = collectSettings.GetInjectedInput().begin()->first;

								itemsToDiscount[item] += tempCollectSettings.GetInjectedInput()[item];
							}
						}
					}

					applyDiscounts(collectSettings.GetIndent(), itemsToDiscount, collectSettings.GetInjectedInput(), collectSettings.GetResourceForm());

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *owner->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" m³/minute"));
				}

				collectSettings.GetConnected().Add(buildable);

				return;
			}
		}

		{
			const auto nuclearGenerator = Cast<AFGBuildableGeneratorNuclear>(owner);
			if (nuclearGenerator &&
				(nuclearGenerator->HasPower() || Has_EMachineStatusIncludeType(collectSettings. GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
				(!nuclearGenerator->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
			{
				auto nuclearFuel = TSubclassOf<UFGItemDescriptorNuclearFuel>(nuclearGenerator->GetCurrentFuelClass());

				if (nuclearFuel)
				{
					auto waste = UFGItemDescriptorNuclearFuel::GetSpentFuelClass(nuclearFuel);

					if (waste)
					{
						float energy = UFGItemDescriptor::GetEnergyValue(nuclearFuel);

						auto wasteAmount = UFGItemDescriptorNuclearFuel::GetAmountWasteCreated(nuclearFuel);

						float itemsPerMinute = wasteAmount * 60 / (energy / nuclearGenerator->GetPowerProductionCapacity());

						collectSettings.GetInjectedInput()[waste] += itemsPerMinute;

						collectSettings.GetConnected().Add(nuclearGenerator);
					}
				}

				return;
			}
		}

		if (auto itemProducer = Cast<AFGBuildableFactorySimpleProducer>(owner))
		{
			TSubclassOf<UFGItemDescriptor> itemType = EfficiencyCheckerHelpers::GetClassPropertyValue<UFGItemDescriptor>(itemProducer, TEXT("mItemType"));
			const float timeToProduceItem = FReflectionHelper::GetPropertyValue<FFloatProperty>(itemProducer, TEXT("mTimeToProduceItem"));

			if (timeToProduceItem && itemType)
			{
				// collectSettings.GetInjectedItems().Add(itemType);

				collectSettings.GetInjectedInput()[itemType] += 60 / timeToProduceItem;
			}

			collectSettings.GetConnected().Add(Cast<AFGBuildable>(owner));

			return;
		}

		return;
	}
}

void AEfficiencyCheckerLogic2::collectOutput(ACommonInfoSubsystem* commonInfoSubsystem, CollectSettings& collectSettings)
{
	if (!commonInfoSubsystem)
	{
		return;
	}

	// TSet<TSubclassOf<UFGItemDescriptor>> injectedItems;

	// for (const auto& entry : collectSettings.GetInjectedInput())
	// {
	// 	injectedItems.Add(entry.first);
	// }

	MAP_ITEM_FLOAT itemsToDiscount;

	// auto applyDiscounts = [&itemsToDiscount, &collectSettings]()
	// {
	// 	for (const auto& entry : itemsToDiscount)
	// 	{
	// 		if (collectSettings.GetRequiredOutput().find(entry.first) == collectSettings.GetRequiredOutput().end())
	// 		{
	// 			// Given item is not being injected
	// 			continue;
	// 		}
	//
	// 		EC_LOG_Display_Condition(
	// 			*collectSettings.GetIndent(),
	// 			TEXT("Discounting "),
	// 			entry.second,
	// 			collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS
	// 			? TEXT(" m³/minute")
	// 			: TEXT(" items/minute")
	// 			);
	//
	// 		collectSettings.GetRequiredOutput()[entry.first] -= entry.second;
	// 	}
	// };

	for (;;)
	{
		if (!collectSettings.GetConnector())
		{
			return;
		}

		auto owner = collectSettings.GetConnector()->GetOwner();

		if (!owner)
		{
			return;
		}

		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout!"));

			collectSettings.SetOverflow(true);
			return;
		}

		const auto fullClassName = GetPathNameSafe(owner->GetClass());

		if (collectSettings.GetLevel() > MaximumTraversalDepth)
		{
			EC_LOG_Error_Condition(
				FUNCTIONSTR TEXT(": level is too deep: "),
				collectSettings.GetLevel(),
				TEXT("; "),
				*owner->GetName(),
				TEXT(" / "),
				*fullClassName
				);

			collectSettings.SetOverflow(true);

			return;
		}

		if (!collectSettings.GetInjectedInput().empty())
		{
			bool unusedItems = false;

			for (auto item : collectSettings.GetInjectedInput())
			{
				if (!actorContainsItem(collectSettings.GetSeenActors(), owner, item.first))
				{
					unusedItems = true;
					break;
				}
			}

			if (!unusedItems)
			{
				return;
			}
		}
		else
		{
			if (containsActor(collectSettings.GetSeenActors(), owner))
			{
				return;
			}
		}

		EC_LOG_Display_Condition(
			/**getTimeStamp(),*/
			*collectSettings.GetIndent(),
			TEXT("collectOutput at level "),
			collectSettings.GetLevel(),
			TEXT(": "),
			*owner->GetName(),
			TEXT(" / "),
			*fullClassName,
			TEXT(" (connection "),
			*collectSettings.GetConnector()->GetName(),
			TEXT(")")
			);

		{
			const auto manufacturer = Cast<AFGBuildableManufacturer>(owner);

			if (manufacturer)
			{
				handleManufacturer(
					commonInfoSubsystem,
					manufacturer,
					collectSettings,
					false
					);

				return;
			}
		}

		if (collectSettings.GetResourceForm() == EResourceForm::RF_SOLID)
		{
			if (const auto conveyor = Cast<AFGBuildableConveyorBase>(owner))
			{
				addAllItemsToActor(collectSettings, conveyor);

				collectSettings.GetConnected().Add(conveyor);

				collectSettings.SetConnector(conveyor->GetConnection1()->GetConnection());

				collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), AEfficiencyCheckerLogic::getConveyorThroughput(conveyor)));

				EC_LOG_Display_Condition(*collectSettings.GetIndent(), *conveyor->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" items/minute"));

				continue;
			}

			if (commonInfoSubsystem->IsCounterLimiter(owner))
			{
				auto buildable = Cast<AFGBuildable>(owner);

				addAllItemsToActor(collectSettings, buildable);

				collectSettings.GetConnected().Add(buildable);

				std::map<UFGFactoryConnectionComponent*, FComponentFilter> inputComponents, outputComponents;

				getFactoryConnectionComponents(buildable, inputComponents, outputComponents);

				if (outputComponents.empty())
				{
					// Nowhere to go
					return;
				}

				collectSettings.SetConnector(outputComponents.begin()->first->GetConnection());

				auto limitRate = FReflectionHelper::GetPropertyValue<FFloatProperty>(buildable, TEXT("mPerMinuteLimitRate"));

				if (limitRate >= 0)
				{
					collectSettings.SetLimitedThroughput(
						FMath::Min(
							collectSettings.GetLimitedThroughput(),
							limitRate
							)
						);
				}

				EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" items/minute"));

				continue;
			}

			AFGBuildable* buildable = nullptr;

			std::map<UFGFactoryConnectionComponent*, FComponentFilter> inputComponents, outputComponents;

			if (!buildable && commonInfoSubsystem->IsUndergroundSplitter(owner))
			{
				if (auto undergroundBelt = Cast<AFGBuildableStorage>(owner))
				{
					buildable = undergroundBelt;

					handleUndergroundBeltsComponents(commonInfoSubsystem, undergroundBelt, collectSettings, inputComponents, outputComponents);
				}
			}

			// Symmetric traversal: an emitter logically outputs through all receivers
			// configured on the same TeleportItem frequency.
			if (!buildable && commonInfoSubsystem->IsItemTeleportEmitter(owner))
			{
				if (auto itemTeleportEmitter = Cast<AFGBuildableFactory>(owner))
				{
					buildable = itemTeleportEmitter;
					handleItemTeleport(commonInfoSubsystem, itemTeleportEmitter, collectSettings, inputComponents, outputComponents, false);
				}
			}

			if (!AEfficiencyCheckerConfiguration::configuration.ignoreStorageTeleporter &&
				!buildable && commonInfoSubsystem->IsStorageTeleporter(owner))
			{
				auto storageTeleporter = Cast<AFGBuildableFactory>(owner);
				buildable = storageTeleporter;

				if (storageTeleporter)
				{
					handleStorageTeleporter(commonInfoSubsystem, storageTeleporter, collectSettings, inputComponents, outputComponents, false);
				}
			}

			if (!buildable && commonInfoSubsystem->IsModularLoadBalancer(owner))
			{
				if (auto modularLoadBalancerGroupLeader = FReflectionHelper::GetObjectPropertyValue<AFGBuildableFactory>(owner, TEXT("GroupLeader")))
				{
					buildable = modularLoadBalancerGroupLeader;

					handleModularLoadBalancerComponents(modularLoadBalancerGroupLeader, collectSettings, inputComponents, outputComponents, false);
				}
			}

			if (!buildable)
			{
				if (auto splitterSmart = Cast<AFGBuildableSplitterSmart>(owner))
				{
					buildable = splitterSmart;

					handleSmartSplitterComponents(commonInfoSubsystem, splitterSmart, collectSettings, inputComponents, outputComponents, false);
				}
			}

			if (!buildable)
			{
				buildable = Cast<AFGBuildableConveyorAttachment>(owner);
				if (buildable)
				{
					getFactoryConnectionComponents(buildable, inputComponents, outputComponents);
				}
			}

			if (!buildable)
			{
				if (auto storageContainer = Cast<AFGBuildableStorage>(owner))
				{
					buildable = storageContainer;

					handleContainerComponents(
						commonInfoSubsystem,
						storageContainer,
						storageContainer->GetStorageInventory(),
						collectSettings,
						inputComponents,
						outputComponents,
						true
						);
				}
			}

			if (!buildable)
			{
				if (auto cargoPlatform = Cast<AFGBuildableTrainPlatformCargo>(owner))
				{
					buildable = cargoPlatform;

					handleTrainPlatformCargoBelt(commonInfoSubsystem, cargoPlatform, collectSettings, inputComponents, outputComponents, false);
				}
			}

			if (!buildable)
			{
				if (auto dockingStation = Cast<AFGBuildableDockingStation>(owner))
				{
					buildable = dockingStation;

					handleContainerComponents(
						commonInfoSubsystem,
						dockingStation,
						dockingStation->GetInventory(),
						collectSettings,
						inputComponents,
						outputComponents,
						false,
						[](class UFGFactoryConnectionComponent* component)
						{
							return !component->GetName().Equals(TEXT("Input0"), ESearchCase::IgnoreCase);
						}
						);
				}
			}

			if (!buildable)
			{
				if (auto droneStation = Cast<AFGBuildableDroneStation>(owner))
				{
					buildable = droneStation;

					handleDroneStation(
						commonInfoSubsystem,
						droneStation,
						collectSettings,
						inputComponents,
						outputComponents,
						false
						);
				}
			}

			if (buildable)
			{
				addAllItemsToActor(collectSettings, buildable);

				if (inputComponents.size() == 1 && outputComponents.size() == 1)
				{
					collectSettings.GetConnected().Add(buildable);

					collectSettings.SetConnector(outputComponents.begin()->first->GetConnection());

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" skipped"));

					// injectedItems = outputComponents.begin()->second.filterItems(injectedItems);

					collectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), outputComponents.begin()->second));

					// Check if anything can still POSSIBLY flow through
					if (collectSettings.GetCurrentFilter().allowedFiltered && collectSettings.GetCurrentFilter().allowedItems.IsEmpty())
					{
						// Is filtered and has no "pass-through" item. Stop crawling
						return;
					}

					continue;
				}

				if (outputComponents.size() == 0)
				{
					// Nothing is being outputed. Bail
					EC_LOG_Error_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" has no output"));
				}
				else
				{
					struct FOutputBranchResult
					{
						MAP_ITEM_FLOAT RequiredOutput;
						float Capacity = 0.0f;
						TSet<AActor*> Actors;
						FVector SourceLocation = FVector::ZeroVector;
					};

					TArray<FOutputBranchResult> outputBranches;
					const MAP_ACTOR_ITEM branchBaseSeenActors = collectSettings.GetSeenActors();
					const bool analyseIndependentBranches = outputComponents.size() > 1;
					bool firstConnection = true;
					float limitedThroughput = 0;

					for (const auto& connectionEntry : outputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						auto connection = connectionEntry.first;

						if (connection == collectSettings.GetConnector())
						{
							continue;
						}

						if (!connection->IsConnected())
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(connection->GetConnection(), true);
						tempCollectSettings.SetLimitedThroughput(collectSettings.GetLimitedThroughput(), true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), connectionEntry.second), true);
						if (analyseIndependentBranches)
						{
							tempCollectSettings.SetRequiredOutput(MAP_ITEM_FLOAT(), true);
							tempCollectSettings.SetSeenActors(branchBaseSeenActors, true);
						}

						collectOutput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (analyseIndependentBranches)
						{
							FOutputBranchResult& branch = outputBranches.AddDefaulted_GetRef();
							branch.RequiredOutput = tempCollectSettings.GetRequiredOutput();
							branch.Capacity = tempCollectSettings.GetLimitedThroughput();
							if (!FMath::IsFinite(branch.Capacity) || branch.Capacity >= TNumericLimits<float>::Max() / 2.0f)
							{
								branch.Capacity = FMath::Max(0.0f, tempCollectSettings.GetRequiredOutputTotal());
							}
							else
							{
								branch.Capacity = FMath::Max(0.0f, branch.Capacity);
							}
							branch.SourceLocation = connection->GetOwner()->GetActorLocation();
							for (const auto& seenEntry : tempCollectSettings.GetSeenActors())
							{
								if (branchBaseSeenActors.find(seenEntry.first) == branchBaseSeenActors.end())
								{
									branch.Actors.Add(seenEntry.first);
								}
							}
						}
						else if (firstConnection)
						{
							limitedThroughput = tempCollectSettings.GetLimitedThroughput();
							firstConnection = false;
						}
						else
						{
							limitedThroughput += tempCollectSettings.GetLimitedThroughput();
						}
					}

					if (analyseIndependentBranches)
					{
						TArray<int32> parents;
						TMap<AActor*, int32> firstBranchByActor;
						for (int32 branchIndex = 0; branchIndex < outputBranches.Num(); ++branchIndex)
						{
							parents.Add(branchIndex);
						}
						const auto findRoot = [&parents](int32 index)
						{
							int32 root = index;
							while (parents[root] != root) root = parents[root];
							while (parents[index] != index)
							{
								const int32 next = parents[index];
								parents[index] = root;
								index = next;
							}
							return root;
						};

						for (int32 branchIndex = 0; branchIndex < outputBranches.Num(); ++branchIndex)
						{
							for (AActor* actor : outputBranches[branchIndex].Actors)
							{
								if (int32* otherBranch = firstBranchByActor.Find(actor))
								{
									const int32 rootA = findRoot(branchIndex);
									const int32 rootB = findRoot(*otherBranch);
									if (rootA != rootB) parents[rootA] = rootB;
								}
								else
								{
									firstBranchByActor.Add(actor, branchIndex);
								}
							}
						}

						struct FOutputBranchCluster
						{
							MAP_ITEM_FLOAT Sinks;
							float UpstreamCapacity = 0.0f;
							TSet<AActor*> CommonActors;
							TSet<AActor*> AllActors;
							FVector SourceLocationSum = FVector::ZeroVector;
							int32 BranchCount = 0;
						};
						TMap<int32, FOutputBranchCluster> clusters;
						for (int32 branchIndex = 0; branchIndex < outputBranches.Num(); ++branchIndex)
						{
							FOutputBranchResult& branch = outputBranches[branchIndex];
							FOutputBranchCluster& cluster = clusters.FindOrAdd(findRoot(branchIndex));
							cluster.CommonActors = cluster.BranchCount == 0
								? branch.Actors : cluster.CommonActors.Intersect(branch.Actors);
							cluster.AllActors.Append(branch.Actors);
							cluster.UpstreamCapacity += branch.Capacity;
							cluster.SourceLocationSum += branch.SourceLocation;
							cluster.BranchCount++;
							for (const auto& requiredEntry : branch.RequiredOutput)
							{
								float& sinkAmount = cluster.Sinks[requiredEntry.first];
								sinkAmount = FMath::Max(sinkAmount, FMath::Max(0.0f, requiredEntry.second));
							}
						}

						limitedThroughput = 0.0f;
						for (auto& clusterEntry : clusters)
						{
							FOutputBranchCluster& cluster = clusterEntry.Value;
							float clusterCapacity = cluster.UpstreamCapacity;
							AFGBuildable* commonConvergence = nullptr;
							UFGFactoryConnectionComponent* convergenceOutput = nullptr;
							float closestDistanceSquared = TNumericLimits<float>::Max();
							const FVector averageSourceLocation = cluster.BranchCount > 0
								? cluster.SourceLocationSum / static_cast<float>(cluster.BranchCount)
								: FVector::ZeroVector;

							for (AActor* actor : cluster.CommonActors)
							{
								auto candidate = Cast<AFGBuildable>(actor);
								if (!IsValid(candidate)) continue;
								std::map<UFGFactoryConnectionComponent*, FComponentFilter> candidateInputs, candidateOutputs;
								getFactoryConnectionComponents(candidate, candidateInputs, candidateOutputs);
								const bool IsDistributionNode =
									Cast<AFGBuildableConveyorAttachment>(candidate) != nullptr ||
									Cast<AFGBuildableStorage>(candidate) != nullptr ||
									commonInfoSubsystem->IsModularLoadBalancer(candidate);
								if (!IsDistributionNode || candidateInputs.size() < 2 || candidateOutputs.empty()) continue;
								const float distanceSquared = FVector::DistSquared(candidate->GetActorLocation(), averageSourceLocation);
								if (distanceSquared >= closestDistanceSquared) continue;
								for (const auto& outputEntry : candidateOutputs)
								{
									if (outputEntry.first->IsConnected())
									{
										commonConvergence = candidate;
										convergenceOutput = outputEntry.first;
										closestDistanceSquared = distanceSquared;
										break;
									}
								}
							}

							if (commonConvergence && convergenceOutput && cluster.BranchCount > 1)
							{
								CollectSettings downstreamCollectSettings(collectSettings);
								downstreamCollectSettings.SetConnector(convergenceOutput->GetConnection(), true);
								downstreamCollectSettings.SetRequiredOutput(MAP_ITEM_FLOAT(), true);
								downstreamCollectSettings.SetSeenActors(branchBaseSeenActors, true);
								downstreamCollectSettings.SetLimitedThroughput(TNumericLimits<float>::Max(), true);
								downstreamCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
								downstreamCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
								collectOutput(commonInfoSubsystem, downstreamCollectSettings);
								const float downstreamCapacity = downstreamCollectSettings.GetLimitedThroughput();
								if (FMath::IsFinite(downstreamCapacity) && downstreamCapacity < TNumericLimits<float>::Max() / 2.0f)
								{
									clusterCapacity = FMath::Min(clusterCapacity, FMath::Max(0.0f, downstreamCapacity));
								}
								if (!downstreamCollectSettings.GetRequiredOutput().empty())
								{
									cluster.Sinks = downstreamCollectSettings.GetRequiredOutput();
								}
								for (const auto& seenEntry : downstreamCollectSettings.GetSeenActors())
								{
									if (branchBaseSeenActors.find(seenEntry.first) == branchBaseSeenActors.end())
									{
										cluster.AllActors.Add(seenEntry.first);
									}
								}
							}

							for (const auto& sinkEntry : cluster.Sinks)
							{
								collectSettings.GetRequiredOutput()[sinkEntry.first] += FMath::Max(0.0f, sinkEntry.second);
							}
							limitedThroughput += clusterCapacity;
							for (AActor* actor : cluster.AllActors) collectSettings.GetSeenActors()[actor];
						}
					}

					collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), limitedThroughput));

					for (const auto& connectionEntry : inputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						auto connection = connectionEntry.first;

						if (connection == collectSettings.GetConnector())
						{
							continue;
						}

						if (!connection->IsConnected())
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(connection->GetConnection(), true);
						tempCollectSettings.SetLimitedThroughput(0, true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetCurrentFilter(FComponentFilter::combineFilters(collectSettings.GetCurrentFilter(), connectionEntry.second), true);
						tempCollectSettings.SetInjectedInputPtr(nullptr);
						tempCollectSettings.SetRequiredOutputPtr(nullptr);
						tempCollectSettings.SetSeenActors(collectSettings.GetSeenActors(), true);
						// tempCollectSettings.SetInjectedItems(injectedItems, true);

						collectInput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (tempCollectSettings.GetInjectedInputTotal() > 0)
						{
							EC_LOG_Display_Condition(*tempCollectSettings.GetIndent(), TEXT("Discounting "), tempCollectSettings.GetInjectedInputTotal(), TEXT(" items/minute"));

							for (const auto& entry : tempCollectSettings.GetInjectedInput())
							{
								if (!collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, entry.first))
								{
									continue;
								}

								itemsToDiscount[entry.first] += entry.second;
							}
						}
					}

					applyDiscounts(collectSettings.GetIndent(), itemsToDiscount, collectSettings.GetRequiredOutput(), collectSettings.GetResourceForm());
				}

				return;
			}
		}

		if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
		{
			TSet<class UFGPipeConnectionComponent*> anyDirectionComponents, inputComponents, outputComponents;

			auto pipeline = Cast<AFGBuildablePipeline>(owner);
			auto pipeConnection = Cast<UFGPipeConnectionComponent>(collectSettings.GetConnector());

			// Mirror the explicit pump traversal used by collectInput. Required-output
			// discovery must cross the same two-port device in the opposite direction.
			if (auto pipePump = Cast<AFGBuildablePipelinePump>(owner))
			{
				UFGPipeConnectionComponent* oppositeConnection = nullptr;
				for (UFGPipeConnectionComponent* connection : pipePump->GetPipeConnections())
				{
					if (IsValid(connection) && IsValid(resolvePipeConnection(connection)) && connection != pipeConnection)
					{
						oppositeConnection = connection;
						break;
					}
				}

				if (oppositeConnection)
				{
					const float pumpThroughput = pipePump->GetFlowLimit() * 60.0f;
					if (FMath::IsFinite(pumpThroughput) && pumpThroughput >= 0.0f)
					{
						collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), pumpThroughput));
					}

					addAllItemsToActor(collectSettings, pipePump);
					collectSettings.GetConnected().Add(pipePump);
					collectSettings.SetConnector(resolvePipeConnection(oppositeConnection));
					continue;
				}
			}

			AFGBuildable* buildable = nullptr;

			{
				if (auto fluidIntegrant = Cast<IFGFluidIntegrantInterface>(owner))
				{
					buildable = Cast<AFGBuildable>(fluidIntegrant);

					addAllItemsToActor(collectSettings, buildable);

					if (commonInfoSubsystem->IsFluidTeleportEmitter(owner))
					{
						handleFluidTeleport(
							commonInfoSubsystem,
							Cast<AFGBuildableFactory>(owner),
							collectSettings,
							anyDirectionComponents,
							inputComponents,
							outputComponents,
							false
							);
					}
					else
					{
						handleFluidIntegrant(
							fluidIntegrant,
							collectSettings,
							anyDirectionComponents,
							inputComponents,
							outputComponents
							);
					}
				}
			}

			if (!buildable)
			{
				if (auto cargoPlatform = Cast<AFGBuildableTrainPlatformCargo>(owner))
				{
					buildable = cargoPlatform;

					addAllItemsToActor(collectSettings, buildable);

					handleTrainPlatformCargoPipe(
						cargoPlatform,
						collectSettings,
						inputComponents,
						outputComponents,
						false
						);
				}
			}

			if (buildable)
			{
				auto allConnections = anyDirectionComponents.Union(inputComponents).Union(outputComponents);
				auto firstAnyDirection = getFirstItem(allConnections);

				if (allConnections.IsEmpty())
				{
					// No more connections. Bail
					EC_LOG_Error_Condition(*collectSettings.GetIndent(), *owner->GetName(), TEXT(" has no other connection"));
				}
				else if (allConnections.Num() == 1 &&
					(!anyDirectionComponents.IsEmpty() ||
						(pipeConnection->GetPipeConnectionType() == EPipeConnectionType::PCT_CONSUMER &&
							firstAnyDirection->GetPipeConnectionType() == EPipeConnectionType::PCT_PRODUCER))
					)
				{
					// Just pass-through
					collectSettings.GetConnected().Add(buildable);

					collectSettings.SetConnector(resolvePipeConnection(firstAnyDirection));

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *buildable->GetName(), TEXT(" skipped"));

					continue;
				}
				else
				{
					bool firstConnection = true;
					float limitedThroughput = 0;

					auto firstActor = collectSettings.GetSeenActors().size() == 1;

					for (auto connection : anyDirectionComponents.Union(outputComponents))
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						if (connection == pipeConnection && !firstActor)
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(resolvePipeConnection(connection), true);
						tempCollectSettings.SetLimitedThroughput(collectSettings.GetLimitedThroughput(), true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);

						collectOutput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (pipeline)
						{
							collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), tempCollectSettings.GetLimitedThroughput()));
						}
						else if (firstConnection)
						{
							limitedThroughput = tempCollectSettings.GetLimitedThroughput();
							firstConnection = false;
						}
						else
						{
							limitedThroughput += tempCollectSettings.GetLimitedThroughput();
						}
					}

					if (!pipeline && !firstConnection)
					{
						collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), limitedThroughput));
					}

					for (auto connection : inputComponents)
					{
						if (collectSettings.GetTimeout() < time(NULL))
						{
							EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating connectors!"));

							collectSettings.SetOverflow(true);
							return;
						}

						if (connection->GetPipeConnectionType() != EPipeConnectionType::PCT_PRODUCER)
						{
							continue;
						}

						lodAttachmentConnector(collectSettings, connection);

						CollectSettings tempCollectSettings(collectSettings);
						tempCollectSettings.SetConnector(resolvePipeConnection(connection), true);
						tempCollectSettings.SetLimitedThroughput(0, true);
						tempCollectSettings.SetIndent(collectSettings.GetIndent() + TEXT("        "), true);
						tempCollectSettings.SetLevel(collectSettings.GetLevel() + 1, true);
						tempCollectSettings.SetInjectedInputPtr(nullptr);
						tempCollectSettings.SetRequiredOutputPtr(nullptr);
						tempCollectSettings.SetSeenActors(collectSettings.GetSeenActors(), true);

						collectInput(commonInfoSubsystem, tempCollectSettings);

						if (collectSettings.GetOverflow())
						{
							return;
						}

						if (tempCollectSettings.GetRequiredOutputTotal() > 0)
						{
							EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("Discounting "), tempCollectSettings.GetRequiredOutputTotal(), TEXT(" m³/minute"));

							if (!collectSettings.GetCustomRequiredOutput() && !collectSettings.GetRequiredOutput().empty())
							{
								auto item = *collectSettings.GetRequiredOutput().begin()->first;

								itemsToDiscount[item] += tempCollectSettings.GetRequiredOutput()[item];
							}
						}
					}

					applyDiscounts(collectSettings.GetIndent(), itemsToDiscount, collectSettings.GetRequiredOutput(), collectSettings.GetResourceForm());

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), *owner->GetName(), TEXT(" limited at "), collectSettings.GetLimitedThroughput(), TEXT(" m³/minute"));
				}

				collectSettings.GetConnected().Add(buildable);

				return;
			}
		}

		{
			const auto portal = Cast<AFGBuildablePortal>(owner);
			if (portal)
			{
				handlePortal(portal, collectSettings);

				return;
			}
		}

		{
			const auto generator = Cast<AFGBuildableGeneratorFuel>(owner);
			if (generator)
			{
				handleGeneratorFuel(generator, collectSettings);

				return;
			}
		}

		{
			const auto powerBooster = Cast<AFGBuildablePowerBooster>(owner);
			if (powerBooster)
			{
				handlePowerBooster(powerBooster, collectSettings);

				return;
			}
		}

		addAllItemsToActor(collectSettings, owner);

		if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		{
			AEfficiencyCheckerLogic::dumpUnknownClass(collectSettings.GetIndent(), owner);
		}

		return;
	}
}

void AEfficiencyCheckerLogic2::handleManufacturer
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	class AFGBuildableManufacturer* const manufacturer,
	CollectSettings& collectSettings,
	bool collectForInput
)
{
	if ((manufacturer->HasPower() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
		(!manufacturer->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
	{
		const auto recipeClass = manufacturer->GetCurrentRecipe();

		collectSettings.GetConnected().Add(manufacturer);

		if (recipeClass)
		{
			if (collectForInput)
			{
				auto products = UFGRecipe::GetProducts(recipeClass)
					.FilterByPredicate(
						[&collectSettings](const FItemAmount& item)
						{
							return UFGItemDescriptor::GetForm(item.ItemClass) == collectSettings.GetResourceForm();
						}
						);

				if (!products.IsEmpty())
				{
					int outputIndex = 0;

					if (products.Num() > 1)
					{
						TArray<FString> names;

						auto isBelt = Cast<UFGFactoryConnectionComponent>(collectSettings.GetConnector()) != nullptr;
						auto isPipe = Cast<UFGPipeConnectionComponent>(collectSettings.GetConnector()) != nullptr;

						TInlineComponentArray<UFGConnectionComponent*> components;
						manufacturer->GetComponents(components);

						for (auto component : components)
						{
							if (isBelt)
							{
								auto factoryConnectionComponent = Cast<UFGFactoryConnectionComponent>(component);
								if (factoryConnectionComponent && factoryConnectionComponent->GetDirection() == EFactoryConnectionDirection::FCD_OUTPUT)
								{
									names.Add(component->GetName());

									continue;
								}
							}

							if (isPipe)
							{
								auto pipeConnectionComponent = Cast<UFGPipeConnectionComponent>(component);
								if (pipeConnectionComponent && pipeConnectionComponent->GetPipeConnectionType() == EPipeConnectionType::PCT_PRODUCER)
								{
									names.Add(component->GetName());

									continue;
								}
							}
						}

						names.Sort(
							[](const FString& x, const FString& y)
							{
								auto index1 = UMarcioCommonLibsUtils::getIndexFromName(x);
								auto index2 = UMarcioCommonLibsUtils::getIndexFromName(y);

								auto order = index1 - index2;

								if (!order)
								{
									order = x.Compare(y, ESearchCase::IgnoreCase);
								}

								return order < 0;
							}
							);

						outputIndex = names.Find(collectSettings.GetConnector()->GetName());
					}

					auto item = products[FMath::Max(outputIndex, 0)];

					if (!collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, item.ItemClass))
					{
						return;
					}

					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Item amount = "), item.Amount);
					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Current potential = "), manufacturer->GetCurrentPotential());
					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Pending potential = "), manufacturer->GetPendingPotential());
					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Current production boost = "), manufacturer->GetCurrentProductionBoost());
					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Pending production boost = "), manufacturer->GetPendingProductionBoost());
					EC_LOG_Display_Condition(
						*collectSettings.GetIndent(),
						TEXT("    Default production cycle time = "),
						manufacturer->GetDefaultProductionCycleTime()
						);
					EC_LOG_Display_Condition(
						*collectSettings.GetIndent(),
						TEXT("    Production cycle time = "),
						manufacturer->CalcProductionCycleTimeForPotential(manufacturer->GetPendingPotential())
						);
					EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Recipe duration = "), UFGRecipe::GetManufacturingDuration(recipeClass));

					float itemAmountPerMinute = item.Amount * manufacturer->GetPendingPotential() * manufacturer->GetPendingProductionBoost() * 60 /
						manufacturer->GetDefaultProductionCycleTime();

					if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
					{
						itemAmountPerMinute /= 1000;
					}

					EC_LOG_Display_Condition(
						/**getTimeStamp(),*/
						*collectSettings.GetIndent(),
						TEXT("    "),
						*manufacturer->GetName(),
						TEXT(" produces "),
						itemAmountPerMinute,
						TEXT(" "),
						*UFGItemDescriptor::GetItemName(item.ItemClass).ToString(),
						TEXT("/minute")
						);

					collectSettings.GetInjectedInput()[item.ItemClass];

					if (!collectSettings.GetCustomInjectedInput())
					{
						float& producerRate = collectSettings.GetProducerRates()[manufacturer][item.ItemClass];
						producerRate = FMath::Max(producerRate, itemAmountPerMinute);
						collectSettings.GetInjectedInput()[item.ItemClass] += itemAmountPerMinute;
					}
				}
			}
			else
			{
				auto ingredients = UFGRecipe::GetIngredients(commonInfoSubsystem->GetWorld(), recipeClass);

				for (auto item : ingredients)
				{
					auto itemForm = UFGItemDescriptor::GetForm(item.ItemClass);

					if ((itemForm == EResourceForm::RF_SOLID && collectSettings.GetResourceForm() != EResourceForm::RF_SOLID) ||
						((itemForm == EResourceForm::RF_LIQUID || itemForm == EResourceForm::RF_GAS) &&
							collectSettings.GetResourceForm() != EResourceForm::RF_LIQUID && collectSettings.GetResourceForm() != EResourceForm::RF_GAS))
					{
						continue;
					}

					if (!collectSettings.GetInjectedInput().empty() && collectSettings.GetInjectedInput().find(item.ItemClass) == collectSettings.GetInjectedInput().end())
					{
						// Item is not being inject by anyone. Ignore this
						continue;
						// EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Item is not being inject"));
					}

					if (!collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, item.ItemClass) ||
						actorContainsItem(collectSettings.GetSeenActors(), manufacturer, item.ItemClass))
					{
						continue;
					}

					if (IS_EC_LOG_LEVEL(ELogVerbosity::Display))
					{
						EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Item amount = "), item.Amount);
						EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Current potential = "), manufacturer->GetCurrentPotential());
						EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Pending potential = "), manufacturer->GetPendingPotential());
						EC_LOG_Display(
							*collectSettings.GetIndent(),
							TEXT("    Default production cycle time = "),
							manufacturer->GetDefaultProductionCycleTime()
							);
						EC_LOG_Display(
							*collectSettings.GetIndent(),
							TEXT("    Production cycle time = "),
							manufacturer->CalcProductionCycleTimeForPotential(manufacturer->GetPendingPotential())
							);
						EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Recipe duration = "), UFGRecipe::GetManufacturingDuration(recipeClass));
					}

					float itemAmountPerMinute = item.Amount * manufacturer->GetPendingPotential() * 60
						/ manufacturer->GetDefaultProductionCycleTime();

					if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
					{
						itemAmountPerMinute /= 1000;
					}

					EC_LOG_Display_Condition(
						/**getTimeStamp(),*/
						*collectSettings.GetIndent(),
						TEXT("    "),
						*manufacturer->GetName(),
						TEXT(" consumes "),
						itemAmountPerMinute,
						TEXT(" "),
						*UFGItemDescriptor::GetItemName(item.ItemClass).ToString(),
						TEXT("/minute")
						);

					collectSettings.GetRequiredOutput()[item.ItemClass];

					if (!collectSettings.GetCustomRequiredOutput())
					{
						collectSettings.GetRequiredOutput()[item.ItemClass] += itemAmountPerMinute;
					}

					collectSettings.GetSeenActors()[manufacturer].Add(item.ItemClass);
				}
			}
		}
	}
}

void AEfficiencyCheckerLogic2::handleExtractor
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableResourceExtractor* extractor,
	CollectSettings& collectSettings
)
{
	if ((extractor->HasPower() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
		(!extractor->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
	{
		TSubclassOf<UFGItemDescriptor> item;

		const auto resource = extractor->GetExtractableResource();

		auto speedMultiplier = resource ? resource->GetExtractionSpeedMultiplier() : 1;

		EC_LOG_Display_Condition(
			/**getTimeStamp(),*/
			*collectSettings.GetIndent(),
			TEXT("    Extraction Speed Multiplier = "),
			speedMultiplier
			);

		if (!item)
		{
			if (resource)
			{
				item = resource->GetResourceClass();
			}
			else
			{
				EC_LOG_Display_Condition(
					/**getTimeStamp(),*/
					*collectSettings.GetIndent(),
					TEXT("Extractable resource is null")
					);
			}
		}

		if (!item)
		{
			item = extractor->GetOutputInventory()->GetAllowedItemOnIndex(0);
		}

		if (!item || !collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, item))
		{
			return;
		}

		EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("    Resource name = "), *UFGItemDescriptor::GetItemName(item).ToString());

		collectSettings.GetRequiredOutput()[item];
		//collectSettings.GetInjectedItems().Add(item);

		if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		{
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Current potential = "), extractor->GetCurrentPotential());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Pending potential = "), extractor->GetPendingPotential());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Current production boost = "), extractor->GetCurrentProductionBoost());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Pending production boost = "), extractor->GetPendingProductionBoost());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Default cycle time = "), extractor->GetDefaultExtractCycleTime());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Production cycle time = "), extractor->GetProductionCycleTime());
			EC_LOG_Display(
				*collectSettings.GetIndent(),
				TEXT("    Production cycle time for potential = "),
				extractor->CalcProductionCycleTimeForPotential(extractor->GetPendingPotential())
				);
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Items per cycle converted = "), extractor->GetNumExtractedItemsPerCycleConverted());
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("    Items per cycle = "), extractor->GetNumExtractedItemsPerCycle());
		}

		float itemAmountPerMinute;

		const auto fullClassName = GetPathNameSafe(extractor->GetClass());

		if (fullClassName.EndsWith(TEXT("/Miner_Mk4/Build_MinerMk4.Build_MinerMk4_C")))
		{
			itemAmountPerMinute = 2000;
		}
		else
		{
			auto itemsPerCycle = extractor->GetNumExtractedItemsPerCycle();
			auto pendingPotential = extractor->GetPendingPotential();
			auto pendingProductionBoost = extractor->GetPendingProductionBoost();
			auto defaultExtractCycleTime = extractor->GetDefaultExtractCycleTime();

			itemAmountPerMinute = itemsPerCycle * pendingPotential * pendingProductionBoost * 60 /
				(speedMultiplier * defaultExtractCycleTime);

			if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
			{
				itemAmountPerMinute /= 1000;
			}
		}

		EC_LOG_Display_Condition(
			/**getTimeStamp(),*/
			*collectSettings.GetIndent(),
			*extractor->GetName(),
			TEXT(" extracts "),
			itemAmountPerMinute,
			TEXT(" "),
			*UFGItemDescriptor::GetItemName(item).ToString(),
			TEXT("/minute")
			);

		if (!collectSettings.GetCustomInjectedInput())
		{
			float& producerRate = collectSettings.GetProducerRates()[extractor][item];
			producerRate = FMath::Max(producerRate, itemAmountPerMinute);
			collectSettings.GetInjectedInput()[item] += itemAmountPerMinute;
		}

		collectSettings.GetConnected().Add(extractor);
	}
}

void AEfficiencyCheckerLogic2::handlePortal(AFGBuildablePortal* portal, CollectSettings& collectSettings)
{
	if ((portal->HasPower() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
		(!portal->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
	{
		TSubclassOf<UFGItemDescriptor> portalFuel = EfficiencyCheckerHelpers::GetClassPropertyValue<UFGItemDescriptor>(portal, TEXT("mFuelItemClass"));
		const float ProductionCycleTime = portal->GetProductionCycleTime();
		if (!portalFuel || ProductionCycleTime <= 0.0f)
		{
			return;
		}

		if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		{
			EC_LOG_Display(
				/**getTimeStamp(),*/
				*collectSettings.GetIndent(),
				TEXT("Fuel item = "),
				*UFGItemDescriptor::GetItemName(portalFuel).ToString()
				);
			EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Fuel cycle = "), ProductionCycleTime);
		}

		collectSettings.GetRequiredOutput()[portalFuel] += 60 / ProductionCycleTime;

		collectSettings.GetSeenActors()[portal].Add(portalFuel);
	}
}

void AEfficiencyCheckerLogic2::handleGeneratorFuel(AFGBuildableGeneratorFuel* generatorFuel, CollectSettings& collectSettings)
{
	if ((generatorFuel->HasPower() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
		(!generatorFuel->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
	{
		if (collectSettings.GetInjectedInput().find(generatorFuel->GetSupplementalResourceClass()) != collectSettings.GetInjectedInput().end() &&
			!collectSettings.GetSeenActors()[generatorFuel].Contains(generatorFuel->GetSupplementalResourceClass()))
		{
			if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
			{
				EC_LOG_Display(
					/**getTimeStamp(),*/
					*collectSettings.GetIndent(),
					TEXT("Supplemental item = "),
					*UFGItemDescriptor::GetItemName(generatorFuel->GetSupplementalResourceClass()).ToString()
					);
				EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Supplemental amount = "), generatorFuel->GetSupplementalConsumptionRateMaximum());
			}

			collectSettings.GetRequiredOutput()[generatorFuel->GetSupplementalResourceClass()] += generatorFuel->GetSupplementalConsumptionRateMaximum() * (
				(UFGItemDescriptor::GetForm(generatorFuel->GetSupplementalResourceClass()) == EResourceForm::RF_LIQUID ||
					UFGItemDescriptor::GetForm(generatorFuel->GetSupplementalResourceClass()) == EResourceForm::RF_GAS)
					? 60
					: 1);

			collectSettings.GetSeenActors()[generatorFuel].Add(generatorFuel->GetSupplementalResourceClass());
		}
		else
		{
			TSubclassOf<UFGItemDescriptor> fuelType = generatorFuel->GetCurrentFuelClass();

			if (!fuelType)
			{
				for (const auto& entry : collectSettings.GetInjectedInput())
				{
					auto item = entry.first;

					if (collectSettings.GetTimeout() < time(NULL))
					{
						EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating injected items!"));

						collectSettings.SetOverflow(true);
						return;
					}

					if (generatorFuel->IsValidFuel(item) && !collectSettings.GetSeenActors()[generatorFuel].Contains(item))
					{
						fuelType = item;
						break;
					}
				}
			}

			if (fuelType)
			{
				EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("Energy item = "), *UFGItemDescriptor::GetItemName(fuelType).ToString());

				float energy = UFGItemDescriptor::GetEnergyValue(fuelType);

				// if (UFGItemDescriptor::GetForm(out_injectedItem) == EResourceForm::RF_LIQUID)
				// {
				//     energy *= 1000;
				// }

				if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
				{
					EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Energy = "), energy);
					EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Current potential = "), generatorFuel->GetCurrentPotential());
					EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Pending potential = "), generatorFuel->GetPendingPotential());
					EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Power production capacity = "), generatorFuel->GetPowerProductionCapacity());
					EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Default power production capacity = "), generatorFuel->GetDefaultPowerProductionCapacity());
				}

				float itemAmountPerMinute = 60 / (energy / generatorFuel->GetPowerProductionCapacity());

				if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
				{
					itemAmountPerMinute /= 1000;
				}

				EC_LOG_Display_Condition(
					/**getTimeStamp(),*/
					*collectSettings.GetIndent(),
					*generatorFuel->GetName(),
					TEXT(" consumes "),
					itemAmountPerMinute,
					TEXT(" "),
					*UFGItemDescriptor::GetItemName(fuelType).ToString(),
					TEXT("/minute")
					);

				collectSettings.GetSeenActors()[generatorFuel].Add(fuelType);

				collectSettings.GetRequiredOutput()[fuelType] += itemAmountPerMinute;
			}
		}

		collectSettings.GetConnected().Add(generatorFuel);
	}
}


void AEfficiencyCheckerLogic2::handlePowerBooster
(
	AFGBuildablePowerBooster* powerBooster,
	CollectSettings& collectSettings
)
{
	if ((powerBooster->HasPower() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Unpowered)) &&
		(!powerBooster->IsProductionPaused() || Has_EMachineStatusIncludeType(collectSettings.GetMachineStatusIncludeType(), EMachineStatusIncludeType::MSIT_Paused)))
	{
		TSubclassOf<UFGItemDescriptorPowerBoosterFuel> fuelType;

		for (const auto& entry : collectSettings.GetInjectedInput())
		{
			auto item = entry.first;

			if (collectSettings.GetTimeout() < time(NULL))
			{
				EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating injected items!"));

				collectSettings.SetOverflow(true);
				return;
			}

			if (powerBooster->IsValidFuel(item) && !collectSettings.GetSeenActors()[powerBooster].Contains(item))
			{
				fuelType = item;
				break;
			}
		}

		if (fuelType)
		{
			EC_LOG_Display_Condition(*collectSettings.GetIndent(), TEXT("Energy item = "), *UFGItemDescriptor::GetItemName(fuelType).ToString());

			// if (UFGItemDescriptor::GetForm(out_injectedItem) == EResourceForm::RF_LIQUID)
			// {
			//     energy *= 1000;
			// }

			if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
			{
				EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Current potential = "), powerBooster->GetCurrentPotential());
				EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Pending potential = "), powerBooster->GetPendingPotential());
				EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Base power production = "), powerBooster->GetBasePowerProduction());
				EC_LOG_Display(*collectSettings.GetIndent(), TEXT("Boost percentage = "), powerBooster->GetBoostPercentage());
			}

			float itemAmountPerMinute = 60 / UFGItemDescriptorPowerBoosterFuel::GetBoostDuration(fuelType);

			if (collectSettings.GetResourceForm() == EResourceForm::RF_LIQUID || collectSettings.GetResourceForm() == EResourceForm::RF_GAS)
			{
				itemAmountPerMinute /= 1000;
			}

			EC_LOG_Display_Condition(
				/**getTimeStamp(),*/
				*collectSettings.GetIndent(),
				*powerBooster->GetName(),
				TEXT(" consumes "),
				itemAmountPerMinute,
				TEXT(" "),
				*UFGItemDescriptor::GetItemName(fuelType).ToString(),
				TEXT("/minute")
				);

			collectSettings.GetSeenActors()[powerBooster].Add(fuelType);

			collectSettings.GetRequiredOutput()[fuelType] += itemAmountPerMinute;
		}

		collectSettings.GetConnected().Add(powerBooster);
	}
}

void AEfficiencyCheckerLogic2::getFactoryConnectionComponents
(
	class AFGBuildable* buildable,
	std::map<class UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<class UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	const std::function<bool (class UFGFactoryConnectionComponent*)>& filter
)
{
	TArray<UFGFactoryConnectionComponent*> tempComponents;
	buildable->GetComponents(tempComponents);

	for (auto component : tempComponents.FilterByPredicate(
		     [&filter](UFGFactoryConnectionComponent* connection)
		     {
			     return connection->IsConnected() && filter(connection);
		     }
		     )
		)
	{
		if (inputComponents.find(component) == inputComponents.end() && component->GetDirection() == EFactoryConnectionDirection::FCD_INPUT)
		{
			inputComponents[component];
		}
		else if (outputComponents.find(component) == outputComponents.end() && component->GetDirection() == EFactoryConnectionDirection::FCD_OUTPUT)
		{
			outputComponents[component];
		}
	}
}

void AEfficiencyCheckerLogic2::getPipeConnectionComponents
(
	class AFGBuildable* buildable,
	TSet<class UFGPipeConnectionComponent*>& anyDirectionComponents,
	TSet<class UFGPipeConnectionComponent*>& inputComponents,
	TSet<class UFGPipeConnectionComponent*>& outputComponents,
	const std::function<bool (class UFGPipeConnectionComponent*)>& filter
)
{
	if (!IsValid(buildable))
	{
		return;
	}

	TArray<UFGPipeConnectionComponent*> tempComponents;
	buildable->GetComponents(tempComponents);

	for (auto component : tempComponents.FilterByPredicate(
		     [&filter](UFGPipeConnectionComponent* connection)
		     {
			     return IsValid(resolvePipeConnection(connection)) && filter(connection);
		     }
		     )
		)
	{
		// Junctions, wall/floor holes and the other passive pipeline attachments
		// are bidirectional graph nodes. Their Producer/Consumer metadata can be
		// temporarily asymmetric while networks are merged or rebuilt, especially
		// across long pipelines. Never let that metadata hide one arm of a T or a
		// floor connection from producer/consumer discovery. Pumps and valves keep
		// their dedicated two-port handling elsewhere.
		if (Cast<AFGBuildablePipelineAttachment>(buildable) &&
			!Cast<AFGBuildablePipelinePump>(buildable))
		{
			anyDirectionComponents.Add(component);
			continue;
		}

		// A neighbouring pump/valve must always be reachable from the pipe on
		// either side. Its native Producer/Consumer metadata describes simulated
		// flow direction, but must not prevent the checker from entering the actor
		// and crossing to its opposite port during graph discovery.
		UFGPipeConnectionComponent* connectedComponent = resolvePipeConnection(component);
		if (IsValid(connectedComponent) && Cast<AFGBuildablePipelinePump>(connectedComponent->GetOwner()))
		{
			anyDirectionComponents.Add(component);
			continue;
		}

		auto connectionType = component->GetPipeConnectionType();
		auto otherConnectionType = connectedComponent->GetPipeConnectionType();

		if (connectionType == EPipeConnectionType::PCT_ANY && otherConnectionType == EPipeConnectionType::PCT_ANY)
		{
			anyDirectionComponents.Add(component);
		}
		else if ((connectionType == EPipeConnectionType::PCT_ANY || connectionType == EPipeConnectionType::PCT_CONSUMER) &&
			(otherConnectionType == EPipeConnectionType::PCT_ANY || otherConnectionType == EPipeConnectionType::PCT_PRODUCER))
		{
			inputComponents.Add(component);
		}
		else if ((connectionType == EPipeConnectionType::PCT_ANY || connectionType == EPipeConnectionType::PCT_PRODUCER) &&
			(otherConnectionType == EPipeConnectionType::PCT_ANY || otherConnectionType == EPipeConnectionType::PCT_CONSUMER))
		{
			outputComponents.Add(component);
		}
	}
}

void AEfficiencyCheckerLogic2::handleUndergroundBeltsComponents
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableStorage* undergroundBelt,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents
)
{
	getFactoryConnectionComponents(undergroundBelt, inputComponents, outputComponents);

	FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);

	if (commonInfoSubsystem->IsUndergroundSplitterInput(undergroundBelt))
	{
		auto outputsProperty = CastField<FArrayProperty>(undergroundBelt->GetClass()->FindPropertyByName("Outputs"));
		if (!outputsProperty)
		{
			return;
		}

		FScriptArrayHelper arrayHelper(outputsProperty, outputsProperty->ContainerPtrToValuePtr<void>(undergroundBelt));
		auto arrayObjectProperty = CastField<FObjectProperty>(outputsProperty->Inner);

		for (auto x = 0; x < arrayHelper.Num(); x++)
		{
			void* ObjectContainer = arrayHelper.GetRawPtr(x);
			auto outputUndergroundBelt = Cast<AFGBuildableFactory>(arrayObjectProperty->GetObjectPropertyValue(ObjectContainer));

			if (outputUndergroundBelt)
			{
				collectSettings.GetSeenActors()[outputUndergroundBelt];
				collectSettings.GetConnected().Add(outputUndergroundBelt);

				getFactoryConnectionComponents(
					outputUndergroundBelt,
					inputComponents,
					outputComponents,
					[outputComponents](UFGFactoryConnectionComponent* connection)
					{
						return outputComponents.find(connection) == outputComponents.end() && connection->IsConnected() && connection->GetDirection() ==
							EFactoryConnectionDirection::FCD_OUTPUT;
						// Is output connection
					}
					);
			}
		}
	}
	else if (commonInfoSubsystem->IsUndergroundSplitterOutput(undergroundBelt))
	{
		for (auto inputUndergroundBelt : commonInfoSubsystem->allUndergroundInputBelts)
		{
			auto outputsProperty = CastField<FArrayProperty>(inputUndergroundBelt->GetClass()->FindPropertyByName("Outputs"));
			if (!outputsProperty)
			{
				continue;
			}

			FScriptArrayHelper arrayHelper(outputsProperty, outputsProperty->ContainerPtrToValuePtr<void>(inputUndergroundBelt));
			auto arrayObjectProperty = CastField<FObjectProperty>(outputsProperty->Inner);

			auto found = false;

			for (auto x = 0; !found && x < arrayHelper.Num(); x++)
			{
				void* ObjectContainer = arrayHelper.GetRawPtr(x);
				found = undergroundBelt == arrayObjectProperty->GetObjectPropertyValue(ObjectContainer);
			}

			if (!found)
			{
				continue;
			}

			addAllItemsToActor(collectSettings, inputUndergroundBelt);
			collectSettings.GetConnected().Add(inputUndergroundBelt);

			getFactoryConnectionComponents(
				inputUndergroundBelt,
				inputComponents,
				outputComponents,
				[outputComponents](UFGFactoryConnectionComponent* connection)
				{
					return outputComponents.find(connection) == outputComponents.end() && connection->IsConnected() && connection->GetDirection() ==
						EFactoryConnectionDirection::FCD_INPUT;
					// Is input connection
				}
				);
		}
	}
}

void AEfficiencyCheckerLogic2::handleContainerComponents
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildable* buildable,
	UFGInventoryComponent* inventory,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput,
	const std::function<bool (class UFGFactoryConnectionComponent*)>& filter
)
{
	getFactoryConnectionComponents(buildable, inputComponents, outputComponents, filter);

	TArray<FInventoryStack> stacks;

	inventory->GetInventoryStacks(stacks);

	for (const auto& stack : stacks)
	{
		if (!collectSettings.GetCurrentFilter().itemIsAllowed(commonInfoSubsystem, stack.Item.GetItemClass()))
		{
			continue;
		}

		if (collectForInput)
		{
			collectSettings.GetInjectedInput()[stack.Item.GetItemClass()];
		}
		else
		{
			collectSettings.GetRequiredOutput()[stack.Item.GetItemClass()];
		}
	}
}

void AEfficiencyCheckerLogic2::handleTrainPlatformCargoBelt
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableTrainPlatformCargo* trainPlatformCargo,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	handleContainerComponents(
		commonInfoSubsystem,
		trainPlatformCargo,
		trainPlatformCargo->GetInventory(),
		collectSettings,
		inputComponents,
		outputComponents,
		collectForInput
		);

	if (collectForInput)
	{
		collectSettings.GetSeenActors()[trainPlatformCargo];
	}
	else
	{
		addAllItemsToActor(collectSettings, trainPlatformCargo);
	}

	collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), trainPlatformCargo->GetCurrentItemTransferRate() * 60));

	auto trackId = trainPlatformCargo->GetTrackGraphID();

	auto railroadSubsystem = AFGRailroadSubsystem::Get(trainPlatformCargo->GetWorld());
	if (!IsValid(railroadSubsystem))
	{
		collectSettings.SetOverflow(true);
		return;
	}

	// Determine offsets from all the connected stations
	TSet<int32> stationOffsets;
	TSet<AFGBuildableRailroadStation*> destinationStations;

	UMarcioCommonLibsUtils::getTrainPlatformIndexes(trainPlatformCargo, stationOffsets, destinationStations);

	TArray<AFGTrain*> trains;
	railroadSubsystem->GetTrains(trackId, trains);

	for (auto train : trains)
	{
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating trains!"));

			collectSettings.SetOverflow(true);
			return;
		}

		if (!train->HasTimeTable())
		{
			continue;
		}

		if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		{
			if (!train->GetTrainName().IsEmpty())
			{
				EC_LOG_Display(
					*collectSettings.GetIndent(),
					TEXT("Train = "),
					*train->GetTrainName().ToString()
					);
			}
			else
			{
				EC_LOG_Display(
					*collectSettings.GetIndent(),
					TEXT("Anonymous Train")
					);
			}
		}

		// Get train stations
		auto timeTable = train->GetTimeTable();

		TArray<FTimeTableStop> stops;
		timeTable->GetStops(stops);

		bool stopAtStations = false;

		for (const auto& stop : stops)
		{
			if (collectSettings.GetTimeout() < time(NULL))
			{
				EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout iterating train stops!"));

				collectSettings.SetOverflow(true);
				return;
			}

			if (!stop.Station || !stop.Station->GetStation() || !destinationStations.Contains(stop.Station->GetStation()))
			{
				continue;
			}

			stopAtStations = true;

			break;
		}

		if (!stopAtStations)
		{
			continue;
		}

		for (const auto& stop : stops)
		{
			if (collectSettings.GetTimeout() < time(NULL))
			{
				EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout iterating train stops!"));

				collectSettings.SetOverflow(true);
				return;
			}

			if (!stop.Station || !stop.Station->GetStation())
			{
				continue;
			}

			EC_LOG_Display_Condition(
				*collectSettings.GetIndent(),
				TEXT("    Stop = "),
				*stop.Station->GetStationName().ToString()
				);

			for (auto index : stationOffsets)
			{
				auto platform = UMarcioCommonLibsUtils::getNthTrainPlatform(stop.Station->GetStation(), index);

				auto stopCargo = Cast<AFGBuildableTrainPlatformCargo>(platform);
				if (!stopCargo || stopCargo == trainPlatformCargo)
				{
					// Not a cargo or the same as the current one. Skip
					continue;
				}

				collectSettings.GetConnected().Add(stopCargo);

				if (collectForInput)
				{
					collectSettings.GetSeenActors()[stopCargo];
				}
				else
				{
					addAllItemsToActor(collectSettings, stopCargo);
				}

				getFactoryConnectionComponents(
					stopCargo,
					inputComponents,
					outputComponents,
					[stopCargo, collectForInput](UFGFactoryConnectionComponent* connection)
					{
						if (collectForInput)
						{
							// It is for input collection

							// When in loading mode, include all connections. Also include if it is a producer, regardless of loading mode
							return stopCargo->GetIsInLoadMode() || connection->GetDirection() == EFactoryConnectionDirection::FCD_OUTPUT;
						}
						else
						{
							// It is for output collection

							// When in unloading mode, include all connections. Also include if it is a consumer, regardless of loading mode
							return !stopCargo->GetIsInLoadMode() || connection->GetDirection() == EFactoryConnectionDirection::FCD_INPUT;
						}
					}
					);
			}
		}
	}
}

void AEfficiencyCheckerLogic2::handleTrainPlatformCargoPipe
(
	class AFGBuildableTrainPlatformCargo* trainPlatformCargo,
	class CollectSettings& collectSettings,
	TSet<class UFGPipeConnectionComponent*>& inputComponents,
	TSet<class UFGPipeConnectionComponent*>& outputComponents,
	bool collectForInput
)
{
	if (collectForInput)
	{
		collectSettings.GetSeenActors()[trainPlatformCargo];
	}
	else
	{
		addAllItemsToActor(collectSettings, trainPlatformCargo);
	}

	collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), trainPlatformCargo->GetCurrentItemTransferRate() * 60 / 1000));

	// Add all local pipes
	TSet<class UFGPipeConnectionComponent*> anyDirection;

	getPipeConnectionComponents(
		trainPlatformCargo,
		anyDirection,
		inputComponents,
		outputComponents
		);

	auto trackId = trainPlatformCargo->GetTrackGraphID();

	auto railroadSubsystem = AFGRailroadSubsystem::Get(trainPlatformCargo->GetWorld());
	if (!IsValid(railroadSubsystem))
	{
		collectSettings.SetOverflow(true);
		return;
	}

	// Determine offsets from all the connected stations
	TSet<int32> stationOffsets;
	TSet<AFGBuildableRailroadStation*> destinationStations;

	UMarcioCommonLibsUtils::getTrainPlatformIndexes(trainPlatformCargo, stationOffsets, destinationStations);

	TArray<AFGTrain*> trains;
	railroadSubsystem->GetTrains(trackId, trains);

	for (auto train : trains)
	{
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating trains!"));

			collectSettings.SetOverflow(true);
			return;
		}

		if (!train->HasTimeTable())
		{
			continue;
		}

		if (IS_EC_LOG_LEVEL(ELogVerbosity::Log))
		{
			if (!train->GetTrainName().IsEmpty())
			{
				EC_LOG_Display(
					/**getTimeStamp(),*/
					*collectSettings.GetIndent(),
					TEXT("Train = "),
					*train->GetTrainName().ToString()
					);
			}
			else
			{
				EC_LOG_Display(
					/**getTimeStamp(),*/
					*collectSettings.GetIndent(),
					TEXT("Anonymous Train")
					);
			}
		}

		// Get train stations
		auto timeTable = train->GetTimeTable();

		TArray<FTimeTableStop> stops;
		timeTable->GetStops(stops);

		bool stopAtStations = false;

		for (const auto& stop : stops)
		{
			if (collectSettings.GetTimeout() < time(NULL))
			{
				EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating train stops!"));

				collectSettings.SetOverflow(true);
				return;
			}

			if (!stop.Station || !stop.Station->GetStation() || !destinationStations.Contains(stop.Station->GetStation()))
			{
				continue;
			}

			stopAtStations = true;

			break;
		}

		if (!stopAtStations)
		{
			continue;
		}

		for (const auto& stop : stops)
		{
			if (collectSettings.GetTimeout() < time(NULL))
			{
				EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout iterating train stops!"));

				collectSettings.SetOverflow(true);
				return;
			}

			if (!stop.Station || !stop.Station->GetStation())
			{
				continue;
			}

			EC_LOG_Display_Condition(
				*collectSettings.GetIndent(),
				TEXT("    Stop = "),
				*stop.Station->GetStationName().ToString()
				);

			for (auto index : stationOffsets)
			{
				auto platform = UMarcioCommonLibsUtils::getNthTrainPlatform(stop.Station->GetStation(), index);

				auto stopCargo = Cast<AFGBuildableTrainPlatformCargo>(platform);
				if (!stopCargo || stopCargo == trainPlatformCargo)
				{
					// Not a cargo or the same as the current one. Skip
					continue;
				}

				collectSettings.GetConnected().Add(stopCargo);

				if (collectForInput)
				{
					collectSettings.GetSeenActors()[stopCargo];
				}
				else
				{
					addAllItemsToActor(collectSettings, stopCargo);
				}

				getPipeConnectionComponents(
					stopCargo,
					anyDirection,
					inputComponents,
					outputComponents,
					[stopCargo, collectForInput](UFGPipeConnectionComponent* connection)
					{
						if (collectForInput)
						{
							// It is for input collection

							// When in loading mode, include all connections. Also include if it is a producer, regardless of loading mode
							return stopCargo->GetIsInLoadMode() || connection->GetPipeConnectionType() == EPipeConnectionType::PCT_PRODUCER;
						}
						else
						{
							// It is for output collection

							// When in unloading mode, include all connections. Also include if it is a consumer, regardless of loading mode
							return !stopCargo->GetIsInLoadMode() || connection->GetPipeConnectionType() == EPipeConnectionType::PCT_CONSUMER;
						}
					}
					);
			}
		}
	}
}

void AEfficiencyCheckerLogic2::handleStorageTeleporter
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildable* storageTeleporter,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	// Find all others of the same type
	auto currentStorageID = FReflectionHelper::GetPropertyValue<FStrProperty>(storageTeleporter, TEXT("StorageID"));

	EC_LOG_Display_Condition(
		/**getTimeStamp(),*/
		*collectSettings.GetIndent(),
		TEXT("Collecting storage teleporters with StorageID = "),
		*currentStorageID
		);

	getFactoryConnectionComponents(storageTeleporter, inputComponents, outputComponents);

	FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);

	int teleporterIndex = 0;

	EC_LOG_Display_Condition(
		/**getTimeStamp(),*/
		*collectSettings.GetIndent(),
		TEXT("Checking "),
		commonInfoSubsystem->allTeleporters.Num(),
		TEXT(" storage teleporters")
		);

	for (auto testTeleporter : commonInfoSubsystem->allTeleporters)
	{
		teleporterIndex++;

		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating storage teleporters!"));

			collectSettings.SetOverflow(true);
			return;
		}

		if (!IsValid(testTeleporter))
		{
			EC_LOG_Display_Condition(
				/**getTimeStamp(),*/
				*collectSettings.GetIndent(),
				TEXT("    - "),
				teleporterIndex,
				TEXT(")    Storage Teleporter is invalid")
				);

			continue;
		}

		if (testTeleporter == storageTeleporter)
		{
			continue;
		}

		auto storageID = FReflectionHelper::GetPropertyValue<FStrProperty>(testTeleporter, TEXT("StorageID"));
		if (storageID != currentStorageID)
		{
			EC_LOG_Display_Condition(
				/**getTimeStamp(),*/
				*collectSettings.GetIndent(),
				TEXT("    - "),
				teleporterIndex,
				TEXT(")    Storage Teleporter has different StorageID: "),
				*storageID
				);

			continue;
		}

		if (collectForInput)
		{
			collectSettings.GetSeenActors()[testTeleporter];
		}
		else
		{
			addAllItemsToActor(collectSettings, testTeleporter);
		}
		collectSettings.GetConnected().Add(testTeleporter);

		getFactoryConnectionComponents(testTeleporter, inputComponents, outputComponents);
	}
}

void AEfficiencyCheckerLogic2::handleItemTeleport
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableFactory* itemTeleportNode,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	int64 currentFrequency = 0;
	if (!commonInfoSubsystem->TryGetItemTeleportFrequency(itemTeleportNode, currentFrequency))
	{
		EC_LOG_Error_Condition(
			*collectSettings.GetIndent(),
			*itemTeleportNode->GetName(),
			TEXT(" has no readable TeleportItem frequency")
			);
		return;
	}

	EC_LOG_Display_Condition(
		*collectSettings.GetIndent(),
		TEXT("Collecting TeleportItem frequency "),
		currentFrequency
		);

	// Keep only the physical side through which the traversal entered this node.
	// The opposite side is supplied by its remote peers below.
	std::map<UFGFactoryConnectionComponent*, FComponentFilter> localInputs, localOutputs;
	getFactoryConnectionComponents(itemTeleportNode, localInputs, localOutputs);
	if (collectForInput)
	{
		outputComponents.insert(localOutputs.begin(), localOutputs.end());
	}
	else
	{
		inputComponents.insert(localInputs.begin(), localInputs.end());
	}

	TArray<TWeakObjectPtr<AFGBuildableFactory>> remoteNodes;
	{
		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		const auto& registeredNodes = collectForInput
			? commonInfoSubsystem->allItemTeleportEmitters
			: commonInfoSubsystem->allItemTeleportReceivers;
		remoteNodes.Reserve(registeredNodes.Num());
		for (AFGBuildableFactory* registeredNode : registeredNodes)
		{
			remoteNodes.Add(registeredNode);
		}
	}

	for (const TWeakObjectPtr<AFGBuildableFactory>& remoteNodePtr : remoteNodes)
	{
		AFGBuildableFactory* remoteNode = remoteNodePtr.Get();
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating TeleportItem nodes!"));
			collectSettings.SetOverflow(true);
			return;
		}

		int64 remoteFrequency = 0;
		if (!IsValid(remoteNode) ||
			!commonInfoSubsystem->TryGetItemTeleportFrequency(remoteNode, remoteFrequency) ||
			remoteFrequency != currentFrequency)
		{
			continue;
		}

		std::map<UFGFactoryConnectionComponent*, FComponentFilter> remoteInputs, remoteOutputs;
		getFactoryConnectionComponents(remoteNode, remoteInputs, remoteOutputs);

		if (collectForInput)
		{
			// All matching emitters are independent upstream branches. The existing
			// branch combiner sums their real producer rates item by item.
			inputComponents.insert(remoteInputs.begin(), remoteInputs.end());
			collectSettings.GetSeenActors()[remoteNode];
		}
		else
		{
			outputComponents.insert(remoteOutputs.begin(), remoteOutputs.end());
			addAllItemsToActor(collectSettings, remoteNode);
		}

		collectSettings.GetConnected().Add(remoteNode);
	}
}

void AEfficiencyCheckerLogic2::handleFluidTeleport
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableFactory* fluidTeleportNode,
	CollectSettings& collectSettings,
	TSet<UFGPipeConnectionComponent*>& anyDirectionComponents,
	TSet<UFGPipeConnectionComponent*>& inputComponents,
	TSet<UFGPipeConnectionComponent*>& outputComponents,
	bool collectForInput
)
{
	if (!IsValid(commonInfoSubsystem) || !IsValid(fluidTeleportNode))
	{
		return;
	}

	int64 currentFrequency = 0;
	if (!commonInfoSubsystem->TryGetFluidTeleportFrequency(fluidTeleportNode, currentFrequency))
	{
		EC_LOG_Error_Condition(
			*collectSettings.GetIndent(),
			*fluidTeleportNode->GetName(),
			TEXT(" has no readable TeleportItem fluid frequency")
			);
		return;
	}

	EC_LOG_Display_Condition(
		*collectSettings.GetIndent(),
		TEXT("Collecting TeleportItem fluid frequency "),
		currentFrequency
		);

	// Preserve only the physical side of the local endpoint. The virtual
	// opposite side is rebuilt from every endpoint sharing this frequency.
	TSet<UFGPipeConnectionComponent*> localAny, localInputs, localOutputs;
	getPipeConnectionComponents(
		fluidTeleportNode,
		localAny,
		localInputs,
		localOutputs,
		[&collectSettings](UFGPipeConnectionComponent* connection)
		{
			return IsValid(resolveDirectPipeConnection(connection)) &&
				(collectSettings.GetSeenActors().size() == 1 ||
				 connection != collectSettings.GetConnector());
		}
		);

	if (collectForInput)
	{
		// A receiver is a producer for its local pipe network.
		outputComponents.Append(localOutputs);
		anyDirectionComponents.Append(localAny);
	}
	else
	{
		// A transmitter is a consumer for its local pipe network.
		inputComponents.Append(localInputs);
		anyDirectionComponents.Append(localAny);
	}

	TArray<TWeakObjectPtr<AFGBuildableFactory>> remoteNodes;
	{
		FScopeLock ScopeLock(&ACommonInfoSubsystem::mclCritical);
		const auto& registeredNodes = collectForInput
			? commonInfoSubsystem->allFluidTeleportEmitters
			: commonInfoSubsystem->allFluidTeleportReceivers;
		remoteNodes.Reserve(registeredNodes.Num());
		for (AFGBuildableFactory* registeredNode : registeredNodes)
		{
			remoteNodes.Add(registeredNode);
		}
	}

	for (const TWeakObjectPtr<AFGBuildableFactory>& remoteNodePtr : remoteNodes)
	{
		AFGBuildableFactory* remoteNode = remoteNodePtr.Get();
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating TeleportItem fluid nodes!"));
			collectSettings.SetOverflow(true);
			return;
		}

		int64 remoteFrequency = 0;
		if (!IsValid(remoteNode) ||
			!commonInfoSubsystem->TryGetFluidTeleportFrequency(remoteNode, remoteFrequency) ||
			remoteFrequency != currentFrequency)
		{
			continue;
		}

		TSet<UFGPipeConnectionComponent*> remoteAny, remoteInputs, remoteOutputs;
		getPipeConnectionComponents(
			remoteNode,
			remoteAny,
			remoteInputs,
			remoteOutputs,
			[](UFGPipeConnectionComponent* connection)
			{
				return IsValid(resolveDirectPipeConnection(connection));
			}
			);

		anyDirectionComponents.Append(remoteAny);
		if (collectForInput)
		{
			// Matching transmitters are independent upstream branches.
			inputComponents.Append(remoteInputs);
			collectSettings.GetSeenActors()[remoteNode];
		}
		else
		{
			// Matching receivers are independent downstream branches.
			outputComponents.Append(remoteOutputs);
			addAllItemsToActor(collectSettings, remoteNode);
		}
		collectSettings.GetConnected().Add(remoteNode);
	}
}

void AEfficiencyCheckerLogic2::handleModularLoadBalancerComponents
(
	AFGBuildableFactory* modularLoadBalancerGroupLeader,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	auto groupModulesArrayProperty = CastField<FArrayProperty>(modularLoadBalancerGroupLeader->GetClass()->FindPropertyByName(TEXT("mGroupModules")));
	if (!groupModulesArrayProperty)
	{
		return;
	}

	if (groupModulesArrayProperty)
	{
		FScriptArrayHelper arrayHelper(groupModulesArrayProperty, groupModulesArrayProperty->ContainerPtrToValuePtr<void>(modularLoadBalancerGroupLeader));

		auto arrayWeakObjectProperty = CastField<FWeakObjectProperty>(groupModulesArrayProperty->Inner);

		// TSet<TSubclassOf<UFGItemDescriptor>> definedItems;
		// TSet<UFGFactoryConnectionComponent*> overflowComponents;

		for (auto x = 0; x < arrayHelper.Num(); x++)
		{
			void* modularLoadBalancerObjectContainer = arrayHelper.GetRawPtr(x);
			auto modularLoadBalancer = Cast<AFGBuildableFactory>(arrayWeakObjectProperty->GetObjectPropertyValue(modularLoadBalancerObjectContainer));
			if (!modularLoadBalancer)
			{
				continue;
			}

			if (collectForInput)
			{
				collectSettings.GetSeenActors()[modularLoadBalancer];
			}
			else
			{
				addAllItemsToActor(collectSettings, modularLoadBalancer);
			}

			std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempOutputComponents;

			getFactoryConnectionComponents(modularLoadBalancer, inputComponents, tempOutputComponents);

			for (const auto& entry : tempOutputComponents)
			{
				outputComponents[entry.first] = entry.second;
			}

			auto filteredItemsProperty = CastField<FArrayProperty>(modularLoadBalancer->GetClass()->FindPropertyByName(TEXT("mFilteredItems")));
			auto loaderTypeProperty = CastField<FEnumProperty>(modularLoadBalancer->GetClass()->FindPropertyByName(TEXT("mLoaderType")));
			if (filteredItemsProperty && loaderTypeProperty)
			{
				const auto objReflection = UBlueprintReflectionLibrary::ReflectObject(modularLoadBalancer);
				const auto reflectedValue = objReflection.GetEnumProperty(FName(loaderTypeProperty->GetName()));
				auto currentValue = reflectedValue.GetCurrentValue();

				FScriptArrayHelper filteredItemsHelper(filteredItemsProperty, filteredItemsProperty->ContainerPtrToValuePtr<void>(modularLoadBalancer));

				auto filteredItemArrayObjectProperty = CastField<FObjectProperty>(filteredItemsProperty->Inner);

				TSet<TSubclassOf<UFGItemDescriptor>> filteredItems;

				for (auto x2 = 0; x2 < filteredItemsHelper.Num(); x2++)
				{
					void* itemObjectContainer = filteredItemsHelper.GetRawPtr(x2);
					auto item = Cast<UClass>(filteredItemArrayObjectProperty->GetObjectPropertyValue(itemObjectContainer));
					if (!item)
					{
						continue;
					}

					// definedItems.Add(item);
					filteredItems.Add(item);
				}

				switch (currentValue)
				{
				// case 1: // Overflow
				// 	for (const auto& component : tempOutputComponents)
				// 	{
				// 		overflowComponents.Add(component.first);
				// 	}
				// 	break;

				case 2: // Filter
				case 3: // Programmable
					for (const auto& component : tempOutputComponents)
					{
						outputComponents[component.first].allowedFiltered = true;
						outputComponents[component.first].allowedItems = filteredItems;
					}
					break;

				default:
					break;
				}
			}
		}

		// for (auto component : overflowComponents)
		// {
		// 	outputComponents[component].deniedFiltered = true;
		// 	outputComponents[component].deniedItems = definedItems;
		// }
	}
}

void AEfficiencyCheckerLogic2::handleSmartSplitterComponents
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableSplitterSmart* smartSplitter,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempInputComponents;
	std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempOutputComponents;

	getFactoryConnectionComponents(smartSplitter, tempInputComponents, tempOutputComponents);

	std::map<int, UFGFactoryConnectionComponent*> outputComponentsMapByIndex;

	for (const auto& entry : tempOutputComponents)
	{
		auto index = UMarcioCommonLibsUtils::getIndexFromName(entry.first->GetName()) - 1;
		if (index < 0)
		{
			continue;
		}

		outputComponentsMapByIndex[index] = entry.first;
	}

	// Already restricted. Restrict further
	for (int x = 0; x < smartSplitter->GetNumSortRules(); ++x)
	{
		auto rule = smartSplitter->GetSortRuleAt(x);

		if (outputComponentsMapByIndex.find(rule.OutputIndex) == outputComponentsMapByIndex.end())
		{
			// The connector is not connect or is not valid
			continue;
		}

		auto connection = outputComponentsMapByIndex[rule.OutputIndex];

		auto& componentFilter = tempOutputComponents[connection];

		componentFilter.allowedFiltered = true;
		componentFilter.allowedItems.Add(rule.ItemClass);

		EC_LOG_Display_Condition(
			/**getTimeStamp(),*/
			*collectSettings.GetIndent(),
			TEXT("Rule "),
			x,
			TEXT(" / output index = "),
			rule.OutputIndex,
			TEXT(" / item = "),
			*UFGItemDescriptor::GetItemName(rule.ItemClass).ToString(),
			TEXT(" / class = "),
			*GetPathNameSafe(rule.ItemClass),
			TEXT(" / connection = "),
			*GetNameSafe(connection)
			);
	}

	TSet<TSubclassOf<UFGItemDescriptor>> definedItems;

	// First pass
	for (auto& entry : tempOutputComponents)
	{
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating restricted items!"));

			collectSettings.SetOverflow(true);
			return;
		}

		if (!commonInfoSubsystem->noneItemDescriptors.Intersect(entry.second.allowedItems).IsEmpty())
		{
			// No item is valid. Empty it all
			entry.second.allowedItems.Empty();
		}
		else if (!commonInfoSubsystem->wildCardItemDescriptors.Intersect(entry.second.allowedItems).IsEmpty() ||
			!commonInfoSubsystem->overflowItemDescriptors.Intersect(entry.second.allowedItems).IsEmpty())
		{
			// Remove restrictions. Any item can flow through
			entry.second.allowedFiltered = false;
			entry.second.allowedItems.Empty();
		}
		else
		{
			definedItems.Append(entry.second.allowedItems);
		}
	}

	// Second pass
	for (auto& entry : tempOutputComponents)
	{
		if (collectSettings.GetTimeout() < time(NULL))
		{
			EC_LOG_Error_Condition(FUNCTIONSTR TEXT(": timeout while iterating restricted items!"));

			collectSettings.SetOverflow(true);
			return;
		}

		if (!commonInfoSubsystem->anyUndefinedItemDescriptors.Intersect(entry.second.allowedItems).IsEmpty())
		{
			entry.second.allowedFiltered = false;
			entry.second.allowedItems.Empty();
			entry.second.deniedFiltered = true;
			entry.second.deniedItems.Append(definedItems);
		}

		entry.second.allowedItems = entry.second.allowedItems
		                                 .Difference(commonInfoSubsystem->noneItemDescriptors)
		                                 .Difference(commonInfoSubsystem->wildCardItemDescriptors)
		                                 .Difference(commonInfoSubsystem->anyUndefinedItemDescriptors)
		                                 .Difference(commonInfoSubsystem->overflowItemDescriptors);

		entry.second.deniedItems = entry.second.deniedItems
		                                .Difference(commonInfoSubsystem->noneItemDescriptors)
		                                .Difference(commonInfoSubsystem->wildCardItemDescriptors)
		                                .Difference(commonInfoSubsystem->anyUndefinedItemDescriptors)
		                                .Difference(commonInfoSubsystem->overflowItemDescriptors);

		auto temp = FComponentFilter::combineFilters(entry.second, collectSettings.GetCurrentFilter());

		entry.second.allowedFiltered = temp.allowedFiltered;
		entry.second.allowedItems = temp.allowedItems;
		entry.second.deniedFiltered = temp.deniedFiltered;
		entry.second.deniedItems = temp.deniedItems;

		if (entry.first == collectSettings.GetConnector() && entry.second.allowedFiltered && entry.second.allowedItems.IsEmpty())
		{
			// Can't go further. Return
			return;
		}
	}

	// definedItems = definedItems.Difference(commonInfoSubsystem->noneItemDescriptors);

	auto allFiltered = std::find_if(
		tempOutputComponents.begin(),
		tempOutputComponents.end(),
		[](const auto& entry)
		{
			return !entry.second.allowedFiltered;
		}
		) == tempOutputComponents.end();

	for (auto& it : tempInputComponents)
	{
		if (definedItems.IsEmpty() ||
			!definedItems.Intersect(commonInfoSubsystem->anyUndefinedItemDescriptors).IsEmpty() ||
			!definedItems.Intersect(commonInfoSubsystem->wildCardItemDescriptors).IsEmpty() ||
			!definedItems.Intersect(commonInfoSubsystem->overflowItemDescriptors).IsEmpty())
		{
			// Allow anything to pass-through
			it.second.allowedFiltered = collectSettings.GetCurrentFilter().allowedFiltered;
			it.second.allowedItems = collectSettings.GetCurrentFilter().allowedItems;
			it.second.deniedFiltered = collectSettings.GetCurrentFilter().deniedFiltered;
			it.second.deniedItems = collectSettings.GetCurrentFilter().deniedItems;
		}
		else
		{
			it.second.allowedFiltered = allFiltered;

			if (it.second.allowedFiltered)
			{
				if (collectSettings.GetCurrentFilter().allowedFiltered)
				{
					it.second.allowedItems = collectSettings.GetCurrentFilter().allowedItems.Intersect(definedItems);
				}
				else
				{
					// With only explicitly filtered outputs, an unrestricted incoming
					// traversal must accept the union of those explicit descriptors.
					// Leaving this set empty means "allow nothing" and prematurely
					// stops the crawl before it reaches any producer, yielding a false
					// Injected Input of zero even while items physically pass through.
					it.second.allowedItems = definedItems;
				}

				if (it.second.allowedItems.IsEmpty())
				{
					continue;
				}
			}
		}

		inputComponents[it.first] = it.second;
	}

	for (const auto& entry : tempOutputComponents)
	{
		if (entry.second.allowedFiltered && entry.second.allowedItems.IsEmpty())
		{
			continue;
		}

		outputComponents[entry.first] = entry.second;
	}
}

void AEfficiencyCheckerLogic2::handleFluidIntegrant
(
	class IFGFluidIntegrantInterface* fluidIntegrant,
	class CollectSettings& collectSettings,
	TSet<class UFGPipeConnectionComponent*>& anyDirectionComponents,
	TSet<class UFGPipeConnectionComponent*>& inputComponents,
	TSet<class UFGPipeConnectionComponent*>& outputComponents
)
{
	auto fluidBuildable = Cast<AFGBuildable>(fluidIntegrant);
	if (!IsValid(fluidBuildable))
	{
		return;
	}

	auto pipePump = Cast<AFGBuildablePipelinePump>(fluidBuildable);
	const auto shouldCollectConnection = [&collectSettings](UFGPipeConnectionComponent* connection)
	{
		return IsValid(connection) && IsValid(resolvePipeConnection(connection)) &&
			(collectSettings.GetSeenActors().size() == 1 || connection != collectSettings.GetConnector());
	};

	if (pipePump)
	{
		// Pumps and valves are native two-port fluid integrants, but their
		// producer/consumer component types can vary with orientation and game
		// version. Treat them as a transparent two-port link for graph traversal.
		for (UFGPipeConnectionComponent* connection : fluidIntegrant->GetPipeConnections())
		{
			if (shouldCollectConnection(connection))
			{
				anyDirectionComponents.Add(connection);
			}
		}
	}
	else
	{
		getPipeConnectionComponents(
			fluidBuildable,
			anyDirectionComponents,
			inputComponents,
			outputComponents,
			shouldCollectConnection
			);
	}

	if (auto pipeline = Cast<AFGBuildablePipeline>(fluidBuildable))
	{
		collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), getPipeSpeed(pipeline)));
	}

	if (pipePump)
	{
		// GetFlowLimit already resolves the user's valve setting (-1 means fully
		// open) against the pump's native/default limit. This also avoids null
		// neighbour casts and division by a temporarily zero default limit.
		const float pumpThroughput = pipePump->GetFlowLimit() * 60.0f;
		if (FMath::IsFinite(pumpThroughput) && pumpThroughput >= 0.0f)
		{
			collectSettings.SetLimitedThroughput(
				FMath::Min(collectSettings.GetLimitedThroughput(),
					UFGBlueprintFunctionLibrary::RoundFloatWithPrecision(pumpThroughput, 4))
				);
		}
	}
}

void AEfficiencyCheckerLogic2::handleDroneStation
(
	ACommonInfoSubsystem* commonInfoSubsystem,
	AFGBuildableDroneStation* droneStation,
	CollectSettings& collectSettings,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& inputComponents,
	std::map<UFGFactoryConnectionComponent*, FComponentFilter>& outputComponents,
	bool collectForInput
)
{
	if (!IsValid(droneStation))
	{
		return;
	}

	AFGDroneStationInfo* DroneInfo = droneStation->GetInfo();
	if (!IsValid(DroneInfo))
	{
		return;
	}

	std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempInputComponents;
	std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempOutputComponents;

	getFactoryConnectionComponents(droneStation, tempInputComponents, tempOutputComponents);

	if (!collectForInput && collectSettings.GetConnector() == getComponentByIndex(tempInputComponents, 0))
	{
		// It is the fuel component
		auto activeFuelInfo = DroneInfo->GetActiveFuelInfo();

		// Find a valid fuel type
		auto droneFuelInfo = DroneInfo->GetDroneFuelInformation().FindByPredicate(
			[&collectSettings](const auto& fuelType)
			{
				return collectSettings.GetInjectedInput().find(fuelType.FuelItemDescriptor) != collectSettings.GetInjectedInput().end();
			}
			);

		if (droneFuelInfo)
		{
			if (activeFuelInfo.FuelItemDescriptor == droneFuelInfo->FuelItemDescriptor)
			{
				// Get estimated fuel consumption
				collectSettings.GetRequiredOutput()[droneFuelInfo->FuelItemDescriptor] += activeFuelInfo.EstimatedFuelCostRate;
			}
			else
			{
				// Get estimated fuel consumption
				collectSettings.GetRequiredOutput()[droneFuelInfo->FuelItemDescriptor] += droneFuelInfo->EstimatedFuelCostRate;
			}
		}

		addAllItemsToActor(collectSettings, droneStation);
	}
	else
	{
		TArray<AFGDroneStationInfo*> connectedStations;

		auto pairedStation = DroneInfo->GetPairedStation();
		if (pairedStation)
		{
			connectedStations.Add(pairedStation);
		}
		else
		{
			connectedStations = DroneInfo->GetConnectedStations();
		}

		float limitedThroughput = 0;

		if (collectForInput)
		{
			if (pairedStation)
			{
				limitedThroughput = DroneInfo->GetAverageIncomingItemRate();
			}

			for (const auto& it : tempOutputComponents)
			{
				outputComponents[it.first];
			}

			collectSettings.GetSeenActors()[droneStation];
		}
		else
		{
			if (pairedStation)
			{
				limitedThroughput = DroneInfo->GetAverageOutgoingItemRate();
			}

			auto input = getComponentByIndex(tempInputComponents, 1);

			if (input)
			{
				inputComponents[input];
			}

			addAllItemsToActor(collectSettings, droneStation);
		}

		for (auto connectedStation : connectedStations)
		{
			if (collectForInput)
			{
				if (!pairedStation)
				{
					limitedThroughput = connectedStation->GetAverageOutgoingItemRate();
				}

				std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempInputComponents2;
				std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempOutputComponents2;

				getFactoryConnectionComponents(connectedStation->GetStation(), tempInputComponents2, tempOutputComponents2);

				auto input = getComponentByIndex(tempInputComponents2, 1);

				if (input)
				{
					inputComponents[input];
				}

				collectSettings.GetSeenActors()[connectedStation];
			}
			else
			{
				if (!pairedStation)
				{
					limitedThroughput = connectedStation->GetAverageIncomingItemRate();
				}

				std::map<UFGFactoryConnectionComponent*, FComponentFilter> tempInputComponents2;

				getFactoryConnectionComponents(connectedStation->GetStation(), tempInputComponents2, outputComponents);

				addAllItemsToActor(collectSettings, connectedStation);
			}
		}

		collectSettings.SetLimitedThroughput(FMath::Min(collectSettings.GetLimitedThroughput(), limitedThroughput));
	}
}

UFGFactoryConnectionComponent* AEfficiencyCheckerLogic2::getComponentByIndex(std::map<UFGFactoryConnectionComponent*, FComponentFilter> componentsMap, int index)
{
	for (const auto& entry : componentsMap)
	{
		if (index >= 0 && UMarcioCommonLibsUtils::getIndexFromName(entry.first->GetName()) == index)
		{
			return entry.first;
		}
	}

	return nullptr;
}

void AEfficiencyCheckerLogic2::addAllItemsToActor
(
	CollectSettings& collectSettings,
	AActor* actor
)
{
	// Ensure the actor exists, even with an empty list
	TSet<TSubclassOf<UFGItemDescriptor>>& itemsSet = collectSettings.GetSeenActors()[actor];

	for (auto item : collectSettings.GetInjectedInput())
	{
		itemsSet.Add(item.first);
	}
}


#ifndef OPTIMIZE
UE_ENABLE_OPTIMIZATION_SHIP
#endif
