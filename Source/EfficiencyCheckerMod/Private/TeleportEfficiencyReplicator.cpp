#include "TeleportEfficiencyReplicator.h"

#include "Net/UnrealNetwork.h"

AECMTeleportEfficiencyReplicator::AECMTeleportEfficiencyReplicator()
{
	bReplicates = true;
	bAlwaysRelevant = true;
	bNetLoadOnClient = true;
	SetReplicateMovement(false);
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
		ForceNetUpdate();
		return;
	}

	const bool Changed =
		!FMath::IsNearlyEqual(Existing->InjectedInput, Snapshot.InjectedInput, 0.01f) ||
		!FMath::IsNearlyEqual(Existing->LimitedThroughput, Snapshot.LimitedThroughput, 0.01f) ||
		!FMath::IsNearlyEqual(Existing->RequiredOutput, Snapshot.RequiredOutput, 0.01f) ||
		Existing->ResourceForm != Snapshot.ResourceForm ||
		Existing->Overflow != Snapshot.Overflow;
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
	ForceNetUpdate();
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
		ForceNetUpdate();
	}
}

void AECMTeleportEfficiencyReplicator::ClearSnapshots()
{
	if (HasAuthority() && !Snapshots.Entries.IsEmpty())
	{
		Snapshots.Entries.Empty();
		Snapshots.MarkArrayDirty();
		ForceNetUpdate();
	}
}
