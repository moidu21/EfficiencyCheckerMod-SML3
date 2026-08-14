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
	constexpr int32 PanelsPerTick = 25;
	constexpr float ComparisonTolerance = 0.01f;
	constexpr float PanelSurfaceOffset = 1.5f;
	constexpr float ItemContainerHalfWidth = 250.0f;
	constexpr float ItemContainerCentreHeight = 212.5f;
	// The fluid buildable clearance is 14 m wide, but the cylindrical tank is
	// much narrower. Panels belong in the free gap immediately behind the two
	// ladders, not on the outer edge of the clearance box.
	constexpr float FluidPanelInsetFromLadder = 40.0f;
	constexpr float FluidFallbackPanelRadius = 615.0f;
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

	UWidgetComponent* CreatePanel(
		AFGBuildableFactory* Endpoint,
		UClass* WidgetClass,
		const FVector& RelativeLocation,
		const FVector& OutwardNormal,
		const int32 Index)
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
		PanelActor->Initialize(Endpoint, WidgetClass);
		return PanelActor->GetPanelComponent();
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

	UFGPipeConnectionComponent* SelectPipeConnector(
		AFGBuildableFactory* Endpoint,
		const bool WantOutput)
	{
		TSet<UFGPipeConnectionComponent*> Any;
		TSet<UFGPipeConnectionComponent*> Inputs;
		TSet<UFGPipeConnectionComponent*> Outputs;
		AEfficiencyCheckerLogic2::getPipeConnectionComponents(
			Endpoint, Any, Inputs, Outputs,
			[](UFGPipeConnectionComponent* Connection) { return IsValid(Connection); });
		const TSet<UFGPipeConnectionComponent*>& Preferred = WantOutput ? Outputs : Inputs;
		if (!Preferred.IsEmpty())
		{
			return AEfficiencyCheckerLogic2::getFirstItem(Preferred);
		}
		if (!Any.IsEmpty())
		{
			return AEfficiencyCheckerLogic2::getFirstItem(Any);
		}
		const TSet<UFGPipeConnectionComponent*>& Fallback = WantOutput ? Inputs : Outputs;
		return AEfficiencyCheckerLogic2::getFirstItem(Fallback);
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
	NextRegistryRefreshSeconds = 0.0;
}

void UECMTeleportEfficiencySubsystem::Deinitialize()
{
	DestroyAllPanels();
	Replicator = nullptr;
	FrequencyWork.Empty();
	Super::Deinitialize();
}

bool UECMTeleportEfficiencySubsystem::IsCheckerFeatureUnlocked() const
{
	AFGSchematicManager* Manager = AFGSchematicManager::Get(GetWorld());
	if (!Manager)
	{
		return false;
	}

	static TSubclassOf<UFGSchematic> MainSchematic = LoadSchematic(
		TEXT("/EfficiencyCheckerMod/Schematics/Schem_EfficiencyChecker.Schem_EfficiencyChecker_C"));
	static TSubclassOf<UFGSchematic> HandToolSchematic = LoadSchematic(
		TEXT("/EfficiencyCheckerMod/Schematics/Schem_EfficiencyChecker_HandTool.Schem_EfficiencyChecker_HandTool_C"));
	return (MainSchematic && Manager->IsSchematicPurchased(MainSchematic)) ||
		(HandToolSchematic && Manager->IsSchematicPurchased(HandToolSchematic));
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
	auto AddEndpoint = [Common, &LiveFrequencyKeys, &LiveEndpoints, this](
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
		FECMTeleportPanelBinding* Binding = PanelBindings.FindByPredicate(
			[Endpoint](const FECMTeleportPanelBinding& Candidate)
			{
				return Candidate.Endpoint == Endpoint;
			});
		if (!Binding)
		{
			Binding = &PanelBindings.AddDefaulted_GetRef();
			Binding->Endpoint = Endpoint;
		}
		Binding->Domain = Domain;
		Binding->Frequency = Frequency;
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
	}
}

