#include "TeleportEfficiencySubsystem.h"
#include "TeleportEfficiencyPanelActor.h"

#include <ctime>
#include <map>

#include "Buildables/FGBuildable.h"
#include "Buildables/FGBuildableFactory.h"
#include "Components/StaticMeshComponent.h"
#include "Components/WidgetComponent.h"
#include "EfficiencyCheckerBuilding.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "FGFactoryConnectionComponent.h"
#include "FGLadderComponent.h"
#include "FGPipeConnectionComponent.h"
#include "FGSchematicManager.h"
#include "FGSchematic.h"
#include "Logic/CollectSettings.h"
#include "Logic/EfficiencyCheckerLogic2.h"
#include "Logic/MachineStatusIncludeType.h"
#include "Materials/MaterialInterface.h"
#include "Subsystems/CommonInfoSubsystem.h"
#include "FGBuildableSubsystem.h"
#include "Components/Border.h"
#include "Components/EditableTextBox.h"
#include "Components/TextBlock.h"
#include "Components/Widget.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"

namespace
{
	constexpr double RegistryRefreshInterval = 2.0;
	constexpr double UnlockRefreshInterval = 0.5;
	// The registry can contain thousands of endpoints. Distance tests are cheap,
	// but constructing world-space UMG widgets is not, especially while a client
	// is still receiving its pawn and nearby buildables.
	constexpr int32 PanelBindingsPerTick = 32;
	constexpr int32 PanelEndpointsCreatedPerTick = 2;
	constexpr double PanelStartupGraceSeconds = 3.0;
	constexpr float PanelCreationDistance = 15000.0f;
	constexpr float PanelDestructionDistance = 17500.0f;
	constexpr float ComparisonTolerance = 0.01f;
	constexpr float ItemPanelSurfaceOffset = 2.0f;
	// StorageContainerMk1_static.fbx spans X=-249.29..249.14 cm. The checker
	// belongs on these long-side faces; collision bounds are intentionally wider
	// and must not be used to choose the placement axis.
	constexpr float ItemContainerHalfWidth = 249.3f;
	constexpr float ItemContainerCentreHeight = 212.5f;
	// The ladder centres are 655 cm from the actor origin, while the tank skin
	// in the four display sectors is 580 cm from it.
	constexpr float FluidPanelInsetFromLadder = 75.0f;
	// Keep the fluid panel just clear of the tank skin to avoid z-fighting.
	constexpr float FluidPanelSurfaceOffset = 5.0f;
	constexpr float FluidFallbackPanelRadius = 580.0f;
	constexpr float FluidPanelDrawWidth = 500.0f;
	constexpr float FluidPanelForwardAdjustment = 12.0f;
	constexpr float FluidBuildingCentreHeight = 600.0f;
	using FFactoryMap = std::map<UFGFactoryConnectionComponent*, FComponentFilter>;

	TSubclassOf<UFGSchematic> LoadSchematic(const TCHAR* Path)
	{
		return LoadClass<UFGSchematic>(nullptr, Path);
	}

	float NormaliseLimit(const float Value, const float Fallback)
	{
		if (!FMath::IsFinite(Value) || Value >= TNumericLimits<float>::Max() / 2.0f)
		{
			return FMath::Max(0.0f, Fallback);
		}
		return FMath::Max(0.0f, Value);
	}

	FText RateText(const float Value)
	{
		FNumberFormattingOptions Options;
		Options.MinimumFractionalDigits = 0;
		Options.MaximumFractionalDigits = 2;
		Options.UseGrouping = false;
		return FText::AsNumber(FMath::Max(0.0f, Value), &Options);
	}

	template<typename TWidget>
	TWidget* FindWidget(UUserWidget* UserWidget, const TCHAR* Name)
	{
		return UserWidget && UserWidget->WidgetTree
			? Cast<TWidget>(UserWidget->WidgetTree->FindWidget(FName(Name)))
			: nullptr;
	}

	void SetVisibility(UUserWidget* UserWidget, const TCHAR* Name, const ESlateVisibility Visibility)
	{
		if (UWidget* Widget = FindWidget<UWidget>(UserWidget, Name))
		{
			Widget->SetVisibility(Visibility);
		}
	}

	void SetText(UUserWidget* UserWidget, const TCHAR* Name, const FText& Text)
	{
		if (UTextBlock* TextBlock = FindWidget<UTextBlock>(UserWidget, Name))
		{
			TextBlock->SetText(Text);
		}
	}

	void SetBorderMaterial(UUserWidget* UserWidget, const TCHAR* Name, UMaterialInterface* Material)
	{
		if (UBorder* Border = FindWidget<UBorder>(UserWidget, Name))
		{
			Border->SetBrushFromMaterial(Material);
		}
	}

	FBox LocalBounds(const AFGBuildable* Buildable)
	{
		const FBox WorldBounds = Buildable->GetCachedBounds();
		const FTransform ActorTransform = Buildable->GetActorTransform();
		FBox Result(EForceInit::ForceInit);
		for (int32 Corner = 0; Corner < 8; ++Corner)
		{
			const FVector WorldCorner(
				(Corner & 1) ? WorldBounds.Max.X : WorldBounds.Min.X,
				(Corner & 2) ? WorldBounds.Max.Y : WorldBounds.Min.Y,
				(Corner & 4) ? WorldBounds.Max.Z : WorldBounds.Min.Z);
			Result += ActorTransform.InverseTransformPosition(WorldCorner);
		}
		return Result;
	}

FRotator FacingRotation(const FVector& OutwardNormal)
{
	return FRotationMatrix::MakeFromXZ(OutwardNormal.GetSafeNormal(), FVector::UpVector).Rotator();
}

struct FConvexCylinderWidgetGeometry
{
	float ArcAngleDegrees = -10.0f;
	FVector RelativeScale = FVector::OneVector;
};

FConvexCylinderWidgetGeometry MakeConvexCylinderWidgetGeometry(
	const float DrawWidth,
	const float CylinderRadius)
{
	const double SafeDrawWidth = FMath::Max(static_cast<double>(DrawWidth), 1.0);
	const double Radius = FMath::Max(static_cast<double>(CylinderRadius), 1.0);
	const double DesiredArcRadians = SafeDrawWidth / Radius;

	// UE 5.6 derives the cylinder segment count from the signed arc angle.
	// Large negative arcs therefore render zero segments. Keep a small negative
	// render arc and restore the intended tank curvature with positive scaling.
	constexpr double MaxNegativeArcRadians = PI / 18.0; // 10 degrees
	const double RenderArcRadians = FMath::Min(DesiredArcRadians, MaxNegativeArcRadians);
	const double RenderRadius = SafeDrawWidth / RenderArcRadians;
	const double DesiredChord = 2.0 * Radius * FMath::Sin(DesiredArcRadians * 0.5);
	const double RenderChord = 2.0 * RenderRadius * FMath::Sin(RenderArcRadians * 0.5);
	const double DesiredSagitta = Radius * (1.0 - FMath::Cos(DesiredArcRadians * 0.5));
	const double RenderSagitta = RenderRadius * (1.0 - FMath::Cos(RenderArcRadians * 0.5));

	FConvexCylinderWidgetGeometry Result;
	Result.ArcAngleDegrees = -static_cast<float>(FMath::RadiansToDegrees(RenderArcRadians));
	Result.RelativeScale = FVector(
		RenderSagitta > 1.e-6 ? DesiredSagitta / RenderSagitta : 1.0,
		RenderChord > 1.e-6 ? DesiredChord / RenderChord : 1.0,
		1.0);
	return Result;
}

float ConvexCylinderComponentRadius(
	const float DrawWidth,
	const float CylinderRadius,
	const float SurfaceOffset)
{
	const double Radius = FMath::Max(static_cast<double>(CylinderRadius), 1.0);
	const double ArcRadians = FMath::Max(static_cast<double>(DrawWidth), 1.0) / Radius;
	return static_cast<float>(Radius * FMath::Cos(ArcRadians * 0.5) + SurfaceOffset);
}

