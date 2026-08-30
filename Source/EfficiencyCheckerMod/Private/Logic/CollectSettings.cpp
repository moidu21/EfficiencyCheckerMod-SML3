#include "Logic/CollectSettings.h"
#include "Util/ECMOptimize.h"

#ifndef OPTIMIZE
UE_DISABLE_OPTIMIZATION_SHIP
#endif

CollectSettings::CollectSettings()
{
}

CollectSettings::CollectSettings(CollectSettings& baseCollectSettings)
{
	resourceFormPtr = &baseCollectSettings.GetResourceForm();

	connectorPtr = &baseCollectSettings.GetConnector();

	customInjectedInputPtr = &baseCollectSettings.GetCustomInjectedInput();
	injectedInputPtr = &baseCollectSettings.GetInjectedInput();
	producerRatesPtr = &baseCollectSettings.GetProducerRates();
	limitedThroughputPtr = &baseCollectSettings.GetLimitedThroughput();
	customRequiredOutputPtr = &baseCollectSettings.GetCustomRequiredOutput();
	requiredOutputPtr = &baseCollectSettings.GetRequiredOutput();

	seenActorsPtr = &baseCollectSettings.GetSeenActors();

	connectedPtr = &baseCollectSettings.GetConnected();

	// injectedItemsPtr = &baseCollectSettings.GetInjectedItems();

	currentFilterPtr = &baseCollectSettings.GetCurrentFilter();

	buildableSubsystemPtr = &baseCollectSettings.GetBuildableSubsystem();

	levelPtr = &baseCollectSettings.GetLevel();

	overflowPtr = &baseCollectSettings.GetOverflow();

	indentPtr = &baseCollectSettings.GetIndent();

	timeoutPtr = &baseCollectSettings.GetTimeout();

	machineStatusIncludeTypePtr = &baseCollectSettings.GetMachineStatusIncludeType();
}

#ifndef OPTIMIZE
UE_ENABLE_OPTIMIZATION_SHIP
#endif
