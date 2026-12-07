#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <comdef.h>
#include <objbase.h>
#include <shellapi.h>
#include <taskschd.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "AbstractAPOInfo.h"
#include "DeviceAPOInfo.h"
#include "VoicemeeterAPOInfo.h"
#include "devices/DeviceBindingRepair.h"
#include "devices/DeviceIdentityResolver.h"
#include "devices/EndpointIdentityProvider.h"
#include "devices/StableDeviceSelector.h"
#include "helpers/RegistryHelper.h"
#include "helpers/ScopeGuard.h"
#include "helpers/ServiceHelper.h"
#include "helpers/StringHelper.h"

using namespace std;

namespace
{
struct DeviceRequest
{
	bool input;
	wstring identity;
	StableDeviceSelector selector;
	bool stable;
	bool install;
};

const wstring bindingsPath = APP_REGPATH L"\\DeviceBindings";
const wchar_t* repairTaskName = L"EqualizerAPO-VST3 Device Repair";
const wchar_t* deviceControlMutexName = L"Global\\EqualizerAPO_DeviceControl_Mutex";

int fail(const wstring& message)
{
	MessageBoxW(NULL, message.c_str(), L"EqualizerAPO-VST3 Device Management", MB_OK | MB_ICONERROR);
	return 1;
}

void setWorkingDirectoryToExecutable()
{
	wchar_t executablePath[MAX_PATH] = {};
	if (GetModuleFileNameW(NULL, executablePath, MAX_PATH) != 0)
	{
		filesystem::path dir = filesystem::path(executablePath).parent_path();
		SetCurrentDirectoryW(dir.c_str());
	}
}

class ScopedDeviceControlMutex
{
public:
	explicit ScopedDeviceControlMutex(DWORD timeoutMs = INFINITE)
	{
		handle = CreateMutexW(NULL, FALSE, deviceControlMutexName);
		if (handle != NULL)
		{
			DWORD waitResult = WaitForSingleObject(handle, timeoutMs);
			acquired = (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED);
		}
	}

	~ScopedDeviceControlMutex()
	{
		if (handle != NULL)
		{
			if (acquired)
				ReleaseMutex(handle);
			CloseHandle(handle);
		}
	}