	UWidgetComponent* CreatePanel(
		AFGBuildableFactory* Endpoint,
		UClass* WidgetClass,
		const FVector& RelativeLocation,
		const FVector& OutwardNormal,
		const int32 Index,
		const float CylinderRadius = 0.0f)
	{
		if (!IsValid(Endpoint) || !WidgetClass || !Endpoint->GetRootComponent() || !Endpoint->GetWorld())
		{
			return nullptr;
		}

		FActorSpawnParameters Params;
		Params.ObjectFlags |= RF_Transient;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		AECMTeleportEfficiencyPanelActor* PanelActor =
			Endpoint->GetWorld()->SpawnActor<AECMTeleportEfficiencyPanelActor>(Params);
		if (!IsValid(PanelActor)) return nullptr;
		PanelActor->AttachToActor(Endpoint, FAttachmentTransformRules::SnapToTargetNotIncludingScale);
		PanelActor->SetActorRelativeLocation(RelativeLocation);
		PanelActor->SetActorRelativeRotation(FacingRotation(OutwardNormal));
		UWidgetComponent* PanelComponent = PanelActor->GetPanelComponent();
	if (IsValid(PanelComponent) && CylinderRadius > 0.0f)
	{
		PanelComponent->SetGeometryMode(EWidgetGeometryMode::Cylinder);
		const FConvexCylinderWidgetGeometry CylinderGeometry =
			MakeConvexCylinderWidgetGeometry(
				PanelComponent->GetDrawSize().X,
				CylinderRadius);
		PanelComponent->SetCylinderArcAngle(CylinderGeometry.ArcAngleDegrees);
		PanelComponent->SetTwoSided(true);
		PanelComponent->SetCastShadow(false);
		PanelComponent->SetRelativeScale3D(CylinderGeometry.RelativeScale);
	}
		PanelActor->Initialize(Endpoint, WidgetClass);
		return PanelComponent;
	}

	void DestroyPanel(UWidgetComponent* Panel)
	{
		if (!IsValid(Panel)) return;
		if (AECMTeleportEfficiencyPanelActor* PanelActor =
			Cast<AECMTeleportEfficiencyPanelActor>(Panel->GetOwner()))
		{
			PanelActor->Destroy();
		}
		else
		{
			Panel->DestroyComponent();
		}
	}

	bool IsItemTeleportBuilding(const AActor* Endpoint)
	{
		if (!IsValid(Endpoint))
		{
			return false;
		}

		static const UClass* ItemSenderClass = LoadClass<AActor>(nullptr,
			TEXT("/teleportitem/buildteleport.buildteleport_C"));
		static const UClass* ItemReceiverClass = LoadClass<AActor>(nullptr,
			TEXT("/teleportitem/receiver.receiver_C"));
		return (ItemSenderClass && Endpoint->IsA(ItemSenderClass)) ||
			(ItemReceiverClass && Endpoint->IsA(ItemReceiverClass));
	}

	bool UsesItemPanelLayout(
		AFGBuildableFactory* Endpoint,
		const ETeleportEfficiencyDomain Domain)
	{
		if (!IsValid(Endpoint) ||
			Domain == ETeleportEfficiencyDomain::Item ||
			IsItemTeleportBuilding(Endpoint))
		{
			return true;
		}

		TInlineComponentArray<UFGPipeConnectionComponent*> PipeConnections(Endpoint);
		TInlineComponentArray<UFGLadderComponent*> Ladders(Endpoint);
		return PipeConnections.IsEmpty() && Ladders.IsEmpty();
	}

	void ApplyItemPanelPlacement(
		AFGBuildableFactory* Endpoint,
		const TArray<TWeakObjectPtr<UWidgetComponent>>& Panels)
	{
		if (!IsValid(Endpoint) || Panels.Num() != 2)
		{
			return;
		}

		const FVector Normal = FVector::XAxisVector;
		const FVector BodyCenter(0.0f, 0.0f, ItemContainerCentreHeight);
		for (int32 Index = 0; Index < Panels.Num(); ++Index)
		{
			UWidgetComponent* Panel = Panels[Index].Get();
			AECMTeleportEfficiencyPanelActor* PanelActor = IsValid(Panel)
				? Cast<AECMTeleportEfficiencyPanelActor>(Panel->GetOwner())
				: nullptr;
			if (!IsValid(PanelActor))
			{
				continue;
			}

			const float Side = Index == 0 ? -1.0f : 1.0f;
			const FVector Outward = Normal * Side;
			PanelActor->SetActorRelativeLocation(
				BodyCenter + Outward * (ItemContainerHalfWidth + ItemPanelSurfaceOffset));
			PanelActor->SetActorRelativeRotation(FacingRotation(Outward));
		}
	}

	bool TryGetLocalViewLocation(UWorld* World, FVector& OutLocation)
	{
		if (!IsValid(World))
		{
			return false;
		}

		for (FConstPlayerControllerIterator It = World->GetPlayerControllerIterator(); It; ++It)
		{
			APlayerController* Controller = It->Get();
			if (!IsValid(Controller) || !Controller->IsLocalController() ||
				!IsValid(Controller->GetPawn()))
			{
				continue;
			}
			OutLocation = Controller->GetPawn()->GetActorLocation();
			return true;
		}
		return false;
	}

	UFGFactoryConnectionComponent* SelectFactoryConnector(
		AFGBuildableFactory* Endpoint,
		const bool WantOutput)
	{
		FFactoryMap Inputs;
		FFactoryMap Outputs;
		AEfficiencyCheckerLogic2::getFactoryConnectionComponents(Endpoint, Inputs, Outputs);
		FFactoryMap& Preferred = WantOutput ? Outputs : Inputs;
		if (!Preferred.empty())
		{
			return Preferred.begin()->first;
		}
		FFactoryMap& Fallback = WantOutput ? Inputs : Outputs;
		return Fallback.empty() ? nullptr : Fallback.begin()->first;
	}

	bool HasDirectPipeLink(UFGPipeConnectionComponent* Connection)
	{
		return IsValid(Connection) && Connection->IsConnected() &&
			IsValid(Connection->GetPipeConnection());
	}

	void GetPipeConnectorSets(
		AFGBuildableFactory* Endpoint,
		TSet<UFGPipeConnectionComponent*>& Any,
		TSet<UFGPipeConnectionComponent*>& Inputs,
		TSet<UFGPipeConnectionComponent*>& Outputs)
	{
		AEfficiencyCheckerLogic2::getPipeConnectionComponents(
			Endpoint, Any, Inputs, Outputs,
			[](UFGPipeConnectionComponent* Connection) { return IsValid(Connection); });
	}

	UFGPipeConnectionComponent* PickPipeConnector(
		const TSet<UFGPipeConnectionComponent*>& Connections,
		const bool RequireDirect)
	{
		UFGPipeConnectionComponent* Best = nullptr;
		for (UFGPipeConnectionComponent* Connection : Connections)
		{
			if (!IsValid(Connection) || (RequireDirect && !HasDirectPipeLink(Connection)))
			{
				continue;
			}
			if (!Best || Connection->GetPathName().Compare(Best->GetPathName()) < 0)
			{
				Best = Connection;
			}
		}
		return Best;
	}

