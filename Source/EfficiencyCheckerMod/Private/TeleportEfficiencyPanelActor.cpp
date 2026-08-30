#include "TeleportEfficiencyPanelActor.h"

#include "Buildables/FGBuildableFactory.h"
#include "Components/SceneComponent.h"
#include "Components/WidgetComponent.h"
#include "FGCharacterPlayer.h"
#include "FGHUD.h"
#include "FGPlayerControllerBase.h"
#include "UI/FGInteractWidget.h"

AECMTeleportEfficiencyPanelActor::AECMTeleportEfficiencyPanelActor()
{
	PrimaryActorTick.bCanEverTick = false;
	bReplicates = false;
	SetReplicateMovement(false);
	SetCanBeDamaged(false);
	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	SetRootComponent(SceneRoot);
	PanelComponent = CreateDefaultSubobject<UWidgetComponent>(TEXT("EfficiencyPanel"));
	PanelComponent->SetupAttachment(SceneRoot);
	PanelComponent->SetWidgetSpace(EWidgetSpace::World);
	// Teleport endpoints intentionally display only input and output. Keep the
	// same row height as the regular checker while omitting its middle row.
	PanelComponent->SetDrawSize(FVector2D(500.0f, 78.0f));
	PanelComponent->SetPivot(FVector2D(0.5f, 0.5f));
	PanelComponent->SetTwoSided(false);
	PanelComponent->ComponentTags.AddUnique(TEXT("ECM.TeleportEfficiencyPanel"));
	PanelComponent->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	PanelComponent->SetCollisionObjectType(ECC_WorldDynamic);
	PanelComponent->SetCollisionResponseToAllChannels(ECR_Ignore);
	PanelComponent->SetCollisionResponseToChannel(ECC_GameTraceChannel13, ECR_Block);
	PanelComponent->SetGenerateOverlapEvents(false);
}

void AECMTeleportEfficiencyPanelActor::Initialize(AFGBuildableFactory* InEndpoint, UClass* InWidgetClass)
{
	if (AFGBuildableFactory* PreviousEndpoint = Endpoint.Get())
	{
		PreviousEndpoint->OnDestroyed.RemoveDynamic(this, &AECMTeleportEfficiencyPanelActor::HandleEndpointDestroyed);
	}
	Endpoint = InEndpoint;
	if (IsValid(InEndpoint))
	{
		InEndpoint->OnDestroyed.AddUniqueDynamic(this, &AECMTeleportEfficiencyPanelActor::HandleEndpointDestroyed);
	}
	PanelComponent->SetWidgetClass(InWidgetClass);
	PanelComponent->InitWidget();
}

void AECMTeleportEfficiencyPanelActor::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (AFGBuildableFactory* StrongEndpoint = Endpoint.Get())
	{
		StrongEndpoint->OnDestroyed.RemoveDynamic(this, &AECMTeleportEfficiencyPanelActor::HandleEndpointDestroyed);
	}
	Endpoint.Reset();
	Super::EndPlay(EndPlayReason);
}

void AECMTeleportEfficiencyPanelActor::HandleEndpointDestroyed(AActor*)
{
	Endpoint.Reset();
	Destroy();
}

void AECMTeleportEfficiencyPanelActor::UpdateUseState_Implementation(
	AFGCharacterPlayer*, const FVector&, UPrimitiveComponent*, FUseState& OutUseState)
{
	OutUseState.SetUseState(UFGUseState_Valid::StaticClass());
}

void AECMTeleportEfficiencyPanelActor::OnUse_Implementation(AFGCharacterPlayer* ByCharacter, const FUseState&)
{
	AFGBuildableFactory* StrongEndpoint = Endpoint.Get();
	APlayerController* Controller = IsValid(ByCharacter) ? Cast<APlayerController>(ByCharacter->GetController()) : nullptr;
	AFGHUD* Hud = Controller ? Cast<AFGHUD>(Controller->GetHUD()) : nullptr;
	TSubclassOf<UFGInteractWidget> PopupClass = LoadClass<UFGInteractWidget>(nullptr,
		TEXT("/EfficiencyCheckerMod/Widgets/Widget_EfficiencyStatusPopup.Widget_EfficiencyStatusPopup_C"));
	if (IsValid(StrongEndpoint) && IsValid(Hud) && PopupClass)
	{
		Hud->OpenInteractUI(PopupClass, StrongEndpoint);
	}
}

void AECMTeleportEfficiencyPanelActor::OnUseStop_Implementation(AFGCharacterPlayer*, const FUseState&) {}
bool AECMTeleportEfficiencyPanelActor::IsUseable_Implementation() const { return Endpoint.IsValid(); }
bool AECMTeleportEfficiencyPanelActor::ShouldBlockInteraction_Implementation(AFGCharacterPlayer*, const FHitResult&) const { return false; }
void AECMTeleportEfficiencyPanelActor::StartIsLookedAt_Implementation(AFGCharacterPlayer*, const FUseState&) {}

FText AECMTeleportEfficiencyPanelActor::GetLookAtDecription_Implementation(
	AFGCharacterPlayer* ByCharacter, const FUseState&) const
{
	AFGPlayerControllerBase* Controller = IsValid(ByCharacter)
		? Cast<AFGPlayerControllerBase>(ByCharacter->GetController()) : nullptr;
	const FText KeyText = Controller ? Controller->GetKeyNameForUseAction() : FText::FromString(TEXT("N/A"));
	const FText CheckerName = NSLOCTEXT("EfficiencyCheckerMod", "TeleportPanelName", "Efficiency Checker");
	return FText::Format(FText::FromStringTable(
		FName(TEXT("Buildables_UI")), TEXT("Buildables/LookAtDescription/DefaultConfigure/Pattern")),
		KeyText, CheckerName);
}

void AECMTeleportEfficiencyPanelActor::StopIsLookedAt_Implementation(AFGCharacterPlayer*, const FUseState&) {}
void AECMTeleportEfficiencyPanelActor::RegisterInteractingPlayer_Implementation(AFGCharacterPlayer*) {}
void AECMTeleportEfficiencyPanelActor::UnregisterInteractingPlayer_Implementation(AFGCharacterPlayer*) {}