	bool isAcquired() const
	{
		return acquired;
	}

private:
	HANDLE handle = NULL;
	bool acquired = false;
};

vector<shared_ptr<AbstractAPOInfo>> loadDevices(bool includeVoicemeeter = true)
{
	vector<shared_ptr<AbstractAPOInfo>> devices = DeviceAPOInfo::loadAllInfos(false, includeVoicemeeter);
	vector<shared_ptr<AbstractAPOInfo>> inputs = DeviceAPOInfo::loadAllInfos(true, includeVoicemeeter);
	devices.insert(devices.end(), inputs.begin(), inputs.end());
	return devices;
}

vector<DeviceRequest> readManifest(const filesystem::path& path)
{
	ifstream stream(path);
	if (!stream)
		throw runtime_error("Could not open the device request file.");

	vector<DeviceRequest> requests;
	set<wstring> identities;
	string line;
	while (getline(stream, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;

		size_t firstTab = line.find('\t');
		size_t secondTab = firstTab == string::npos ? string::npos : line.find('\t', firstTab + 1);
		if (firstTab == string::npos || secondTab == string::npos)
			throw runtime_error("The device request file is invalid.");

		string type = line.substr(0, firstTab);
		string identityText = line.substr(firstTab + 1, secondTab - firstTab - 1);
		string installText = line.substr(secondTab + 1);
		if ((type != "render" && type != "capture") || identityText.empty()
			|| (installText != "0" && installText != "1"))
			throw runtime_error("The device request file is invalid.");

		wstring endpointIdentity = StringHelper::toWString(identityText, CP_UTF8);
		bool input = type == "capture";
		DeviceRequest request = {input, endpointIdentity, {}, false, installText == "1"};
		if (StableDeviceSelectorCodec::isStable(endpointIdentity))
		{
			auto parsed = StableDeviceSelectorCodec::parse(endpointIdentity);
			if (parsed.status != StableSelectorParseStatus::Success
				|| (parsed.selector.snapshot.flow == AudioDataFlow::Capture) != input)
				throw runtime_error("The device request contains an invalid stable selector.");
			request.selector = std::move(parsed.selector);
			request.stable = true;
		}
		wstring identityKey = request.stable ? request.selector.bindingId : (input ? L"capture:" : L"render:") + endpointIdentity;
		if (!identities.insert(identityKey).second)
			throw runtime_error("The device request file contains a duplicate endpoint.");
		requests.push_back(std::move(request));
	}
	return requests;
}

bool sameGuid(const wstring& left, const wstring& right)
{
	return _wcsicmp(left.c_str(), right.c_str()) == 0;
}

bool matchesIdentity(const AbstractAPOInfo& info, const wstring& identity)
{
	static const wstring namePrefix = L"name:";
	if (identity.compare(0, namePrefix.size(), namePrefix) == 0)
		return info.getDeviceGuid().empty()
			&& _wcsicmp(info.getDeviceString().c_str(), identity.substr(namePrefix.size()).c_str()) == 0;
	return sameGuid(info.getDeviceGuid(), identity);
}

wstring utcTimestamp()
{
	SYSTEMTIME time = {};
	GetSystemTime(&time);
	wchar_t buffer[32] = {};
	swprintf_s(buffer, L"%04u-%02u-%02uT%02u:%02u:%02uZ", time.wYear, time.wMonth, time.wDay,
		time.wHour, time.wMinute, time.wSecond);
	return buffer;
}

void writeBindingRecord(const StableDeviceSelector& selector, bool desiredInstalled, const EndpointIdentity& endpoint)
{
	wstring key = bindingsPath + L"\\" + selector.bindingId;
	if (!RegistryHelper::keyExists(bindingsPath))
		RegistryHelper::createKey(bindingsPath);
	if (!RegistryHelper::keyExists(key))
		RegistryHelper::createKey(key);
	StableDeviceSelector currentSelector = selector;
	currentSelector.snapshot = endpoint;
	RegistryHelper::writeValue(key, L"Selector", StableDeviceSelectorCodec::serialize(currentSelector));
	RegistryHelper::writeDWORDValue(key, L"DesiredInstalled", desiredInstalled ? 1 : 0);
	RegistryHelper::writeValue(key, L"LastEndpointGuid", endpoint.endpointGuid);
	RegistryHelper::writeValue(key, L"LastSeenUtc", utcTimestamp());
}

void persistInstallBinding(const DeviceRequest& request, const EndpointIdentity& endpoint)
{
	if (!request.stable)
		return;
	wstring key = bindingsPath + L"\\" + request.selector.bindingId;
	if (!request.install && !RegistryHelper::keyExists(key))
		return;
	writeBindingRecord(request.selector, request.install, endpoint);
}

void disableBindingsForEndpoint(const wstring& endpointGuid, const vector<EndpointIdentity>& catalog)
{
	if (!RegistryHelper::keyExists(bindingsPath))
		return;
	for (const wstring& bindingId : RegistryHelper::enumSubKeys(bindingsPath))
	{
		wstring key = bindingsPath + L"\\" + bindingId;
		if (!RegistryHelper::valueExists(key, L"Selector"))
			continue;
		auto parsed = StableDeviceSelectorCodec::parse(RegistryHelper::readValue(key, L"Selector"));
		if (parsed.status != StableSelectorParseStatus::Success)
			continue;
		DeviceResolution resolution = DeviceIdentityResolver::resolve(parsed.selector, catalog);
		if (resolution.endpoint != nullptr && equalGuid(resolution.endpoint->endpointGuid, endpointGuid))
			RegistryHelper::writeDWORDValue(key, L"DesiredInstalled", 0);
	}
}

bool repairRegistration()
{
	if (DeviceAPOInfo::checkAPORegistration(false))
		return false;

	wchar_t executablePath[MAX_PATH] = {};
	if (GetModuleFileNameW(NULL, executablePath, MAX_PATH) == 0)
		throw runtime_error("Could not locate DeviceControl.exe.");
	filesystem::path dllPath = filesystem::path(executablePath).parent_path() / L"EqualizerAPO.dll";
	if (!filesystem::is_regular_file(dllPath))
		throw runtime_error("EqualizerAPO.dll is missing from the application directory.");

	wchar_t systemDir[MAX_PATH] = {};
	UINT sysLen = GetSystemDirectoryW(systemDir, MAX_PATH);
	if (sysLen == 0 || sysLen >= MAX_PATH)
		throw runtime_error("Could not locate System32.");
	filesystem::path regsvrPath = filesystem::path(systemDir) / L"regsvr32.exe";

	wstring commandLine = L"\"" + regsvrPath.wstring() + L"\" /s \"" + dllPath.wstring() + L"\"";
	STARTUPINFOW startupInfo = {};
	startupInfo.cb = sizeof(startupInfo);
	startupInfo.dwFlags = STARTF_USESHOWWINDOW;
	startupInfo.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION processInfo = {};
	if (!CreateProcessW(regsvrPath.c_str(), commandLine.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &startupInfo, &processInfo))
		throw runtime_error("Could not start regsvr32.exe.");
	WaitForSingleObject(processInfo.hProcess, INFINITE);
	DWORD exitCode = 1;
	GetExitCodeProcess(processInfo.hProcess, &exitCode);
	CloseHandle(processInfo.hThread);
	CloseHandle(processInfo.hProcess);
	if (exitCode != 0 || !DeviceAPOInfo::checkAPORegistration(false))
		throw runtime_error("EqualizerAPO.dll registration failed.");
	return true;
}

vector<StoredDeviceBinding> readStoredBindings()
{
	vector<StoredDeviceBinding> bindings;
	if (!RegistryHelper::keyExists(bindingsPath))
		return bindings;

	for (const wstring& bindingId : RegistryHelper::enumSubKeys(bindingsPath))
	{
		wstring key = bindingsPath + L"\\" + bindingId;
		if (!RegistryHelper::valueExists(key, L"Selector"))
			continue;

		StoredDeviceBinding binding;
		binding.bindingId = bindingId;
		binding.selectorText = RegistryHelper::readValue(key, L"Selector");
		if (RegistryHelper::valueExists(key, L"DesiredInstalled"))
			binding.desiredInstalled = RegistryHelper::readDWORDValue(key, L"DesiredInstalled") != 0;
		if (RegistryHelper::valueExists(key, L"LastEndpointGuid"))
			binding.lastEndpointGuid = RegistryHelper::readValue(key, L"LastEndpointGuid");
		bindings.push_back(std::move(binding));
	}
	return bindings;
}

wstring xmlEscape(const wstring& value)
{
	wstring out;
	out.reserve(value.size());
	for (wchar_t ch : value)
	{
		switch (ch)
		{
		case L'&': out += L"&amp;"; break;
		case L'<': out += L"&lt;"; break;
		case L'>': out += L"&gt;"; break;
		case L'"': out += L"&quot;"; break;
		case L'\'': out += L"&apos;"; break;
		default: out.push_back(ch); break;
		}
	}
	return out;
}

filesystem::path resolveTaskExecutablePath(bool preferInstallPath)
{
	wchar_t currentExe[MAX_PATH] = {};
	if (GetModuleFileNameW(NULL, currentExe, MAX_PATH) == 0)
		throw runtime_error("Could not resolve DeviceControl.exe path.");
	filesystem::path currentPath = filesystem::path(currentExe).lexically_normal();

	if (preferInstallPath && RegistryHelper::keyExists(APP_REGPATH) && RegistryHelper::valueExists(APP_REGPATH, L"InstallPath"))
	{
		filesystem::path installExe = filesystem::path(RegistryHelper::readValue(APP_REGPATH, L"InstallPath")) / L"DeviceControl.exe";
		error_code ec;
		if (filesystem::is_regular_file(installExe, ec))
			return installExe.lexically_normal();
	}
	return currentPath;
}

void installRepairTask(bool preferInstallPath)
{
	HRESULT hr = CoInitializeSecurity(NULL, -1, NULL, NULL,
		RPC_C_AUTHN_LEVEL_PKT_PRIVACY, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, 0, NULL);
	if (FAILED(hr) && hr != RPC_E_TOO_LATE)
		throw runtime_error("CoInitializeSecurity failed.");

	ITaskService* taskService = NULL;
	hr = CoCreateInstance(CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER, IID_ITaskService, reinterpret_cast<void**>(&taskService));
	if (FAILED(hr) || taskService == NULL)
		throw runtime_error("Could not connect to Windows Task Scheduler.");
	SCOPE_EXIT{ taskService->Release(); };

	hr = taskService->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t());
	if (FAILED(hr))
		throw runtime_error("ITaskService::Connect failed.");

	ITaskFolder* rootFolder = NULL;
	hr = taskService->GetFolder(_bstr_t(L"\\"), &rootFolder);
	if (FAILED(hr) || rootFolder == NULL)
		throw runtime_error("ITaskService::GetFolder failed.");
	SCOPE_EXIT{ rootFolder->Release(); };

	filesystem::path exePath = resolveTaskExecutablePath(preferInstallPath);
	wstring escapedCommand = xmlEscape(exePath.wstring());
	wstring escapedWorkDir = xmlEscape(exePath.parent_path().wstring());

	wstring taskXml =
		L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
		L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
		L"  <RegistrationInfo>\r\n"
		L"    <Description>Automatically reapplies EqualizerAPO-VST3 audio endpoint installations after Windows or driver updates.</Description>\r\n"
		L"  </RegistrationInfo>\r\n"
		L"  <Triggers>\r\n"
		L"    <BootTrigger>\r\n"
		L"      <Enabled>true</Enabled>\r\n"
		L"      <Delay>PT15S</Delay>\r\n"
		L"    </BootTrigger>\r\n"
		L"    <EventTrigger>\r\n"
		L"      <Enabled>true</Enabled>\r\n"
		L"      <Delay>PT5S</Delay>\r\n"
		L"      <Subscription>&lt;QueryList&gt;&lt;Query Id=\"0\" Path=\"System\"&gt;&lt;Select Path=\"System\"&gt;*[System[(Provider[@Name='Microsoft-Windows-WindowsUpdateClient'] and EventID=19) or (Provider[@Name='Microsoft-Windows-UserPnp'] and EventID=20001)]]&lt;/Select&gt;&lt;/Query&gt;&lt;/QueryList&gt;</Subscription>\r\n"
		L"    </EventTrigger>\r\n"
		L"  </Triggers>\r\n"
		L"  <Principals>\r\n"
		L"    <Principal id=\"System\">\r\n"
		L"      <UserId>S-1-5-18</UserId>\r\n"
		L"      <RunLevel>HighestAvailable</RunLevel>\r\n"
		L"    </Principal>\r\n"
		L"  </Principals>\r\n"
		L"  <Settings>\r\n"
		L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
		L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
		L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
		L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
		L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
		L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
		L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
		L"    <Enabled>true</Enabled>\r\n"
		L"    <Hidden>false</Hidden>\r\n"
		L"    <ExecutionTimeLimit>PT2M</ExecutionTimeLimit>\r\n"
		L"  </Settings>\r\n"
		L"  <Actions Context=\"System\">\r\n"
		L"    <Exec>\r\n"
		L"      <Command>" + escapedCommand + L"</Command>\r\n"
		L"      <Arguments>--repair</Arguments>\r\n"
		L"      <WorkingDirectory>" + escapedWorkDir + L"</WorkingDirectory>\r\n"
		L"    </Exec>\r\n"
		L"  </Actions>\r\n"
		L"</Task>\r\n";

	IRegisteredTask* registeredTask = NULL;
	hr = rootFolder->RegisterTask(
		_bstr_t(repairTaskName),
		_bstr_t(taskXml.c_str()),
		TASK_CREATE_OR_UPDATE,
		_variant_t(L"SYSTEM"),
		_variant_t(),
		TASK_LOGON_SERVICE_ACCOUNT,
		_variant_t(L""),
		&registeredTask);
	if (FAILED(hr))
		throw runtime_error("ITaskFolder::RegisterTask failed.");
	if (registeredTask != NULL)
		registeredTask->Release();
}

void uninstallRepairTask()
{
	HRESULT hr = CoInitializeSecurity(NULL, -1, NULL, NULL,
		RPC_C_AUTHN_LEVEL_PKT_PRIVACY, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, 0, NULL);
	if (FAILED(hr) && hr != RPC_E_TOO_LATE)
		throw runtime_error("CoInitializeSecurity failed.");

	ITaskService* taskService = NULL;
	hr = CoCreateInstance(CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER, IID_ITaskService, reinterpret_cast<void**>(&taskService));
	if (FAILED(hr) || taskService == NULL)
		return;
	SCOPE_EXIT{ taskService->Release(); };

	if (FAILED(taskService->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t())))
		return;