	UFGPipeConnectionComponent* SelectPipeConnector(
		AFGBuildableFactory* Endpoint,
		const bool WantOutput)
	{
		TSet<UFGPipeConnectionComponent*> Any;
		TSet<UFGPipeConnectionComponent*> Inputs;
		TSet<UFGPipeConnectionComponent*> Outputs;
		GetPipeConnectorSets(Endpoint, Any, Inputs, Outputs);
		const TSet<UFGPipeConnectionComponent*>& Preferred = WantOutput ? Outputs : Inputs;
		const TSet<UFGPipeConnectionComponent*>& Fallback = WantOutput ? Inputs : Outputs;

		// A fluid teleport endpoint exposes eight pipe ports. Always prefer a
		// simulation-owned direct link, irrespective of TSet iteration order. A
		// geometrically recovered link is only a last-resort graph candidate.
		if (UFGPipeConnectionComponent* Connection = PickPipeConnector(Preferred, true))
		{
			return Connection;
		}
		if (UFGPipeConnectionComponent* Connection = PickPipeConnector(Any, true))
		{
			return Connection;
		}
		if (UFGPipeConnectionComponent* Connection = PickPipeConnector(Fallback, true))
		{
			return Connection;
		}
		if (UFGPipeConnectionComponent* Connection = PickPipeConnector(Preferred, false))
		{
			return Connection;
		}
		if (UFGPipeConnectionComponent* Connection = PickPipeConnector(Any, false))
		{
			return Connection;
		}
		return PickPipeConnector(Fallback, false);
	}

	struct FPipeEndpointState
	{
		bool HasDirect = false;
		bool HasRecoverable = false;
	};

	FPipeEndpointState GetPipeEndpointState(AFGBuildableFactory* Endpoint)
	{
		FPipeEndpointState Result;
		bool ReportsConnectionWithoutPointer = false;
		TInlineComponentArray<UFGPipeConnectionComponent*> Components(Endpoint);
		for (UFGPipeConnectionComponent* Connection : Components)
		{
			if (HasDirectPipeLink(Connection))
			{
				Result.HasDirect = true;
			}
			else
			{
				ReportsConnectionWithoutPointer |= IsValid(Connection) && Connection->IsConnected();
			}
		}

		TSet<UFGPipeConnectionComponent*> Any;
		TSet<UFGPipeConnectionComponent*> Inputs;
		TSet<UFGPipeConnectionComponent*> Outputs;
		GetPipeConnectorSets(Endpoint, Any, Inputs, Outputs);
		auto ContainsRecovered = [](const TSet<UFGPipeConnectionComponent*>& Connections)
		{
			for (UFGPipeConnectionComponent* Connection : Connections)
			{
				if (IsValid(Connection) && !HasDirectPipeLink(Connection)) return true;
			}
			return false;
		};
		Result.HasRecoverable = ReportsConnectionWithoutPointer ||
			ContainsRecovered(Any) || ContainsRecovered(Inputs) || ContainsRecovered(Outputs);
		return Result;
	}

	UFGConnectionComponent* ResolveConnected(UFGConnectionComponent* Connection)
	{
		if (UFGFactoryConnectionComponent* Factory = Cast<UFGFactoryConnectionComponent>(Connection))
		{
			return Factory->IsConnected() ? Factory->GetConnection() : nullptr;
		}
		if (UFGPipeConnectionComponent* Pipe = Cast<UFGPipeConnectionComponent>(Connection))
		{
			return Pipe->IsConnected() ? Pipe->GetConnection() : nullptr;
		}
		return nullptr;
	}

	EResourceForm ResolveFluidForm(
		const TArray<TWeakObjectPtr<AFGBuildableFactory>>& Emitters,
		const TArray<TWeakObjectPtr<AFGBuildableFactory>>& Receivers,
		TSubclassOf<UFGItemDescriptor>& OutDescriptor)
	{
		for (const auto& Collection : { Emitters, Receivers })
		{
			for (const TWeakObjectPtr<AFGBuildableFactory>& WeakEndpoint : Collection)
			{
				AFGBuildableFactory* Endpoint = WeakEndpoint.Get();
				if (!Endpoint)
				{
					continue;
				}
				TInlineComponentArray<UFGPipeConnectionComponent*> Connections(Endpoint);
				for (UFGPipeConnectionComponent* Connection : Connections)
				{
					if (Connection && Connection->GetFluidDescriptor())
					{
						OutDescriptor = Connection->GetFluidDescriptor();
						return UFGItemDescriptor::GetForm(OutDescriptor);
					}
				}
			}
		}
		return EResourceForm::RF_LIQUID;
	}
}

bool UECMTeleportEfficiencySubsystem::ShouldCreateSubsystem(UObject* Outer) const
{
	const UWorld* World = Cast<UWorld>(Outer);
	return World && World->IsGameWorld();
}

void UECMTeleportEfficiencySubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	Super::Initialize(Collection);
	MainCheckerSchematic = LoadSchematic(
		TEXT("/EfficiencyCheckerMod/Schematics/Schem_EfficiencyChecker.Schem_EfficiencyChecker_C"));
	HandToolCheckerSchematic = LoadSchematic(
		TEXT("/EfficiencyCheckerMod/Schematics/Schem_EfficiencyChecker_HandTool.Schem_EfficiencyChecker_HandTool_C"));
	NextRegistryRefreshSeconds = 0.0;
	NextUnlockRefreshSeconds = 0.0;
	PanelActivationSeconds = -1.0;
	CachedCheckerFeatureUnlocked = false;
	WasUnlocked = false;
}

void UECMTeleportEfficiencySubsystem::Deinitialize()
{
	DestroyAllPanels();
	Replicator = nullptr;
	FrequencyWork.Empty();
	RequestedRevisions.Empty();
	MainCheckerSchematic = nullptr;
	HandToolCheckerSchematic = nullptr;
	CachedCheckerFeatureUnlocked = false;
	Super::Deinitialize();
}

bool UECMTeleportEfficiencySubsystem::IsCheckerFeatureUnlocked() const
{
	UWorld* World = GetWorld();
	AFGSchematicManager* Manager = IsValid(World)
		? AFGSchematicManager::Get(World)
		: nullptr;
	if (!IsValid(Manager))
	{
		return false;
	}

	const UClass* MainClass = MainCheckerSchematic.Get();
	const UClass* HandToolClass = HandToolCheckerSchematic.Get();
	return (IsValid(MainClass) && Manager->IsSchematicPurchased(MainCheckerSchematic)) ||
		(IsValid(HandToolClass) && Manager->IsSchematicPurchased(HandToolCheckerSchematic));
}

void UECMTeleportEfficiencySubsystem::ResolveReplicator()
{
	if (IsValid(Replicator))
	{
		return;
	}

	for (TActorIterator<AECMTeleportEfficiencyReplicator> It(GetWorld()); It; ++It)
	{
		Replicator = *It;
		return;
	}

	if (GetWorld()->GetNetMode() != NM_Client)
	{
		FActorSpawnParameters Params;
		Params.ObjectFlags |= RF_Transient;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		Replicator = GetWorld()->SpawnActor<AECMTeleportEfficiencyReplicator>(Params);
	}
}

