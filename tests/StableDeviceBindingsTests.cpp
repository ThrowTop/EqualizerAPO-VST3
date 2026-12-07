#include <devices/DeviceBindingRepair.h>
#include <devices/DeviceIdentityResolver.h>
#include <devices/StableDeviceSelector.h>
#include <filters/DeviceFilterFactory.h>
#include <FilterEngine.h>

#include <iostream>
#include <stdexcept>

namespace
{
	constexpr const wchar_t* Binding = L"{11111111-1111-1111-1111-111111111111}";
	constexpr const wchar_t* OldEndpoint = L"{22222222-2222-2222-2222-222222222222}";
	constexpr const wchar_t* Container = L"{33333333-3333-3333-3333-333333333333}";

	void require(bool condition, const char* message)
	{
		if (!condition)
			throw std::runtime_error(message);
	}

	EndpointIdentity endpoint(const wchar_t* guid, AudioDataFlow flow, unsigned form, const wchar_t* device,
		const wchar_t* container = L"", const wchar_t* connection = L"Microphone")
	{
		EndpointIdentity result;
		result.endpointGuid = guid;
		result.flow = flow;
		result.formFactor = form;
		result.deviceName = device;
		result.connectionName = connection;
		result.containerId = container;
		result.channelCount = 1;
		result.channelMask = 4;
		return result;
	}

