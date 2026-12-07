#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <aclapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>

#include "helpers/RegistryHelper.h"
#include "helpers/ServiceHelper.h"

using namespace std;

namespace
{
int fail(const wstring& message)
{
	MessageBoxW(NULL, message.c_str(), L"EqualizerAPO-VST3 Configuration", MB_OK | MB_ICONERROR);
	return 1;
}

void grantLocalServiceReadAccess(const filesystem::path& targetPath, bool isDirectory)
{
	BYTE sidBuffer[SECURITY_MAX_SID_SIZE] = {};
	DWORD sidSize = sizeof(sidBuffer);
	PSID localServiceSid = reinterpret_cast<PSID>(sidBuffer);
	if (!CreateWellKnownSid(WinLocalServiceSid, NULL, localServiceSid, &sidSize))
		return;

	wstring pathText = targetPath.wstring();
	PACL existingDacl = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	if (GetNamedSecurityInfoW(pathText.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
		NULL, NULL, &existingDacl, NULL, &sd) != ERROR_SUCCESS)
		return;

	EXPLICIT_ACCESSW ea = {};
	ea.grfAccessPermissions = isDirectory ? (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE) : FILE_GENERIC_READ;
	ea.grfAccessMode = GRANT_ACCESS;
	ea.grfInheritance = isDirectory ? SUB_CONTAINERS_AND_OBJECTS_INHERIT : NO_INHERITANCE;
	ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
	ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
	ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(localServiceSid);

	PACL newDacl = NULL;
	if (SetEntriesInAclW(1, &ea, existingDacl, &newDacl) == ERROR_SUCCESS && newDacl != NULL)
	{
		SetNamedSecurityInfoW(pathText.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
			NULL, NULL, newDacl, NULL);
		LocalFree(newDacl);
	}
	if (sd != NULL)
		LocalFree(sd);
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	int argumentCount = 0;
	wchar_t** arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
	if (arguments == NULL)
		return fail(L"Could not read the command line.");

	if (argumentCount == 3 && wcscmp(arguments[1], L"--trace") == 0)
	{
		wstring mode = arguments[2];
		LocalFree(arguments);
		if (mode != L"on" && mode != L"off")
			return fail(L"Expected --trace on or --trace off.");
		try
		{
			if (!RegistryHelper::keyExists(APP_REGPATH))
				RegistryHelper::createKey(APP_REGPATH);
			RegistryHelper::writeValue(APP_REGPATH, L"EnableTrace", mode == L"on" ? L"true" : L"false");
			ServiceHelper::restartService(L"AudioSrv");
		}
		catch (RegistryException e)
		{
			return fail(e.getMessage());
		}
		catch (ServiceException e)
		{
			return fail(L"Trace logging was updated, but Windows Audio could not be restarted:\n\n" + e.getMessage());
		}
		return 0;
	}

	if (argumentCount != 2)
	{
		LocalFree(arguments);
		return fail(L"Expected one absolute .txt configuration file path.");
	}

	filesystem::path configFile(arguments[1]);
	LocalFree(arguments);

	if (!configFile.is_absolute())
		return fail(L"The configuration file path must be absolute.");

	error_code pathError;
	configFile = filesystem::absolute(configFile, pathError).lexically_normal();
	if (pathError || !configFile.is_absolute())
		return fail(L"The configuration file path must be absolute.");

	wstring extension = configFile.extension().wstring();
	transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t value) { return (wchar_t)towlower(value); });
	if (extension != L".txt" || !filesystem::is_regular_file(configFile, pathError) || pathError)
		return fail(L"The selected configuration must be an existing .txt file.");

	try
	{
		grantLocalServiceReadAccess(configFile.parent_path(), true);
		grantLocalServiceReadAccess(configFile, false);
		if (!RegistryHelper::keyExists(APP_REGPATH))
			RegistryHelper::createKey(APP_REGPATH);
		RegistryHelper::writeValue(APP_REGPATH, L"ConfigFile", configFile.wstring());
		ServiceHelper::restartService(L"AudioSrv");
	}
	catch (RegistryException e)
	{
		return fail(e.getMessage());
	}
	catch (ServiceException e)
	{
		return fail(L"The active file was saved, but Windows Audio could not be restarted:\n\n" + e.getMessage());
	}

	return 0;
}