void UECMTeleportEfficiencySubsystem::RefreshRegistry()
{
	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(Common))
	{
		return;
	}

	TArray<TWeakObjectPtr<AFGBuildableFactory>> ItemEmitters;
	TArray<TWeakObjectPtr<AFGBuildableFactory>> ItemReceivers;
	TArray<TWeakObjectPtr<AFGBuildableFactory>> FluidEmitters;
	TArray<TWeakObjectPtr<AFGBuildableFactory>> FluidReceivers;
	{
		FScopeLock Lock(&ACommonInfoSubsystem::mclCritical);
		for (AFGBuildableFactory* Endpoint : Common->allItemTeleportEmitters) ItemEmitters.Add(Endpoint);
		for (AFGBuildableFactory* Endpoint : Common->allItemTeleportReceivers) ItemReceivers.Add(Endpoint);
		for (AFGBuildableFactory* Endpoint : Common->allFluidTeleportEmitters) FluidEmitters.Add(Endpoint);
		for (AFGBuildableFactory* Endpoint : Common->allFluidTeleportReceivers) FluidReceivers.Add(Endpoint);
	}

	TSet<uint64> LiveFrequencyKeys;
	TSet<TWeakObjectPtr<AFGBuildableFactory>> LiveEndpoints;
	TMap<TWeakObjectPtr<AFGBuildableFactory>, int32> ExistingBindingByEndpoint;
	for (int32 Index = 0; Index < PanelBindings.Num(); ++Index)
	{
		if (PanelBindings[Index].Endpoint.IsValid())
		{
			ExistingBindingByEndpoint.Add(PanelBindings[Index].Endpoint, Index);
		}
	}
	const bool NeedsLocalPanels = GetWorld()->GetNetMode() != NM_DedicatedServer;
	auto AddEndpoint = [Common, &LiveFrequencyKeys, &LiveEndpoints,
		&ExistingBindingByEndpoint, NeedsLocalPanels, this](
		const TWeakObjectPtr<AFGBuildableFactory>& WeakEndpoint,
		const ETeleportEfficiencyDomain Domain)
	{
		AFGBuildableFactory* Endpoint = WeakEndpoint.Get();
		int64 Frequency = 0;
		const bool HasFrequency = Domain == ETeleportEfficiencyDomain::Item
			? Common->TryGetItemTeleportFrequency(Endpoint, Frequency)
			: Common->TryGetFluidTeleportFrequency(Endpoint, Frequency);
		if (!IsValid(Endpoint) || !HasFrequency)
		{
			return;
		}

		LiveEndpoints.Add(Endpoint);
		LiveFrequencyKeys.Add(AECMTeleportEfficiencyReplicator::MakeKey(Domain, Frequency));
		if (!NeedsLocalPanels)
		{
			return;
		}

		// Some endpoints can briefly appear in both CommonInfo registries while
		// they are being refreshed. Item placement must win in that case;
		// otherwise the item building incorrectly receives the fluid-tank layout.
		ETeleportEfficiencyDomain PanelDomain = Domain;
		int64 PanelFrequency = Frequency;
		int64 ItemFrequency = 0;
		if (Common->TryGetItemTeleportFrequency(Endpoint, ItemFrequency))
		{
			PanelDomain = ETeleportEfficiencyDomain::Item;
			PanelFrequency = ItemFrequency;
		}

		FECMTeleportPanelBinding* Binding = nullptr;
		if (const int32* ExistingIndex = ExistingBindingByEndpoint.Find(Endpoint))
		{
			Binding = &PanelBindings[*ExistingIndex];
		}
		else
		{
			Binding = &PanelBindings.AddDefaulted_GetRef();
			Binding->Endpoint = Endpoint;
			ExistingBindingByEndpoint.Add(Endpoint, PanelBindings.Num() - 1);
		}
		if (Binding->Domain != PanelDomain && !Binding->Panels.IsEmpty())
		{
			for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : Binding->Panels)
			{
				if (UWidgetComponent* Panel = WeakPanel.Get()) DestroyPanel(Panel);
			}
			Binding->Panels.Empty();
		}
		Binding->Domain = PanelDomain;
		Binding->Frequency = PanelFrequency;
	};

	for (const auto& Endpoint : ItemEmitters) AddEndpoint(Endpoint, ETeleportEfficiencyDomain::Item);
	for (const auto& Endpoint : ItemReceivers) AddEndpoint(Endpoint, ETeleportEfficiencyDomain::Item);
	for (const auto& Endpoint : FluidEmitters) AddEndpoint(Endpoint, ETeleportEfficiencyDomain::Fluid);
	for (const auto& Endpoint : FluidReceivers) AddEndpoint(Endpoint, ETeleportEfficiencyDomain::Fluid);

	for (int32 Index = PanelBindings.Num() - 1; Index >= 0; --Index)
	{
		if (!LiveEndpoints.Contains(PanelBindings[Index].Endpoint))
		{
			for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : PanelBindings[Index].Panels)
			{
				if (UWidgetComponent* Panel = WeakPanel.Get()) DestroyPanel(Panel);
			}
			PanelBindings.RemoveAtSwap(Index);
		}
	}

	if (FrequencyWorkIndex >= FrequencyWork.Num())
	{
		FrequencyWork.Empty();
		for (const uint64 Key : LiveFrequencyKeys)
		{
			FFrequencyWork& Work = FrequencyWork.AddDefaulted_GetRef();
			Work.Domain = (Key >> 63) != 0
				? ETeleportEfficiencyDomain::Fluid
				: ETeleportEfficiencyDomain::Item;
			Work.Frequency = static_cast<int64>(Key & 0x7fffffffffffffffULL);
		}
		FrequencyWorkIndex = 0;
	}

	if (IsValid(Replicator) && Replicator->HasAuthority())
	{
		Replicator->RemoveSnapshotsNotIn(LiveFrequencyKeys);
		for (auto It = RequestedRevisions.CreateIterator(); It; ++It)
		{
			if (!LiveFrequencyKeys.Contains(It.Key()))
			{
				It.RemoveCurrent();
			}
		}
	}
}