	StableDeviceSelector selector()
	{
		StableDeviceSelector result;
		result.bindingId = Binding;
		result.snapshot = endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container);
		result.allowNameFallback = true;
		return result;
	}

	void codecTests()
	{
		auto value = selector();
		value.snapshot.deviceName = L" R\u00d8DE \u4e2d\u6587 % | ; ";
		value.unknownFields.emplace_back(L"future", L"x;y|z");
		auto encoded = StableDeviceSelectorCodec::serialize(value);
		auto parsed = StableDeviceSelectorCodec::parse(encoded);
		require(parsed.status == StableSelectorParseStatus::Success, "selector round trip parses");
		require(parsed.selector.snapshot.deviceName == value.snapshot.deviceName, "Unicode and delimiters round trip");
		require(parsed.selector.unknownFields == value.unknownFields, "unknown fields round trip");
		require(StableDeviceSelectorCodec::parse(L"stable:v2|binding=x").status == StableSelectorParseStatus::UnsupportedVersion, "unsupported version rejected distinctly");
		require(StableDeviceSelectorCodec::parse(L"stable:v1|binding=%GG").status == StableSelectorParseStatus::Invalid, "malformed percent encoding rejected");
		auto malformedGuid = StableDeviceSelectorCodec::serialize(selector());
		size_t endpointField = malformedGuid.find(L"|endpoint=") + wcslen(L"|endpoint=");
		malformedGuid.replace(endpointField, malformedGuid.find(L'|', endpointField) - endpointField, L"not-a-guid");
		require(StableDeviceSelectorCodec::parse(malformedGuid).status == StableSelectorParseStatus::Invalid, "malformed endpoint GUID rejected");
		auto missing = StableDeviceSelectorCodec::serialize(selector());
		size_t deviceField = missing.find(L"|device=");
		missing.erase(deviceField, missing.find(L'|', deviceField + 1) - deviceField);
		require(StableDeviceSelectorCodec::parse(missing).status == StableSelectorParseStatus::Invalid, "missing required field rejected");
		auto duplicate = StableDeviceSelectorCodec::serialize(selector()) + L"|device=again";
		require(StableDeviceSelectorCodec::parse(duplicate).status == StableSelectorParseStatus::Invalid, "duplicate key rejected");
		require(StableDeviceSelectorCodec::parse(L"Speakers Realtek").status == StableSelectorParseStatus::NotStable, "legacy selector remains separate");
	}

	void normalizationTests()
	{
		require(DeviceIdentityResolver::normalizeName(L"  R\u00d8DE\tXDM\u2011100  ") == L"r\u00f8de xdm-100", "normalization is invariant and whitespace/dash stable");
		auto tokens = DeviceIdentityResolver::distinctiveModelTokens(L"R\u00d8DE XDM-100 USB Audio Device");
		require(tokens == std::vector<std::wstring>({L"100", L"r\u00f8de"}), "model tokens retain only distinctive reviewed tokens");
		require(DeviceIdentityResolver::distinctiveModelTokens(L"USB Audio Device").empty(), "generic device has no distinctive token");
	}

	void resolutionTests()
	{
		auto value = selector();
		std::vector<EndpointIdentity> catalog = {endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"Renamed", Container)};
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::ExactEndpoint, "exact endpoint ignores name changes");

		catalog = {endpoint(L"{44444444-4444-4444-4444-444444444444}", AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container)};
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::StableContainer, "container recovers changed endpoint");

		catalog.push_back(endpoint(L"{55555555-5555-5555-5555-555555555555}", AudioDataFlow::Render, 3, L"R\u00d8DE XDM-100", Container, L"Headphones"));
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::StableContainer, "capture cannot recover to render");

		value.snapshot.containerId = L"{66666666-6666-6666-6666-666666666666}";
		catalog = {endpoint(L"{77777777-7777-7777-7777-777777777777}", AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100")};
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::RecoveredExactName, "exact name and type recover");

		catalog[0].deviceName = L"R\u00d8DE XDM-100 USB Audio";
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::RecoveredModelTokens, "model tokens recover modest suffix change");

		catalog[0].deviceName = L"R\u00d8DE XDM-100";
		catalog.push_back(endpoint(L"{88888888-8888-8888-8888-888888888888}", AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100"));
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::Ambiguous, "identical microphones are ambiguous");

		value.allowNameFallback = false;
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::Missing, "fallback none prevents name recovery");

		value = selector();
		catalog = {endpoint(OldEndpoint, AudioDataFlow::Render, 3, L"R\u00d8DE XDM-100", Container, L"Headphones")};
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::Missing, "wrong-flow exact endpoint rejected");

		value.snapshot.deviceName = L"USB Audio Device";
		value.snapshot.containerId.clear();
		catalog = {endpoint(L"{99999999-9999-9999-9999-999999999999}", AudioDataFlow::Capture, 4, L"USB Audio Device Pro")};
		require(DeviceIdentityResolver::resolve(value, catalog).status == DeviceResolutionStatus::Missing, "generic name cannot model-token recover");
	}

	void matchingTests()
	{
		auto value = selector();
		auto current = endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container);
		std::vector<EndpointIdentity> catalog = {current};
		auto stable = StableDeviceSelectorCodec::serialize(value);
		require(DeviceFilterFactory::matchDevice(current, catalog, stable), "stable selector matches current endpoint");
		require(DeviceFilterFactory::matchDevice(current, catalog, L"stable:v2|bad=x; " + stable), "invalid alternative does not override exact alternative");
		require(!DeviceFilterFactory::matchDevice(current, catalog, L"stable:v2|bad=x"), "invalid stable selector fails closed");
		require(DeviceFilterFactory::matchDevice(current, catalog, L"Speakers Missing; Microphone R\u00d8DE"), "legacy alternatives retain OR semantics");

		FilterEngine engine;
		engine.setDeviceInfo(true, current, catalog);
		DeviceFilterFactory factory;
		factory.initialize(&engine);
		factory.startOfConfiguration();
		std::wstring command = L"Device";
		std::wstring parameters = stable;
		factory.createFilter(L"", command, parameters);
		command = L"Preamp";
		parameters = L"-2 dB";
		factory.createFilter(L"", command, parameters);
		require(command == L"Preamp", "matched group keeps its effects active");
		command = L"Device";
		parameters = L"stable:v2|bad=x";
		factory.createFilter(L"", command, parameters);
		command = L"Filter";
		parameters = L"ON PK Fc 1000 Hz Gain 3 dB Q 1";
		factory.createFilter(L"", command, parameters);
		require(command.empty(), "invalid selector disables the entire following group");
	}

	void repairPlanTests()
	{
		constexpr const wchar_t* NewEndpoint = L"{44444444-4444-4444-4444-444444444444}";
		constexpr const wchar_t* SecondBinding = L"{55555555-5555-5555-5555-555555555555}";
		constexpr const wchar_t* RenderEndpoint = L"{66666666-6666-6666-6666-666666666666}";
		constexpr const wchar_t* UnboundEndpoint = L"{77777777-7777-7777-7777-777777777777}";

		auto storedSelector = selector();
		StoredDeviceBinding captureBinding = {
			Binding,
			StableDeviceSelectorCodec::serialize(storedSelector),
			true,
			OldEndpoint
		};

		// Healthy exact match -> no action, no metadata change.
		{
			InstalledEndpointState healthy = {
				endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container),
				true, false, false, false
			};
			auto plan = DeviceBindingRepair::plan({captureBinding}, {healthy});
			require(plan.hasActiveBindings, "active binding is tracked");
			require(!plan.needsAudioChanges, "healthy exact binding needs no audio changes");
			require(plan.items.size() == 1 && plan.items[0].action == RepairActionKind::None, "healthy binding action is None");
			require(!plan.items[0].metadataChanged, "healthy exact binding needs no metadata update");
			require(plan.unboundInstalledEndpoints.empty(), "bound endpoint is not unbound");
		}

		// Endpoint ID changed after Windows update -> resolves via container and schedules Install.
		{
			InstalledEndpointState migrated = {
				endpoint(NewEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container),
				false, false, false, false
			};
			auto plan = DeviceBindingRepair::plan({captureBinding}, {migrated});
			require(plan.needsAudioChanges, "migrated uninstalled endpoint requires install");
			require(plan.items.size() == 1 && plan.items[0].action == RepairActionKind::Install, "action is Install");
			require(equalGuid(plan.items[0].targetEndpointGuid, NewEndpoint), "targets new endpoint GUID");
			require(plan.items[0].metadataChanged && equalGuid(plan.items[0].updatedSelector.snapshot.endpointGuid, NewEndpoint),
				"updated selector carries new endpoint GUID");
		}

		// Enhancements disabled or upgrade needed -> schedules Reinstall.
		{
			InstalledEndpointState disabledEnhancements = {
				endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container),
				true, false, false, true
			};
			auto plan = DeviceBindingRepair::plan({captureBinding}, {disabledEnhancements});
			require(plan.needsAudioChanges, "enhancements disabled triggers reinstall");
			require(plan.items.size() == 1 && plan.items[0].action == RepairActionKind::Reinstall, "action is Reinstall");
		}

		// Disabled binding (DesiredInstalled=0) is ignored and never steals or installs.
		{
			StoredDeviceBinding disabledBinding = captureBinding;
			disabledBinding.desiredInstalled = false;
			InstalledEndpointState uninstalled = {
				endpoint(OldEndpoint, AudioDataFlow::Capture, 4, L"R\u00d8DE XDM-100", Container),
				false, false, false, false
			};
			auto plan = DeviceBindingRepair::plan({disabledBinding}, {uninstalled});
			require(!plan.hasActiveBindings, "disabled binding is not active");
			require(!plan.needsAudioChanges, "disabled binding triggers no audio changes");
			require(plan.items.empty(), "disabled binding produces no repair items");
		}

		// Exact match wins over fallback conflict, missing/invalid bindings don't block valid ones,
		// and unbound installed endpoints are reported.
		{
			StableDeviceSelector staleRenderSelector;
			staleRenderSelector.bindingId = SecondBinding;
			staleRenderSelector.snapshot = endpoint(NewEndpoint, AudioDataFlow::Render, 3, L"Desk Speakers", L"", L"Speakers");
			staleRenderSelector.allowNameFallback = true;

			StableDeviceSelector exactRenderSelector = staleRenderSelector;
			exactRenderSelector.bindingId = L"{88888888-8888-8888-8888-888888888888}";
			exactRenderSelector.snapshot.endpointGuid = RenderEndpoint;

			StoredDeviceBinding staleConflict = {SecondBinding, StableDeviceSelectorCodec::serialize(staleRenderSelector), true, NewEndpoint};
			StoredDeviceBinding exactWinner = {exactRenderSelector.bindingId, StableDeviceSelectorCodec::serialize(exactRenderSelector), true, RenderEndpoint};
			StoredDeviceBinding missingBinding = {L"{99999999-9999-9999-9999-999999999999}",
				StableDeviceSelectorCodec::serialize({1, L"{99999999-9999-9999-9999-999999999999}",
					endpoint(L"{AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA}", AudioDataFlow::Capture, 4, L"Missing Mic"), true, {}}),
				true, L"{AAAAAAAA-AAAA-AAAA-AAAA-AAAAAAAAAAAA}"};
			StoredDeviceBinding invalidBinding = {L"{BBBBBBBB-BBBB-BBBB-BBBB-BBBBBBBBBBBB}", L"stable:v2|bad=x", true, L""};

			std::vector<InstalledEndpointState> devices = {
				{endpoint(RenderEndpoint, AudioDataFlow::Render, 3, L"Desk Speakers", L"", L"Speakers"), false, false, false, false},
				{endpoint(UnboundEndpoint, AudioDataFlow::Render, 3, L"Headphones", L"", L"Headphones"), true, false, false, false}
			};
			auto plan = DeviceBindingRepair::plan({staleConflict, exactWinner, missingBinding, invalidBinding}, devices);
			require(plan.needsAudioChanges, "valid render binding still installs despite missing/invalid/conflict siblings");
			require(plan.items.size() == 4, "all active bindings represented in plan");
			require(plan.items[0].action == RepairActionKind::SkipConflict, "stale fallback loses conflict to exact match");
			require(plan.items[1].action == RepairActionKind::Install, "exact match claims endpoint and installs");
			require(plan.items[2].action == RepairActionKind::SkipMissing, "missing device skipped safely");
			require(plan.items[3].action == RepairActionKind::SkipInvalid, "invalid selector skipped safely");
			require(plan.unboundInstalledEndpoints.size() == 1
				&& equalGuid(plan.unboundInstalledEndpoints[0].endpointGuid, UnboundEndpoint),
				"unbound installed endpoint reported");
		}
	}
}

int wmain()
{
	try
	{
		codecTests();
		normalizationTests();
		resolutionTests();
		matchingTests();
		repairPlanTests();
		std::wcout << L"Stable device binding tests passed\n";
		return 0;
	}
	catch (const std::exception& exception)
	{
		std::cerr << exception.what() << '\n';
		return 1;
	}
}
