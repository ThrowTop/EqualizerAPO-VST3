#include "stdafx.h"
#include "DeviceBindingRepair.h"

#include <algorithm>
#include <cwctype>
#include <set>
#include <utility>

namespace
{
	std::wstring lowerGuid(const std::wstring& guid)
	{
		std::wstring result = guid;
		std::transform(result.begin(), result.end(), result.begin(), [](wchar_t c) {
			return static_cast<wchar_t>(std::towlower(c));
		});
		return result;
	}

	int resolutionPriority(DeviceResolutionStatus status)
	{
		switch (status)
		{
		case DeviceResolutionStatus::ExactEndpoint:
			return 0;
		case DeviceResolutionStatus::StableContainer:
			return 1;
		case DeviceResolutionStatus::RecoveredExactName:
			return 2;
		case DeviceResolutionStatus::RecoveredModelTokens:
			return 3;
		default:
			return 4;
		}
	}

	bool sameSnapshot(const EndpointIdentity& left, const EndpointIdentity& right)
	{
		return equalGuid(left.endpointGuid, right.endpointGuid)
			&& equalGuid(left.containerId, right.containerId)
			&& left.flow == right.flow
			&& left.formFactor == right.formFactor
			&& equalGuid(left.association, right.association)
			&& left.connectionName == right.connectionName
			&& left.deviceName == right.deviceName
			&& left.channelCount == right.channelCount
			&& left.channelMask == right.channelMask;
	}

	struct CandidateBinding
	{
		size_t bindingIndex = 0;
		StableDeviceSelector selector;
		DeviceResolution resolution;
	};
}

RepairPlan DeviceBindingRepair::plan(
	const std::vector<StoredDeviceBinding>& bindings,
	const std::vector<InstalledEndpointState>& devices)
{
	RepairPlan result;

	std::vector<EndpointIdentity> catalog;
	catalog.reserve(devices.size());
	for (const auto& device : devices)
	{
		if (!device.endpoint.endpointGuid.empty())
			catalog.push_back(device.endpoint);
	}

	std::set<std::pair<AudioDataFlow, std::wstring>> boundEndpoints;
	std::vector<CandidateBinding> resolvedActive;
	result.items.resize(bindings.size());

	for (size_t i = 0; i < bindings.size(); ++i)
	{
		const StoredDeviceBinding& binding = bindings[i];
		RepairPlanItem item;
		item.bindingId = binding.bindingId;

		auto parsed = StableDeviceSelectorCodec::parse(binding.selectorText);
		if (parsed.status != StableSelectorParseStatus::Success)
		{
			if (binding.desiredInstalled)
			{
				result.hasActiveBindings = true;
				item.action = RepairActionKind::SkipInvalid;
				item.diagnostic = parsed.diagnostic.empty() ? L"Stored selector could not be parsed" : parsed.diagnostic;
			}
			result.items[i] = std::move(item);
			continue;
		}

		if (item.bindingId.empty())
			item.bindingId = parsed.selector.bindingId;

		DeviceResolution resolution = DeviceIdentityResolver::resolve(parsed.selector, catalog);
		if (resolution.endpoint != nullptr)
			boundEndpoints.insert({resolution.endpoint->flow, lowerGuid(resolution.endpoint->endpointGuid)});

		if (!binding.desiredInstalled)
		{
			result.items[i] = std::move(item);
			continue;
		}

		result.hasActiveBindings = true;
		if (resolution.status == DeviceResolutionStatus::Ambiguous)
		{
			item.action = RepairActionKind::SkipAmbiguous;
			item.diagnostic = resolution.diagnostic;
			result.items[i] = std::move(item);
			continue;
		}
		if (resolution.endpoint == nullptr)
		{
			item.action = RepairActionKind::SkipMissing;
			item.diagnostic = resolution.diagnostic;
			result.items[i] = std::move(item);
			continue;
		}

		result.items[i] = std::move(item);
		resolvedActive.push_back({i, std::move(parsed.selector), std::move(resolution)});
	}

	// Claim exact endpoint matches before container/name fallback matches so a stale
	// binding can never steal an endpoint from its exact binding.
	std::stable_sort(resolvedActive.begin(), resolvedActive.end(), [](const CandidateBinding& left, const CandidateBinding& right) {
		return resolutionPriority(left.resolution.status) < resolutionPriority(right.resolution.status);
	});

	std::set<std::pair<AudioDataFlow, std::wstring>> claimedEndpoints;
	for (const CandidateBinding& candidate : resolvedActive)
	{
		RepairPlanItem& item = result.items[candidate.bindingIndex];
		const EndpointIdentity* endpoint = candidate.resolution.endpoint;
		const auto endpointKey = std::make_pair(endpoint->flow, lowerGuid(endpoint->endpointGuid));
		if (!claimedEndpoints.insert(endpointKey).second)
		{
			item.action = RepairActionKind::SkipConflict;
			item.targetEndpointGuid = endpoint->endpointGuid;
			item.targetFlow = endpoint->flow;
			item.diagnostic = L"Another active binding already claims this endpoint";
			continue;
		}

		auto deviceIt = std::find_if(devices.begin(), devices.end(), [&](const InstalledEndpointState& device) {
			return device.endpoint.flow == endpoint->flow
				&& equalGuid(device.endpoint.endpointGuid, endpoint->endpointGuid);
		});
		if (deviceIt == devices.end())
		{
			item.action = RepairActionKind::SkipMissing;
			item.diagnostic = L"Resolved endpoint is missing from device list";
			continue;
		}

		item.targetEndpointGuid = endpoint->endpointGuid;
		item.targetFlow = endpoint->flow;
		item.updatedSelector = candidate.selector;
		item.updatedSelector.snapshot = *endpoint;

		if (!deviceIt->installed)
		{
			item.action = RepairActionKind::Install;
			item.metadataChanged = true;
			item.diagnostic = DeviceIdentityResolver::statusName(candidate.resolution.status);
			result.needsAudioChanges = true;
		}
		else if (deviceIt->canBeUpgraded || deviceIt->hasChanges || deviceIt->enhancementsDisabled)
		{
			item.action = RepairActionKind::Reinstall;
			item.metadataChanged = true;
			item.diagnostic = DeviceIdentityResolver::statusName(candidate.resolution.status);
			result.needsAudioChanges = true;
		}
		else
		{
			item.action = RepairActionKind::None;
			const StoredDeviceBinding& original = bindings[candidate.bindingIndex];
			item.metadataChanged = !equalGuid(original.lastEndpointGuid, endpoint->endpointGuid)
				|| !sameSnapshot(candidate.selector.snapshot, *endpoint);
		}
	}

	// Compact out inactive (DesiredInstalled=0) placeholder entries.
	result.items.erase(std::remove_if(result.items.begin(), result.items.end(), [&](const RepairPlanItem& item) {
		return item.action == RepairActionKind::None && item.targetEndpointGuid.empty();
	}), result.items.end());

	for (const auto& device : devices)
	{
		if (!device.installed || device.endpoint.endpointGuid.empty())
			continue;
		const auto endpointKey = std::make_pair(device.endpoint.flow, lowerGuid(device.endpoint.endpointGuid));
		if (boundEndpoints.find(endpointKey) == boundEndpoints.end())
			result.unboundInstalledEndpoints.push_back(device.endpoint);
	}

	return result;
}