bool UECMTeleportEfficiencySubsystem::CalculateFrequency(
	const FFrequencyWork& Work,
	FTeleportEfficiencySnapshot& OutSnapshot) const
{
	FTeleportEfficiencySnapshot& Result = OutSnapshot;
	Result = FTeleportEfficiencySnapshot();
	Result.Domain = Work.Domain;
	Result.Frequency = Work.Frequency;
	Result.ResourceForm = Work.Domain == ETeleportEfficiencyDomain::Item
		? EResourceForm::RF_SOLID
		: EResourceForm::RF_LIQUID;
	const uint64 FrequencyKey = AECMTeleportEfficiencyReplicator::MakeKey(
		Work.Domain, Work.Frequency);
	if (IsValid(Replicator))
	{
		if (const FTeleportEfficiencySnapshot* Previous =
			Replicator->FindSnapshot(Work.Domain, Work.Frequency))
		{
			Result.MachineStatusIncludeType = Previous->MachineStatusIncludeType;
			Result.CalculationRevision = Previous->CalculationRevision;
		}
	}
	if (const uint32* RequestedRevision = RequestedRevisions.Find(FrequencyKey))
	{
		Result.CalculationRevision = FMath::Max(
			Result.CalculationRevision, *RequestedRevision);
	}
	if (Work.Frequency == 0)
	{
		// Frequency zero is an intentionally disabled compatibility channel.
		// Keep it manageable in the UI, but never report physical networks as
		// active teleport production or consumption.
		return true;
	}

	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(Common))
	{
		Result.Overflow = true;
		return true;
	}

	TArray<TWeakObjectPtr<AFGBuildableFactory>> Emitters;
	TArray<TWeakObjectPtr<AFGBuildableFactory>> Receivers;
	{
		FScopeLock Lock(&ACommonInfoSubsystem::mclCritical);
		const auto& SourceEmitters = Work.Domain == ETeleportEfficiencyDomain::Item
			? Common->allItemTeleportEmitters : Common->allFluidTeleportEmitters;
		const auto& SourceReceivers = Work.Domain == ETeleportEfficiencyDomain::Item
			? Common->allItemTeleportReceivers : Common->allFluidTeleportReceivers;
		for (AFGBuildableFactory* Endpoint : SourceEmitters)
		{
			int64 Frequency = 0;
			const bool Match = Work.Domain == ETeleportEfficiencyDomain::Item
				? Common->TryGetItemTeleportFrequency(Endpoint, Frequency)
				: Common->TryGetFluidTeleportFrequency(Endpoint, Frequency);
			if (Match && Frequency == Work.Frequency) Emitters.Add(Endpoint);
		}
		for (AFGBuildableFactory* Endpoint : SourceReceivers)
		{
			int64 Frequency = 0;
			const bool Match = Work.Domain == ETeleportEfficiencyDomain::Item
				? Common->TryGetItemTeleportFrequency(Endpoint, Frequency)
				: Common->TryGetFluidTeleportFrequency(Endpoint, Frequency);
			if (Match && Frequency == Work.Frequency) Receivers.Add(Endpoint);
		}
	}

	TSubclassOf<UFGItemDescriptor> FluidDescriptor;
	if (Work.Domain == ETeleportEfficiencyDomain::Fluid)
	{
		Result.ResourceForm = ResolveFluidForm(Emitters, Receivers, FluidDescriptor);

		// A teleport frequency with no physically connected pipe on either side
		// must publish an explicit zero snapshot. This prevents the last valid
		// production/consumption values from surviving after every pipe is removed.
		bool HasPhysicalPipe = false;
		bool HasRecoverablePipe = false;
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakEmitter : Emitters)
		{
			AFGBuildableFactory* Emitter = WeakEmitter.Get();
			if (!IsValid(Emitter)) continue;
			const FPipeEndpointState State = GetPipeEndpointState(Emitter);
			HasPhysicalPipe |= State.HasDirect;
			HasRecoverablePipe |= State.HasRecoverable;
		}
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakReceiver : Receivers)
		{
			AFGBuildableFactory* Receiver = WeakReceiver.Get();
			if (!IsValid(Receiver)) continue;
			const FPipeEndpointState State = GetPipeEndpointState(Receiver);
			HasPhysicalPipe |= State.HasDirect;
			HasRecoverablePipe |= State.HasRecoverable;
		}
		if (HasRecoverablePipe)
		{
			// A geometrically snapped link, or IsConnected without a valid native
			// pointer, means the pipe subsystem is still rebuilding/replicating its
			// topology. Keep the last good panel values and retry on the next work
			// cycle instead of replacing them with a false zero snapshot.
			return false;
		}
		if (!HasPhysicalPipe)
		{
			return true;
		}
	}

	auto Prepare = [this, &Result, FluidDescriptor](CollectSettings& Settings)
	{
		Settings.SetResourceForm(Result.ResourceForm);
		Settings.SetBuildableSubsystem(AFGBuildableSubsystem::Get(GetWorld()));
		Settings.SetMachineStatusIncludeType(Result.MachineStatusIncludeType);
		Settings.SetLimitedThroughput(TNumericLimits<float>::Max());
		Settings.SetTimeout(time(nullptr) + 8);
		if (FluidDescriptor)
		{
			Settings.GetCurrentFilter().allowedFiltered = true;
			Settings.GetCurrentFilter().allowedItems.Add(FluidDescriptor);
		}
	};

	CollectSettings InputSettings;
	Prepare(InputSettings);
	UFGConnectionComponent* InputStart = nullptr;
	if (Work.Domain == ETeleportEfficiencyDomain::Item && !Receivers.IsEmpty())
	{
		AFGBuildableFactory* Receiver = Receivers[0].Get();
		InputStart = static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Receiver, true));
	}
	else if (Work.Domain == ETeleportEfficiencyDomain::Fluid)
	{
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakReceiver : Receivers)
		{
			UFGPipeConnectionComponent* Candidate = SelectPipeConnector(WeakReceiver.Get(), true);
			if (ResolveConnected(Candidate))
			{
				InputStart = Candidate;
				break;
			}
		}
	}
	if (InputStart)
	{
		InputSettings.SetConnector(InputStart);
		AEfficiencyCheckerLogic2::collectInput(Common, InputSettings);
		Result.InjectedInput = InputSettings.GetInjectedInputTotal();
		Result.Overflow |= InputSettings.GetOverflow();
	}
	else
	{
		// A frequency may temporarily contain only transmitters while the player is
		// building it. Walk every physical transmitter input independently so the
		// production panel is already meaningful before a receiver exists.
		float CombinedLimit = 0.0f;
		auto SharedSeenActors = InputSettings.GetSeenActors();
		auto SharedConnectedActors = InputSettings.GetConnected();
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakEmitter : Emitters)
		{
			AFGBuildableFactory* Emitter = WeakEmitter.Get();
			TArray<UFGConnectionComponent*> LocalStarts;
			if (Work.Domain == ETeleportEfficiencyDomain::Item)
			{
				LocalStarts.Add(SelectFactoryConnector(Emitter, false));
			}
			else
			{
				// Start on the transmitter actor itself. The generic fluid-integrant
				// walker then fans out through all eight physical input ports in one
				// coherent graph. Starting independently on the external pipe side
				// could make a T/floor junction seen by the first branch hide producers
				// that were only reachable from a later branch.
				UFGPipeConnectionComponent* PipeStart = SelectPipeConnector(Emitter, false);
				if (HasDirectPipeLink(PipeStart))
				{
					LocalStarts.Add(PipeStart);
				}
			}

			for (UFGConnectionComponent* LocalStart : LocalStarts)
			{
				UFGConnectionComponent* BranchStart = Work.Domain == ETeleportEfficiencyDomain::Fluid
					? LocalStart : ResolveConnected(LocalStart);
				if (!BranchStart) continue;

				CollectSettings Branch;
				Prepare(Branch);
				Branch.SetSeenActorsPtr(&SharedSeenActors);
				Branch.SetConnectedPtr(&SharedConnectedActors);
				Branch.SetConnector(BranchStart);
				AEfficiencyCheckerLogic2::collectInput(Common, Branch);
				for (const auto& Entry : Branch.GetInjectedInput())
				{
					InputSettings.GetInjectedInput()[Entry.first] += Entry.second;
				}
				CombinedLimit += NormaliseLimit(Branch.GetLimitedThroughput(), Branch.GetInjectedInputTotal());
				Result.Overflow |= Branch.GetOverflow();
			}
		}
		InputSettings.SetLimitedThroughput(CombinedLimit);
		Result.InjectedInput = InputSettings.GetInjectedInputTotal();
	}

	CollectSettings OutputSettings;
	Prepare(OutputSettings);
	OutputSettings.SetInjectedInput(InputSettings.GetInjectedInput());
	UFGConnectionComponent* OutputStart = nullptr;
	if (Work.Domain == ETeleportEfficiencyDomain::Item && !Emitters.IsEmpty())
	{
		AFGBuildableFactory* Emitter = Emitters[0].Get();
		OutputStart = static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Emitter, false));
	}
	else if (Work.Domain == ETeleportEfficiencyDomain::Fluid)
	{
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakEmitter : Emitters)
		{
			UFGPipeConnectionComponent* Candidate = SelectPipeConnector(WeakEmitter.Get(), false);
			if (ResolveConnected(Candidate))
			{
				OutputStart = Candidate;
				break;
			}
		}
	}
	if (OutputStart && !Result.Overflow)
	{
		OutputSettings.SetConnector(OutputStart);
		AEfficiencyCheckerLogic2::collectOutput(Common, OutputSettings);
		Result.RequiredOutput = OutputSettings.GetRequiredOutputTotal();
		Result.Overflow |= OutputSettings.GetOverflow();
	}
	else if (!Result.Overflow)
	{
		// Symmetric construction-time fallback for a frequency containing only
		// receivers. Each receiver output is an independent downstream branch.
		float CombinedLimit = 0.0f;
		auto SharedSeenActors = OutputSettings.GetSeenActors();
		auto SharedConnectedActors = OutputSettings.GetConnected();
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakReceiver : Receivers)
		{
			AFGBuildableFactory* Receiver = WeakReceiver.Get();
			TArray<UFGConnectionComponent*> LocalStarts;
			if (Work.Domain == ETeleportEfficiencyDomain::Item)
			{
				LocalStarts.Add(SelectFactoryConnector(Receiver, true));
			}
			else
			{
				// Symmetric consumption-only path for a frequency containing receivers
				// without a transmitter: enter the receiver actor once and let the
				// integrant walker discover every local output branch.
				UFGPipeConnectionComponent* PipeStart = SelectPipeConnector(Receiver, true);
				if (HasDirectPipeLink(PipeStart))
				{
					LocalStarts.Add(PipeStart);
				}
			}

			for (UFGConnectionComponent* LocalStart : LocalStarts)
			{
				UFGConnectionComponent* BranchStart = Work.Domain == ETeleportEfficiencyDomain::Fluid
					? LocalStart : ResolveConnected(LocalStart);
				if (!BranchStart) continue;

				CollectSettings Branch;
				Prepare(Branch);
				Branch.SetSeenActorsPtr(&SharedSeenActors);
				Branch.SetConnectedPtr(&SharedConnectedActors);
				Branch.SetInjectedInput(InputSettings.GetInjectedInput());
				Branch.SetConnector(BranchStart);
				AEfficiencyCheckerLogic2::collectOutput(Common, Branch);
				for (const auto& Entry : Branch.GetRequiredOutput())
				{
					OutputSettings.GetRequiredOutput()[Entry.first] += Entry.second;
				}
				CombinedLimit += NormaliseLimit(Branch.GetLimitedThroughput(), Branch.GetRequiredOutputTotal());
				Result.Overflow |= Branch.GetOverflow();
			}
		}
		OutputSettings.SetLimitedThroughput(CombinedLimit);
		Result.RequiredOutput = OutputSettings.GetRequiredOutputTotal();
	}

	// Keep the independently accumulated limits used when a frequency currently
	// has endpoints on only one side. Previously those valid branch limits were
	// written into the settings and then discarded solely because InputStart or
	// OutputStart was null, making the displayed throughput depend on placement
	// order and sometimes fall back to the wrong side.
	const bool HasInputNetwork = InputStart != nullptr || !Emitters.IsEmpty();
	const bool HasOutputNetwork = OutputStart != nullptr || !Receivers.IsEmpty();
	const float InputLimit = HasInputNetwork
		? NormaliseLimit(InputSettings.GetLimitedThroughput(), Result.InjectedInput)
		: 0.0f;
	const float OutputLimit = HasOutputNetwork
		? NormaliseLimit(OutputSettings.GetLimitedThroughput(), Result.RequiredOutput)
		: 0.0f;
	if (InputLimit > 0.0f && OutputLimit > 0.0f)
	{
		Result.LimitedThroughput = FMath::Min(InputLimit, OutputLimit);
	}
	else
	{
		Result.LimitedThroughput = FMath::Max(InputLimit, OutputLimit);
	}
	return true;
}

