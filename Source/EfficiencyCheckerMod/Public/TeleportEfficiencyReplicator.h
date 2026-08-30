#pragma once

#include "CoreMinimal.h"
#include "Engine/NetSerialization.h"
#include "GameFramework/Info.h"
#include "Logic/MachineStatusIncludeType.h"
#include "Net/Serialization/FastArraySerializer.h"
#include "Resources/FGItemDescriptor.h"
#include "TeleportEfficiencyReplicator.generated.h"

UENUM()
enum class ETeleportEfficiencyDomain : uint8
{
	Item,
	Fluid
};

USTRUCT()
struct FTeleportEfficiencySnapshot : public FFastArraySerializerItem
{
	GENERATED_BODY()

	UPROPERTY()
	ETeleportEfficiencyDomain Domain = ETeleportEfficiencyDomain::Item;

	UPROPERTY()
	int64 Frequency = 0;

	UPROPERTY()
	float InjectedInput = 0.0f;

	UPROPERTY()
	float LimitedThroughput = 0.0f;

	UPROPERTY()
	float RequiredOutput = 0.0f;

	UPROPERTY()
	EResourceForm ResourceForm = EResourceForm::RF_SOLID;

	UPROPERTY()
	bool Overflow = false;

	/** Shared calculation filters selected from any popup on this frequency. */
	UPROPERTY()
	int32 MachineStatusIncludeType =
		TO_EMachineStatusIncludeType(EMachineStatusIncludeType::MSIT_All);

	/** Increments for explicit UI refreshes even when the numerical result is unchanged. */
	UPROPERTY()
	uint32 CalculationRevision = 0;
};

USTRUCT()
struct FTeleportEfficiencySnapshotArray : public FFastArraySerializer
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FTeleportEfficiencySnapshot> Entries;

	bool NetDeltaSerialize(FNetDeltaSerializeInfo& DeltaParms)
	{
		return FastArrayDeltaSerialize<FTeleportEfficiencySnapshot>(Entries, DeltaParms, *this);
	}
};

template<>
struct TStructOpsTypeTraits<FTeleportEfficiencySnapshotArray>
	: TStructOpsTypeTraitsBase2<FTeleportEfficiencySnapshotArray>
{
	enum { WithNetDeltaSerializer = true };
};

/** One always-relevant, delta-replicated view for every TeleportItem frequency. */
UCLASS(NotBlueprintable, Transient)
class EFFICIENCYCHECKERMOD_API AECMTeleportEfficiencyReplicator final : public AInfo
{
	GENERATED_BODY()

public:
	AECMTeleportEfficiencyReplicator();

	virtual void GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const override;

	const FTeleportEfficiencySnapshot* FindSnapshot(
		ETeleportEfficiencyDomain Domain,
		int64 Frequency) const;

	void UpsertSnapshot(const FTeleportEfficiencySnapshot& Snapshot);
	bool SetMachineStatusIncludeType(
		ETeleportEfficiencyDomain Domain,
		int64 Frequency,
		int32 MachineStatusIncludeType);
	void RemoveSnapshotsNotIn(const TSet<uint64>& LiveKeys);
	void ClearSnapshots();

	static uint64 MakeKey(ETeleportEfficiencyDomain Domain, int64 Frequency);

	UPROPERTY(Replicated)
	FTeleportEfficiencySnapshotArray Snapshots;
};
