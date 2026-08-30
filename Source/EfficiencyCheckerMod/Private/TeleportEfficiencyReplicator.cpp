#include "TeleportEfficiencyReplicator.h"

#include "Net/UnrealNetwork.h"

AECMTeleportEfficiencyReplicator::AECMTeleportEfficiencyReplicator()
{
	bReplicates = true;
	bAlwaysRelevant = true;
	bNetLoadOnClient = true;
	SetReplicateMovement(false);
	// Gameplay actors (controller, pawn and nearby factories) must win actor
	// discovery during a join. This actor carries display-only snapshots.
	NetPriority = 0.5f;
	SetNetUpdateFrequency(2.0f);
	SetMinNetUpdateFrequency(0.5f);
	PrimaryActorTick.bCanEverTick = false;
}

void AECMTeleportEfficiencyReplicator::GetLifetimeReplicatedProps(
	TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(AECMTeleportEfficiencyReplicator, Snapshots);
}

uint64 AECMTeleportEfficiencyReplicator::MakeKey(
	const ETeleportEfficiencyDomain Domain,
	const int64 Frequency)
{
	return (static_cast<uint64>(Domain) << 63) |
		(static_cast<uint64>(Frequency) & 0x7fffffffffffffffULL);
}

const FTeleportEfficiencySnapshot* AECMTeleportEfficiencyReplicator::FindSnapshot(
	const ETeleportEfficiencyDomain Domain,
	const int64 Frequency) const
{
	return Snapshots.Entries.FindByPredicate(
		[Domain, Frequency](const FTeleportEfficiencySnapshot& Entry)
		{
			return Entry.Domain == Domain && Entry.Frequency == Frequency;
		});
}

void AECMTeleportEfficiencyReplicator::UpsertSnapshot(
	const FTeleportEfficiencySnapshot& Snapshot)
{
	if (!HasAuthority())
	{
		return;
	}

	FTeleportEfficiencySnapshot* Existing = Snapshots.Entries.FindByPredicate(
		[&Snapshot](const FTeleportEfficiencySnapshot& Entry)
		{
			return Entry.Domain == Snapshot.Domain && Entry.Frequency == Snapshot.Frequency;
		});

	if (!Existing)
	{
		FTeleportEfficiencySnapshot& Added = Snapshots.Entries.Add_GetRef(Snapshot);
		Snapshots.MarkItemDirty(Added);
		return;
	}

	const bool Changed =
		!FMath::IsNearlyEqual(Existing->InjectedInput, Snapshot.InjectedInput, 0.01f) ||
		!FMath::IsNearlyEqual(Existing->LimitedThroughput, Snapshot.LimitedThroughput, 0.01f) ||
		!FMath::IsNearlyEqual(Existing->RequiredOutput, Snapshot.RequiredOutput, 0.01f) ||
		Existing->ResourceForm != Snapshot.ResourceForm ||
		Existing->Overflow != Snapshot.Overflow ||
		Existing->MachineStatusIncludeType != Snapshot.MachineStatusIncludeType ||
		Existing->CalculationRevision != Snapshot.CalculationRevision;
	if (!Changed)
	{
		return;
	}

	const int32 ReplicationId = Existing->ReplicationID;
	const int32 ReplicationKey = Existing->ReplicationKey;
	*Existing = Snapshot;
	Existing->ReplicationID = ReplicationId;
	Existing->ReplicationKey = ReplicationKey;
	Snapshots.MarkItemDirty(*Existing);
	// Do not force one actor update for every calculated frequency. The regular
	// 2 Hz update batches every dirty FastArray entry into one delta.
}

bool AECMTeleportEfficiencyReplicator::SetMachineStatusIncludeType(
	const ETeleportEfficiencyDomain Domain,
	const int64 Frequency,
	const int32 MachineStatusIncludeType)
{
	if (!HasAuthority())
	{
		return false;
	}

	FTeleportEfficiencySnapshot* Existing = Snapshots.Entries.FindByPredicate(
		[Domain, Frequency](const FTeleportEfficiencySnapshot& Entry)
		{
			return Entry.Domain == Domain && Entry.Frequency == Frequency;
		});
	if (!Existing)
	{
		FTeleportEfficiencySnapshot& Added = Snapshots.Entries.AddDefaulted_GetRef();
		Added.Domain = Domain;
		Added.Frequency = Frequency;
		Added.ResourceForm = Domain == ETeleportEfficiencyDomain::Item
			? EResourceForm::RF_SOLID : EResourceForm::RF_LIQUID;
		Added.MachineStatusIncludeType = MachineStatusIncludeType;
		Snapshots.MarkItemDirty(Added);
		ForceNetUpdate();
		return true;
	}

	if (Existing->MachineStatusIncludeType == MachineStatusIncludeType)
	{
		return true;
	}
	Existing->MachineStatusIncludeType = MachineStatusIncludeType;
	Snapshots.MarkItemDirty(*Existing);
	ForceNetUpdate();
	return true;
}

void AECMTeleportEfficiencyReplicator::RemoveSnapshotsNotIn(const TSet<uint64>& LiveKeys)
{
	if (!HasAuthority())
	{
		return;
	}

	const int32 Removed = Snapshots.Entries.RemoveAll(
		[&LiveKeys](const FTeleportEfficiencySnapshot& Entry)
		{
			return !LiveKeys.Contains(MakeKey(Entry.Domain, Entry.Frequency));
		});
	if (Removed > 0)
	{
		Snapshots.MarkArrayDirty();
	}
}

void AECMTeleportEfficiencyReplicator::ClearSnapshots()
{
	if (HasAuthority() && !Snapshots.Entries.IsEmpty())
	{
		Snapshots.Entries.Empty();
		Snapshots.MarkArrayDirty();
	}
}