void UECMTeleportEfficiencySubsystem::ProcessOneFrequency()
{
	if (!IsValid(Replicator) || !Replicator->HasAuthority() ||
		FrequencyWorkIndex >= FrequencyWork.Num())
	{
		return;
	}
	FTeleportEfficiencySnapshot Snapshot;
	const FFrequencyWork& Work = FrequencyWork[FrequencyWorkIndex++];
	if (CalculateFrequency(Work, Snapshot))
	{
		Replicator->UpsertSnapshot(Snapshot);
		const uint64 Key = AECMTeleportEfficiencyReplicator::MakeKey(
			Snapshot.Domain, Snapshot.Frequency);
		if (const uint32* RequestedRevision = RequestedRevisions.Find(Key);
			RequestedRevision && *RequestedRevision <= Snapshot.CalculationRevision)
		{
			RequestedRevisions.Remove(Key);
		}
	}
}

void UECMTeleportEfficiencySubsystem::EnsurePanels(FECMTeleportPanelBinding& Binding)
{
	AFGBuildableFactory* Endpoint = Binding.Endpoint.Get();
	if (!IsValid(Endpoint) || !Binding.Panels.IsEmpty() || GetWorld()->GetNetMode() == NM_DedicatedServer)
	{
		return;
	}

	UClass* WidgetClass = LoadClass<UUserWidget>(nullptr,
		TEXT("/EfficiencyCheckerMod/Widgets/Widget_ProductionInfoPanel.Widget_ProductionInfoPanel_C"));
	if (!WidgetClass)
	{
		return;
	}

	const FBox Bounds = LocalBounds(Endpoint);
	const FVector Center = Bounds.GetCenter();
	const FVector Extent = Bounds.GetExtent();
	if (UsesItemPanelLayout(Endpoint, Binding.Domain))
	{
		// The FBX is 10.27 m along local Y and 4.98 m along local X. Place the
		// checker on the X faces directly, independently of collision bounds.
		const FVector Normal = FVector::XAxisVector;
		const FVector BodyCenter(0.0f, 0.0f, ItemContainerCentreHeight);
		for (int32 Side = -1; Side <= 1; Side += 2)
		{
			const FVector Outward = Normal * static_cast<float>(Side);
			const FVector Location = BodyCenter + Outward *
				(ItemContainerHalfWidth + ItemPanelSurfaceOffset);
			if (UWidgetComponent* Panel = CreatePanel(
				Endpoint, WidgetClass, Location, Outward, Binding.Panels.Num()))
			{
				Binding.Panels.Add(Panel);
			}
		}
		return;
	}

	FVector LadderDirection = FVector::ZeroVector;
	float LadderRadius = 0.0f;
	float PanelHeight = FluidBuildingCentreHeight;
	TInlineComponentArray<UFGLadderComponent*> Ladders(Endpoint);
	for (UFGLadderComponent* Ladder : Ladders)
	{
		if (!IsValid(Ladder)) continue;
		const FVector LocalLadder = Endpoint->GetActorTransform().InverseTransformPosition(
			Ladder->Bounds.Origin);
		const FVector LadderOffset(LocalLadder.X, LocalLadder.Y, 0.0f);
		LadderDirection = LadderOffset.GetSafeNormal();
		LadderRadius = LadderOffset.Size();
		PanelHeight = LocalLadder.Z;
		if (!LadderDirection.IsNearlyZero()) break;
	}

	// Older assets may expose only their ladder decoration, so preserve a mesh
	// fallback for compatibility with saves made before the ladder component.
	TInlineComponentArray<UStaticMeshComponent*> Meshes(Endpoint);
	for (UStaticMeshComponent* Mesh : Meshes)
	{
		if (LadderDirection.IsNearlyZero() && Mesh &&
			Mesh->GetName().Contains(TEXT("Ladder"), ESearchCase::IgnoreCase))
		{
			const FVector LocalLadder = Endpoint->GetActorTransform().InverseTransformPosition(
				Mesh->Bounds.Origin);
			const FVector LadderOffset(LocalLadder.X, LocalLadder.Y, 0.0f);
			LadderDirection = LadderOffset.GetSafeNormal();
			LadderRadius = LadderOffset.Size();
			PanelHeight = LocalLadder.Z;
			if (!LadderDirection.IsNearlyZero()) break;
		}
	}
	if (LadderDirection.IsNearlyZero())
	{
		LadderDirection = Extent.X >= Extent.Y ? FVector::YAxisVector : FVector::XAxisVector;
	}
	const float PanelRadius = LadderRadius > FluidPanelInsetFromLadder
		? LadderRadius - FluidPanelInsetFromLadder
		: FluidFallbackPanelRadius;
	// Start from the apothem-aligned position and keep the fluid checker at its
	// independently tuned distance from the tank.
	const float PanelComponentRadius = ConvexCylinderComponentRadius(
		FluidPanelDrawWidth, PanelRadius, FluidPanelSurfaceOffset) +
		FluidPanelForwardAdjustment;
	// Use the ladder as the cardinal reference, then place four checker panels
	// halfway between ladders and pipe banks. This is the same free band used
	// by TeleportItem's frequency and icon displays.
	for (int32 Sector = 0; Sector < 4; ++Sector)
	{
		const FVector Outward = LadderDirection.RotateAngleAxis(
			45.0f + 90.0f * static_cast<float>(Sector), FVector::UpVector).GetSafeNormal();
		const FVector Location = FVector(0.0f, 0.0f, PanelHeight) +
			Outward * PanelComponentRadius;
		if (UWidgetComponent* Panel = CreatePanel(
			Endpoint, WidgetClass, Location, Outward, Binding.Panels.Num(), PanelRadius))
		{
			Binding.Panels.Add(Panel);
		}
	}
}