	ITaskFolder* rootFolder = NULL;
	if (FAILED(taskService->GetFolder(_bstr_t(L"\\"), &rootFolder)) || rootFolder == NULL)
		return;
	SCOPE_EXIT{ rootFolder->Release(); };

	rootFolder->DeleteTask(_bstr_t(repairTaskName), 0);
}

int repairBindings()
{
	ScopedDeviceControlMutex mutex(30000);
	if (!mutex.isAcquired())
		return 0;

	vector<shared_ptr<AbstractAPOInfo>> devices = loadDevices(false);
	vector<InstalledEndpointState> states;
	states.reserve(devices.size());
	for (const shared_ptr<AbstractAPOInfo>& info : devices)
	{
		const EndpointIdentity& endpoint = info->getEndpointIdentity();
		if (endpoint.endpointGuid.empty())
			continue;
		InstalledEndpointState state;
		state.endpoint = endpoint;
		state.installed = info->isInstalled();
		state.canBeUpgraded = info->canBeUpgraded();
		state.hasChanges = info->hasChanges();
		state.enhancementsDisabled = info->isEnhancementsDisabled();
		states.push_back(std::move(state));
	}

	vector<StoredDeviceBinding> bindings = readStoredBindings();
	RepairPlan plan = DeviceBindingRepair::plan(bindings, states);

	for (const EndpointIdentity& unbound : plan.unboundInstalledEndpoints)
	{
		StableDeviceSelector selector;
		selector.bindingId = StableDeviceSelectorCodec::createBindingId();
		selector.snapshot = unbound;
		selector.allowNameFallback = unbound.formFactor.has_value();
		writeBindingRecord(selector, true, unbound);
		plan.hasActiveBindings = true;
	}

	if (!plan.hasActiveBindings)
		return 0;

	bool audioChanged = !DeviceAPOInfo::checkProtectedAudioDG(true);
	audioChanged = repairRegistration() || audioChanged;

	for (const RepairPlanItem& item : plan.items)
	{
		if (item.action == RepairActionKind::SkipMissing
			|| item.action == RepairActionKind::SkipAmbiguous
			|| item.action == RepairActionKind::SkipInvalid
			|| item.action == RepairActionKind::SkipConflict)
			continue;

		if (item.action == RepairActionKind::None)
		{
			if (item.metadataChanged)
				writeBindingRecord(item.updatedSelector, true, item.updatedSelector.snapshot);
			continue;
		}

		bool targetInput = item.targetFlow == AudioDataFlow::Capture;
		auto it = find_if(devices.begin(), devices.end(), [&](const shared_ptr<AbstractAPOInfo>& info) {
			return info->isInput() == targetInput && equalGuid(info->getDeviceGuid(), item.targetEndpointGuid);
		});
		if (it == devices.end())
			continue;

		const shared_ptr<AbstractAPOInfo>& info = *it;
		try
		{
			if (item.action == RepairActionKind::Install)
			{
				info->install();
				audioChanged = true;
			}
			else if (item.action == RepairActionKind::Reinstall)
			{
				info->reinstall();
				audioChanged = true;
			}
			writeBindingRecord(item.updatedSelector, true, info->getEndpointIdentity());
		}
		catch (...)
		{
		}
	}

	if (audioChanged)
		ServiceHelper::restartService(L"AudioSrv");
	return 0;
}

