#pragma once

#include "DeviceIdentityResolver.h"
#include "EndpointIdentity.h"
#include "StableDeviceSelector.h"

#include <string>
#include <vector>

struct StoredDeviceBinding
{
	std::wstring bindingId;
	std::wstring selectorText;
	bool desiredInstalled = false;
	std::wstring lastEndpointGuid;
};

struct InstalledEndpointState
{
	EndpointIdentity endpoint;
	bool installed = false;
	bool canBeUpgraded = false;
	bool hasChanges = false;
	bool enhancementsDisabled = false;
};

enum class RepairActionKind
{
	None,
	Install,
	Reinstall,
	SkipMissing,
	SkipAmbiguous,
	SkipInvalid,
	SkipConflict
};

struct RepairPlanItem
{
	std::wstring bindingId;
	RepairActionKind action = RepairActionKind::None;
	std::wstring targetEndpointGuid;
	AudioDataFlow targetFlow = AudioDataFlow::Unknown;
	StableDeviceSelector updatedSelector;
	bool metadataChanged = false;
	std::wstring diagnostic;
};

struct RepairPlan
{
	std::vector<RepairPlanItem> items;
	std::vector<EndpointIdentity> unboundInstalledEndpoints;
	bool hasActiveBindings = false;
	bool needsAudioChanges = false;
};

class DeviceBindingRepair
{
public:
	static RepairPlan plan(
		const std::vector<StoredDeviceBinding>& bindings,
		const std::vector<InstalledEndpointState>& devices);
};