bool UECMTeleportEfficiencySubsystem::TryGetEndpointSnapshot(
	const UObject* Endpoint,
	FTeleportEfficiencySnapshot& OutSnapshot) const
{
	const AActor* EndpointActor = Cast<AActor>(Endpoint);
	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(EndpointActor) || !IsValid(Common) || !IsValid(Replicator))
	{
		return false;
	}

	int64 Frequency = 0;
	ETeleportEfficiencyDomain Domain = ETeleportEfficiencyDomain::Item;
	if (!Common->TryGetItemTeleportFrequency(const_cast<AActor*>(EndpointActor), Frequency))
	{
		Domain = ETeleportEfficiencyDomain::Fluid;
		if (!Common->TryGetFluidTeleportFrequency(const_cast<AActor*>(EndpointActor), Frequency))
		{
			return false;
		}
	}

	if (const FTeleportEfficiencySnapshot* Snapshot = Replicator->FindSnapshot(Domain, Frequency))
	{
		OutSnapshot = *Snapshot;
		return true;
	}
	return false;
}

bool UECMTeleportEfficiencySubsystem::ResolveEndpointWork(
	const UObject* Endpoint,
	FFrequencyWork& OutWork) const
{
	const AActor* EndpointActor = Cast<AActor>(Endpoint);
	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(EndpointActor) || !IsValid(Common))
	{
		return false;
	}

	OutWork = FFrequencyWork();
	if (!Common->TryGetItemTeleportFrequency(
		const_cast<AActor*>(EndpointActor), OutWork.Frequency))
	{
		OutWork.Domain = ETeleportEfficiencyDomain::Fluid;
		if (!Common->TryGetFluidTeleportFrequency(
			const_cast<AActor*>(EndpointActor), OutWork.Frequency))
		{
			return false;
		}
	}
	return true;
}

bool UECMTeleportEfficiencySubsystem::PromoteFrequencyWork(
	const FFrequencyWork& Requested)
{
	// Promote an already pending calculation, otherwise insert one at the cursor.
	// ProcessOneFrequency still performs at most one expensive graph crawl per tick.
	for (int32 Index = FrequencyWorkIndex; Index < FrequencyWork.Num(); ++Index)
	{
		if (FrequencyWork[Index].Domain == Requested.Domain &&
			FrequencyWork[Index].Frequency == Requested.Frequency)
		{
			FrequencyWork.Swap(Index, FrequencyWorkIndex);
			return true;
		}
	}
	FrequencyWork.Insert(Requested, FrequencyWorkIndex);
	return true;
}

bool UECMTeleportEfficiencySubsystem::RequestEndpointRecalculation(const UObject* Endpoint)
{
	const AActor* EndpointActor = Cast<AActor>(Endpoint);
	FFrequencyWork Requested;
	if (!IsValid(EndpointActor) || !EndpointActor->HasAuthority() ||
		!ResolveEndpointWork(Endpoint, Requested))
	{
		return false;
	}

	const uint64 Key = AECMTeleportEfficiencyReplicator::MakeKey(
		Requested.Domain, Requested.Frequency);
	uint32 BaseRevision = RequestedRevisions.FindRef(Key);
	if (IsValid(Replicator))
	{
		if (const FTeleportEfficiencySnapshot* Existing =
			Replicator->FindSnapshot(Requested.Domain, Requested.Frequency))
		{
			BaseRevision = FMath::Max(BaseRevision, Existing->CalculationRevision);
		}
	}
	RequestedRevisions.Add(Key,
		BaseRevision == MAX_uint32 ? 1u : BaseRevision + 1u);
	return PromoteFrequencyWork(Requested);
}

bool UECMTeleportEfficiencySubsystem::SetEndpointMachineStatusIncludeType(
	const UObject* Endpoint,
	const int32 IncludeType)
{
	const AActor* EndpointActor = Cast<AActor>(Endpoint);
	const int32 ValidMask =
		TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All);
	FFrequencyWork Work;
	if (!IsValid(EndpointActor) || !EndpointActor->HasAuthority() ||
		(IncludeType & ~ValidMask) != 0 || !ResolveEndpointWork(Endpoint, Work))
	{
		return false;
	}

	ResolveReplicator();
	if (!IsValid(Replicator) || !Replicator->HasAuthority() ||
		!Replicator->SetMachineStatusIncludeType(
			Work.Domain, Work.Frequency, IncludeType))
	{
		return false;
	}
	return RequestEndpointRecalculation(Endpoint);
}