int applyRequests(const vector<DeviceRequest>& requests)
{
	vector<shared_ptr<AbstractAPOInfo>> devices = loadDevices();
	vector<EndpointIdentity> catalog = EndpointIdentityProvider::enumerate();
	struct Operation
	{
		shared_ptr<AbstractAPOInfo> info;
		const DeviceRequest* request;
	};
	vector<Operation> operations;
	set<pair<bool, wstring>> resolvedEndpoints;
	for (const DeviceRequest& request : requests)
	{
		wstring resolvedGuid;
		if (request.stable)
		{
			DeviceResolution resolution = DeviceIdentityResolver::resolve(request.selector, catalog);
			if (resolution.status == DeviceResolutionStatus::Ambiguous)
				return fail(L"An audio endpoint binding is ambiguous. No changes were applied:\n\n" + request.selector.bindingId);
			if (resolution.endpoint == nullptr)
				return fail(L"An audio endpoint binding could not be resolved. No changes were applied:\n\n" + request.selector.bindingId);
			resolvedGuid = resolution.endpoint->endpointGuid;
		}
		auto it = find_if(devices.begin(), devices.end(), [&](const shared_ptr<AbstractAPOInfo>& info) {
			return info->isInput() == request.input && (request.stable
				? equalGuid(info->getDeviceGuid(), resolvedGuid) : matchesIdentity(*info, request.identity));
		});
		if (it == devices.end())
			return fail(L"An audio endpoint in the request no longer exists:\n\n" + request.identity);
		if (!resolvedEndpoints.insert({request.input, (*it)->getDeviceGuid()}).second)
			return fail(L"The device request resolves more than once to the same endpoint. No changes were applied.");
		operations.push_back({*it, &request});
	}

	bool anyDesiredInstall = false;
	{
		ScopedDeviceControlMutex mutex(30000);
		if (!mutex.isAcquired())
			return fail(L"Another device management operation is currently in progress. Please try again.");
		bool changed = !DeviceAPOInfo::checkProtectedAudioDG(true);
		changed = repairRegistration() || changed;
		for (const auto& operation : operations)
		{
			const shared_ptr<AbstractAPOInfo>& info = operation.info;
			bool install = operation.request->install;
			if (install)
				anyDesiredInstall = true;
			if (install && !info->isInstalled())
			{
				info->install();
				changed = true;
			}
			else if (!install && info->isInstalled())
			{
				info->uninstall();
				changed = true;
			}
			else if (install && (info->canBeUpgraded() || info->hasChanges() || info->isEnhancementsDisabled()))
			{
				info->reinstall();
				changed = true;
			}
			if (!install)
				disableBindingsForEndpoint(info->getDeviceGuid(), catalog);
			persistInstallBinding(*operation.request, info->getEndpointIdentity());
		}

		VoicemeeterAPOInfo::ensureVoicemeeterClientRunning();
		if (changed)
			ServiceHelper::restartService(L"AudioSrv");
	}

	if (anyDesiredInstall)
	{
		try
		{
			installRepairTask(true);
		}
		catch (...)
		{
		}
	}
	return 0;
}

