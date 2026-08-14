// ReSharper disable CppUE4CodingStandardNamingViolationWarning

#include "EfficiencyCheckerModModule.h"
#include "Replication/FGReplicationGraph.h"
#include "TeleportEfficiencyReplicator.h"

void FEfficiencyCheckerModModule::StartupModule()
{
	// Satisfactory uses a custom replication graph. bAlwaysRelevant alone does
	// not guarantee that a newly introduced mod actor is routed to its global
	// node, so register the one compact FastArray replicator explicitly.
	UFGReplicationGraph::RegisterCustomClassRepPolicy(
		AECMTeleportEfficiencyReplicator::StaticClass(),
		EClassRepPolicy::CRP_RelevantAllConnections);
}

void FEfficiencyCheckerModModule::ShutdownModule()
{
}

IMPLEMENT_MODULE(FEfficiencyCheckerModModule, EfficiencyCheckerMod)