FTeleportEfficiencySnapshot UECMTeleportEfficiencySubsystem::CalculateFrequency(
	const FFrequencyWork& Work) const
{
	FTeleportEfficiencySnapshot Result;
	Result.Domain = Work.Domain;
	Result.Frequency = Work.Frequency;
	Result.ResourceForm = Work.Domain == ETeleportEfficiencyDomain::Item
		? EResourceForm::RF_SOLID
		: EResourceForm::RF_LIQUID;

	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(Common))
	{
		Result.Overflow = true;
		return Result;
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
	}

	auto Prepare = [this, &Result, FluidDescriptor](CollectSettings& Settings)
	{
		Settings.SetResourceForm(Result.ResourceForm);
		Settings.SetBuildableSubsystem(AFGBuildableSubsystem::Get(GetWorld()));
		Settings.SetMachineStatusIncludeType(TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All));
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
	if (!Receivers.IsEmpty())
	{
		AFGBuildableFactory* Receiver = Receivers[0].Get();
		InputStart = Work.Domain == ETeleportEfficiencyDomain::Item
			? static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Receiver, true))
			: static_cast<UFGConnectionComponent*>(SelectPipeConnector(Receiver, true));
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
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakEmitter : Emitters)
		{
			AFGBuildableFactory* Emitter = WeakEmitter.Get();
			UFGConnectionComponent* LocalStart = Work.Domain == ETeleportEfficiencyDomain::Item
				? static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Emitter, false))
				: static_cast<UFGConnectionComponent*>(SelectPipeConnector(Emitter, false));
			UFGConnectionComponent* ConnectedStart = ResolveConnected(LocalStart);
			if (!ConnectedStart) continue;

			CollectSettings Branch;
			Prepare(Branch);
			Branch.SetConnector(ConnectedStart);
			AEfficiencyCheckerLogic2::collectInput(Common, Branch);
			for (const auto& Entry : Branch.GetInjectedInput())
			{
				InputSettings.GetInjectedInput()[Entry.first] += Entry.second;
			}
			CombinedLimit += NormaliseLimit(Branch.GetLimitedThroughput(), Branch.GetInjectedInputTotal());
			Result.Overflow |= Branch.GetOverflow();
		}
		InputSettings.SetLimitedThroughput(CombinedLimit);
		Result.InjectedInput = InputSettings.GetInjectedInputTotal();
	}

	CollectSettings OutputSettings;
	Prepare(OutputSettings);
	OutputSettings.SetInjectedInput(InputSettings.GetInjectedInput());
	UFGConnectionComponent* OutputStart = nullptr;
	if (!Emitters.IsEmpty())
	{
		AFGBuildableFactory* Emitter = Emitters[0].Get();
		OutputStart = Work.Domain == ETeleportEfficiencyDomain::Item
			? static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Emitter, false))
			: static_cast<UFGConnectionComponent*>(SelectPipeConnector(Emitter, false));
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
		for (const TWeakObjectPtr<AFGBuildableFactory>& WeakReceiver : Receivers)
		{
			AFGBuildableFactory* Receiver = WeakReceiver.Get();
			UFGConnectionComponent* LocalStart = Work.Domain == ETeleportEfficiencyDomain::Item
				? static_cast<UFGConnectionComponent*>(SelectFactoryConnector(Receiver, true))
				: static_cast<UFGConnectionComponent*>(SelectPipeConnector(Receiver, true));
			UFGConnectionComponent* ConnectedStart = ResolveConnected(LocalStart);
			if (!ConnectedStart) continue;

			CollectSettings Branch;
			Prepare(Branch);
			Branch.SetInjectedInput(InputSettings.GetInjectedInput());
			Branch.SetConnector(ConnectedStart);
			AEfficiencyCheckerLogic2::collectOutput(Common, Branch);
			for (const auto& Entry : Branch.GetRequiredOutput())
			{
				OutputSettings.GetRequiredOutput()[Entry.first] += Entry.second;
			}
			CombinedLimit += NormaliseLimit(Branch.GetLimitedThroughput(), Branch.GetRequiredOutputTotal());
			Result.Overflow |= Branch.GetOverflow();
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
	return Result;
}