void UECMTeleportEfficiencySubsystem::UpdatePanel(
	UWidgetComponent* Panel,
	const FTeleportEfficiencySnapshot* Snapshot) const
{
	if (!IsValid(Panel))
	{
		return;
	}
	Panel->InitWidget();
	UUserWidget* Widget = Panel->GetUserWidgetObject();
	if (!Widget)
	{
		return;
	}

	SetVisibility(Widget, TEXT("gridMain"), ESlateVisibility::HitTestInvisible);
	SetVisibility(Widget, TEXT("lblCalculating"), ESlateVisibility::Collapsed);
	SetVisibility(Widget, TEXT("lblCompatibility"), ESlateVisibility::Collapsed);
	SetVisibility(Widget, TEXT("txtInputValue"), ESlateVisibility::Collapsed);
	SetVisibility(Widget, TEXT("txtOutputValue"), ESlateVisibility::Collapsed);
	// This widget instance represents an entire teleport frequency. A physical
	// throughput limit is not meaningful here, so collapse only the middle row
	// on attached panels; regular Efficiency Checker buildings stay unchanged.
	SetVisibility(Widget, TEXT("brdThroughput"), ESlateVisibility::Collapsed);
	SetVisibility(Widget, TEXT("Spacer_61"), ESlateVisibility::Collapsed);

	const bool IsFluid = Snapshot && Snapshot->ResourceForm != EResourceForm::RF_SOLID;
	const FText Unit = IsFluid ? FText::FromString(TEXT("m³/min")) : FText::FromString(TEXT("items/min"));
	SetText(Widget, TEXT("TextBlock_79"), Unit);
	SetText(Widget, TEXT("TextBlock_87"), Unit);

	const float Input = Snapshot ? Snapshot->InjectedInput : 0.0f;
	const float Output = Snapshot ? Snapshot->RequiredOutput : 0.0f;
	SetText(Widget, TEXT("lblInputValue"), Snapshot ? RateText(Input) : FText::FromString(TEXT("--")));
	SetText(Widget, TEXT("lblOutputValue"), Snapshot ? RateText(Output) : FText::FromString(TEXT("--")));

	UMaterialInterface* Green = LoadObject<UMaterialInterface>(nullptr,
		TEXT("/EfficiencyCheckerMod/Materials/MI_Round_Green.MI_Round_Green"));
	UMaterialInterface* Red = LoadObject<UMaterialInterface>(nullptr,
		TEXT("/EfficiencyCheckerMod/Materials/MI_Round_Red.MI_Round_Red"));
	UMaterialInterface* Neutral = LoadObject<UMaterialInterface>(nullptr,
		TEXT("/EfficiencyCheckerMod/Materials/MI_Round_Transparent.MI_Round_Transparent"));
	const bool HasDemand = Snapshot && !Snapshot->Overflow && Output > ComparisonTolerance;
	SetBorderMaterial(Widget, TEXT("brdInput"), HasDemand
		? (Input + ComparisonTolerance >= Output ? Green : Red) : Neutral);
	SetBorderMaterial(Widget, TEXT("brdOutput"), HasDemand
		? (Input + ComparisonTolerance >= Output ? Green : Red)
		: Neutral);
}

void UECMTeleportEfficiencySubsystem::RefreshPanelsBatch()
{
	if (PanelBindings.IsEmpty())
	{
		PanelRefreshIndex = 0;
		return;
	}

	FVector LocalViewLocation;
	if (!TryGetLocalViewLocation(GetWorld(), LocalViewLocation))
	{
		PanelActivationSeconds = -1.0;
		return;
	}

	const double Now = GetWorld()->GetTimeSeconds();
	if (PanelActivationSeconds < 0.0)
	{
		// Give actor discovery and possession priority. The panels are purely
		// informational and do not need to compete with the initial join.
		PanelActivationSeconds = Now + PanelStartupGraceSeconds;
		return;
	}
	if (Now < PanelActivationSeconds)
	{
		return;
	}

	int32 RemainingCreationBudget = PanelEndpointsCreatedPerTick;
	for (int32 Count = 0; Count < PanelBindingsPerTick && !PanelBindings.IsEmpty(); ++Count)
	{
		if (PanelRefreshIndex >= PanelBindings.Num()) PanelRefreshIndex = 0;
		FECMTeleportPanelBinding& Binding = PanelBindings[PanelRefreshIndex++];
		AFGBuildableFactory* Endpoint = Binding.Endpoint.Get();
		if (!IsValid(Endpoint))
		{
			continue;
		}

		Binding.Panels.RemoveAll(
			[](const TWeakObjectPtr<UWidgetComponent>& Panel)
			{
				return !Panel.IsValid();
			});

		const bool UseItemLayout = UsesItemPanelLayout(Endpoint, Binding.Domain);
		if (UseItemLayout && !Binding.Panels.IsEmpty() && Binding.Panels.Num() != 2)
		{
			for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : Binding.Panels)
			{
				if (UWidgetComponent* Panel = WeakPanel.Get()) DestroyPanel(Panel);
			}
			Binding.Panels.Empty();
		}

		const float DistanceSquared = FVector::DistSquared(
			LocalViewLocation, Endpoint->GetActorLocation());
		if (DistanceSquared > FMath::Square(PanelDestructionDistance))
		{
			for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : Binding.Panels)
			{
				if (UWidgetComponent* Panel = WeakPanel.Get()) DestroyPanel(Panel);
			}
			Binding.Panels.Empty();
			continue;
		}

		if (Binding.Panels.IsEmpty())
		{
			if (DistanceSquared > FMath::Square(PanelCreationDistance) ||
				RemainingCreationBudget <= 0)
			{
				continue;
			}
			EnsurePanels(Binding);
			--RemainingCreationBudget;
		}
		if (UseItemLayout)
		{
			ApplyItemPanelPlacement(Endpoint, Binding.Panels);
		}

		const FTeleportEfficiencySnapshot* Snapshot = IsValid(Replicator)
			? Replicator->FindSnapshot(Binding.Domain, Binding.Frequency)
			: nullptr;
		for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : Binding.Panels)
		{
			UpdatePanel(WeakPanel.Get(), Snapshot);
		}
	}
}

void UECMTeleportEfficiencySubsystem::DestroyAllPanels()
{
	for (FECMTeleportPanelBinding& Binding : PanelBindings)
	{
		for (const TWeakObjectPtr<UWidgetComponent>& WeakPanel : Binding.Panels)
		{
			if (UWidgetComponent* Panel = WeakPanel.Get()) DestroyPanel(Panel);
		}
	}
	PanelBindings.Empty();
	PanelRefreshIndex = 0;
}

void UECMTeleportEfficiencySubsystem::Tick(float DeltaTime)
{
	UWorld* World = GetWorld();
	if (!IsValid(World))
	{
		return;
	}

	const double Now = World->GetTimeSeconds();
	if (Now >= NextUnlockRefreshSeconds)
	{
		CachedCheckerFeatureUnlocked = IsCheckerFeatureUnlocked();
		NextUnlockRefreshSeconds = Now + UnlockRefreshInterval;
	}
	if (!CachedCheckerFeatureUnlocked)
	{
		if (WasUnlocked)
		{
			DestroyAllPanels();
			FrequencyWork.Empty();
			RequestedRevisions.Empty();
			FrequencyWorkIndex = 0;
			if (IsValid(Replicator) && Replicator->HasAuthority()) Replicator->ClearSnapshots();
		}
		WasUnlocked = false;
		return;
	}
	WasUnlocked = true;

	// The display-only replicator is unnecessary while the feature is locked.
	// Resolve or spawn it only after the cached unlock state becomes true.
	ResolveReplicator();
	if (Now >= NextRegistryRefreshSeconds)
	{
		RefreshRegistry();
		NextRegistryRefreshSeconds = Now + RegistryRefreshInterval;
	}
	ProcessOneFrequency();
	RefreshPanelsBatch();
}

TStatId UECMTeleportEfficiencySubsystem::GetStatId() const
{
	RETURN_QUICK_DECLARE_CYCLE_STAT(UECMTeleportEfficiencySubsystem, STATGROUP_Tickables);
}

bool UECMTeleportEfficiencySubsystem::IsTickable() const
{
	return !IsTemplate() && GetWorld() && GetWorld()->IsGameWorld();
}