int uninstallAll()
{
	ScopedDeviceControlMutex mutex(30000);
	if (!mutex.isAcquired())
		return fail(L"Another device management operation is currently in progress. Please try again.");
	vector<shared_ptr<AbstractAPOInfo>> devices = loadDevices();
	bool changed = false;
	for (const shared_ptr<AbstractAPOInfo>& info : devices)
	{
		if (info->isInstalled())
		{
			info->uninstall();
			changed = true;
		}
	}
	if (changed)
		ServiceHelper::restartService(L"AudioSrv");
	if (RegistryHelper::keyExists(bindingsPath))
	{
		for (const wstring& bindingId : RegistryHelper::enumSubKeys(bindingsPath))
		{
			wstring key = bindingsPath + L"\\" + bindingId;
			if (RegistryHelper::valueExists(key, L"DesiredInstalled"))
				RegistryHelper::writeDWORDValue(key, L"DesiredInstalled", 0);
		}
	}
	return 0;
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	int argumentCount = 0;
	wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
	if (arguments == NULL)
		return fail(L"Could not read the command line.");

	setWorkingDirectoryToExecutable();
	HRESULT comResult = CoInitializeEx(NULL, COINIT_MULTITHREADED);
	int result = 1;
	try
	{
		if (argumentCount == 3 && wcscmp(arguments[1], L"--apply") == 0)
		{
			filesystem::path manifest(arguments[2]);
			if (!manifest.is_absolute() || !filesystem::is_regular_file(manifest))
				result = fail(L"The device request file does not exist.");
			else
				result = applyRequests(readManifest(manifest));
		}
		else if (argumentCount == 2 && wcscmp(arguments[1], L"--uninstall-all") == 0)
		{
			result = uninstallAll();
		}
		else if (argumentCount == 2 && wcscmp(arguments[1], L"--repair") == 0)
		{
			result = repairBindings();
		}
		else if (argumentCount == 2 && wcscmp(arguments[1], L"--install-task") == 0)
		{
			installRepairTask(false);
			result = 0;
		}
		else if (argumentCount == 2 && wcscmp(arguments[1], L"--uninstall-task") == 0)
		{
			uninstallRepairTask();
			result = 0;
		}
		else
		{
			result = fail(L"Expected --apply <request-file>, --repair, --install-task, --uninstall-task, or --uninstall-all.");
		}
	}
	catch (RegistryException e)
	{
		if (argumentCount >= 2 && (wcscmp(arguments[1], L"--apply") == 0 || wcscmp(arguments[1], L"--uninstall-all") == 0))
			result = fail(e.getMessage());
	}
	catch (ServiceException e)
	{
		if (argumentCount >= 2 && (wcscmp(arguments[1], L"--apply") == 0 || wcscmp(arguments[1], L"--uninstall-all") == 0))
			result = fail(L"Windows Audio could not be restarted:\n\n" + e.getMessage());
	}
	catch (DeviceException e)
	{
		if (argumentCount >= 2 && (wcscmp(arguments[1], L"--apply") == 0 || wcscmp(arguments[1], L"--uninstall-all") == 0))
			result = fail(e.getMessage());
	}
	catch (const exception& e)
	{
		if (argumentCount >= 2 && (wcscmp(arguments[1], L"--apply") == 0 || wcscmp(arguments[1], L"--uninstall-all") == 0))
		{
			string message = e.what();
			result = fail(wstring(message.begin(), message.end()));
		}
	}

	LocalFree(arguments);
	if (SUCCEEDED(comResult))
		CoUninitialize();
	return result;
}