void UECMTeleportEfficiencySubsystem::ProcessOneFrequency()
{
	if (!IsValid(Replicator) || !Replicator->HasAuthority() ||
		FrequencyWorkIndex >= FrequencyWork.Num())
	{
		return;
	}
	Replicator->UpsertSnapshot(CalculateFrequency(FrequencyWork[FrequencyWorkIndex++]));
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
	if (Binding.Domain == ETeleportEfficiencyDomain::Item)
	{
		const bool LongAlongX = Extent.X >= Extent.Y;
		const FVector Normal = LongAlongX ? FVector::YAxisVector : FVector::XAxisVector;
		// Use the actual 10 m x 5 m x 4.25 m container body rather than cached
		// bounds. Cached bounds also include connectors and decorative meshes.
		const FVector BodyCenter(0.0f, 0.0f, ItemContainerCentreHeight);
		for (int32 Side = -1; Side <= 1; Side += 2)
		{
			const FVector Outward = Normal * static_cast<float>(Side);
			const FVector Location = BodyCenter + Outward * (ItemContainerHalfWidth + PanelSurfaceOffset);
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
	// Use the ladder only as a direction/depth reference. Both TeleportItem
	// fluid buildings have an equivalent ladder on the opposite side, so create
	// one inward-mounted panel for each side.
	const FVector BodyCenter(0.0f, 0.0f, PanelHeight);
	for (int32 Side = -1; Side <= 1; Side += 2)
	{
		const FVector Outward = LadderDirection * static_cast<float>(Side);
		const FVector Location = BodyCenter + Outward * PanelRadius;
		if (UWidgetComponent* Panel = CreatePanel(
			Endpoint, WidgetClass, Location, Outward, Binding.Panels.Num()))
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

bool UECMTeleportEfficiencySubsystem::RequestEndpointRecalculation(const UObject* Endpoint)
{
	AActor* EndpointActor = Cast<AActor>(const_cast<UObject*>(Endpoint));
	ACommonInfoSubsystem* Common = ACommonInfoSubsystem::Get(GetWorld());
	if (!IsValid(EndpointActor) || !EndpointActor->HasAuthority() || !IsValid(Common))
	{
		return false;
	}

	FFrequencyWork Requested;
	if (!Common->TryGetItemTeleportFrequency(EndpointActor, Requested.Frequency))
	{
		Requested.Domain = ETeleportEfficiencyDomain::Fluid;
		if (!Common->TryGetFluidTeleportFrequency(EndpointActor, Requested.Frequency))
		{
			return false;
		}
	}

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

	const bool IsFluid = Snapshot && Snapshot->ResourceForm != EResourceForm::RF_SOLID;
	const FText Unit = IsFluid ? FText::FromString(TEXT("m³/min")) : FText::FromString(TEXT("items/min"));
	SetText(Widget, TEXT("TextBlock_79"), Unit);
	SetText(Widget, TEXT("TextBlock_83"), Unit);
	SetText(Widget, TEXT("TextBlock_87"), Unit);

	const float Input = Snapshot ? Snapshot->InjectedInput : 0.0f;
	const float Limit = Snapshot ? Snapshot->LimitedThroughput : 0.0f;
	const float Output = Snapshot ? Snapshot->RequiredOutput : 0.0f;
	SetText(Widget, TEXT("lblInputValue"), Snapshot ? RateText(Input) : FText::FromString(TEXT("--")));
	SetText(Widget, TEXT("lblThroughputValue"), Snapshot ? RateText(Limit) : FText::FromString(TEXT("--")));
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
	SetBorderMaterial(Widget, TEXT("brdThroughput"), HasDemand
		? (Limit + ComparisonTolerance >= Output ? Green : Red) : Neutral);
	SetBorderMaterial(Widget, TEXT("brdOutput"), HasDemand
		? (Input + ComparisonTolerance >= Output && Limit + ComparisonTolerance >= Output ? Green : Red)
		: Neutral);
}

void UECMTeleportEfficiencySubsystem::RefreshPanelsBatch()
{
	if (PanelBindings.IsEmpty())
	{
		PanelRefreshIndex = 0;
		return;
	}

	for (int32 Count = 0; Count < PanelsPerTick && !PanelBindings.IsEmpty(); ++Count)
	{
		if (PanelRefreshIndex >= PanelBindings.Num()) PanelRefreshIndex = 0;
		FECMTeleportPanelBinding& Binding = PanelBindings[PanelRefreshIndex++];
		EnsurePanels(Binding);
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
	ResolveReplicator();
	const bool Unlocked = IsCheckerFeatureUnlocked();
	if (!Unlocked)
	{
		if (WasUnlocked)
		{
			DestroyAllPanels();
			FrequencyWork.Empty();
			FrequencyWorkIndex = 0;
			if (IsValid(Replicator) && Replicator->HasAuthority()) Replicator->ClearSnapshots();
		}
		WasUnlocked = false;
		return;
	}
	WasUnlocked = true;

	const double Now = GetWorld()->GetTimeSeconds();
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
