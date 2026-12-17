/*
 * Copyright (C) 2010 Apple Inc. All rights reserved.
 * Copyright (C) 2017 Sony Interactive Entertainment Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "ProcessLauncher.h"

#include "Connection.h"
#include "IPCUtilities.h"
#include <array>
#include <cstdlib>
#include <shlwapi.h>
#include <dbghelp.h>
#include <sddl.h>
#include <userenv.h>
#include <wtf/RunLoop.h>
#include <wtf/text/StringBuilder.h>

namespace WebKit {

static LPCWSTR processName(ProcessLauncher::ProcessType processType)
{
    switch (processType) {
    case ProcessLauncher::ProcessType::Web:
        return L"WebKitWebProcess.exe";
    case ProcessLauncher::ProcessType::Network:
        return L"WebKitNetworkProcess.exe";
#if ENABLE(GPU_PROCESS)
    case ProcessLauncher::ProcessType::GPU:
        return L"WebKitGPUProcess.exe";
#endif
    }
    return L"WebKitWebProcess.exe";
}

static bool jobObjectContainmentEnabled()
{
    // default on after the speedometer and the ten minute mse gate passed under containment on
    // 2026.11.18, WEBKIT_NO_PROCESS_JOB returns to the old launch path for comparison.
    static bool enabled = !getenv("WEBKIT_NO_PROCESS_JOB");
    return enabled;
}

// one job object for every auxiliary process, kill on close so the whole tree dies with the browser
// even when a child misses its termination message, and with a handle list so only the pipe client
// end is inherited instead of every inheritable handle in the ui process.
static HANDLE createAuxiliaryJobObject(bool withUIRestrictions)
{
    HANDLE handle = ::CreateJobObjectW(nullptr, nullptr);
    if (!handle) {
        WTFLogAlways("ProcessLauncherWin: could not create an auxiliary job object");
        return static_cast<HANDLE>(nullptr);
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info { };
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!::SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        WTFLogAlways("ProcessLauncherWin: could not configure an auxiliary job object");
        ::CloseHandle(handle);
        return static_cast<HANDLE>(nullptr);
    }
    // tier 1 containment, renderers get no say over the session: no clipboard, no system parameter or
    // display setting changes, no global atoms. the web process still needs its own window station for
    // gdi fonts, so the desktop restriction is deliberately left out.
    if (withUIRestrictions) {
        JOBOBJECT_BASIC_UI_RESTRICTIONS uiRestrictions { };
        uiRestrictions.UIRestrictionsClass = JOB_OBJECT_UILIMIT_READCLIPBOARD
            | JOB_OBJECT_UILIMIT_WRITECLIPBOARD
            | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS
            | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS
            | JOB_OBJECT_UILIMIT_GLOBALATOMS
            | JOB_OBJECT_UILIMIT_EXITWINDOWS;
        if (!::SetInformationJobObject(handle, JobObjectBasicUIRestrictions, &uiRestrictions, sizeof(uiRestrictions))) {
            WTFLogAlways("ProcessLauncherWin: could not configure the job UI restrictions");
            ::CloseHandle(handle);
            return static_cast<HANDLE>(nullptr);
        }
    }
    return handle;
}

// the gpu process owns the compositor and its d3d11 swap chain, and the ui restrictions measured a
// reproducible media pipeline freeze when applied to it (20 minute soak test, 2026.11.18). renderers
// and the network process keep them, the gpu process keeps only the job containment and handle list.
// WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS drops them everywhere for comparison.
static HANDLE auxiliaryProcessJobObject(bool isGPUProcess)
{
    static HANDLE restrictedJob = createAuxiliaryJobObject(!getenv("WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS"));
    static HANDLE unrestrictedJob = createAuxiliaryJobObject(false);
    return isGPUProcess ? unrestrictedJob : restrictedJob;
}

static bool webProcessAppContainerEnabled()
{
    static bool enabled = getenv("WEBKIT_PROCESS_APPCONTAINER");
    return enabled;
}

// the appcontainer profile sid for the web content process, created on first use. the profile name is
// stable so the acl grants the test harness adds stay valid across runs. userenv is not on the webkit
// link line, so the two apis are resolved lazily instead of pulling a new library in for one seam.
static PSID webProcessAppContainerSid()
{
    static PSID sid = []() -> PSID {
        HMODULE userenvModule = ::LoadLibraryW(L"userenv.dll");
        if (!userenvModule)
            return nullptr;
        using CreateProfileFn = HRESULT(WINAPI*)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID*);
        using DeriveSidFn = HRESULT(WINAPI*)(PCWSTR, PSID*);
        auto createProfile = reinterpret_cast<CreateProfileFn>(::GetProcAddress(userenvModule, "CreateAppContainerProfile"));
        auto deriveSid = reinterpret_cast<DeriveSidFn>(::GetProcAddress(userenvModule, "DeriveAppContainerSidFromAppContainerName"));
        if (!createProfile || !deriveSid)
            return nullptr;
        PSID result = nullptr;
        HRESULT hr = createProfile(L"carnelian-webcontent", L"carnelian web content", L"carnelian web content process", nullptr, 0, &result);
        if (FAILED(hr)) {
            if (hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS))
                return nullptr;
            if (FAILED(deriveSid(L"carnelian-webcontent", &result)))
                return nullptr;
        }
        return result;
    }();
    return sid;
}

// the minimum capabilities a web content process needs to do its job from inside an appcontainer,
// network access for pages and local networking for loopback development pages.
static void webProcessCapabilities(std::array<SID_AND_ATTRIBUTES, 2>& capabilities, std::array<PSID, 2>& capabilitySids)
{
    ::ConvertStringSidToSidW(L"S-1-15-3-1", &capabilitySids[0]);
    ::ConvertStringSidToSidW(L"S-1-15-3-2", &capabilitySids[1]);
    for (size_t i = 0; i < capabilities.size(); i++)
        capabilities[i] = { capabilitySids[i], SE_GROUP_ENABLED };
}

// when a child crashes and WEBKIT_APPCRASH_DUMP points at a path, write a minidump from a watcher
// thread so the crash can be walked offline. dbghelp is resolved lazily, no new library on the link line.
static void installCrashDumpWatcher(HANDLE process, DWORD processID)
{
    auto* dumpPath = getenv("WEBKIT_APPCRASH_DUMP");
    if (!dumpPath || !*dumpPath)
        return;
    HANDLE processCopy = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), process, ::GetCurrentProcess(), &processCopy, PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, 0))
        return;
    Thread::create("WebKit crash dump watcher"_s, [processCopy, processID, dumpPath = String::fromUTF8(dumpPath)] {
        ::WaitForSingleObject(processCopy, INFINITE);
        DWORD exitCode = 0;
        ::GetExitCodeProcess(processCopy, &exitCode);
        if (exitCode) {
            using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, void*, void*, void*);
            HMODULE dbghelp = ::LoadLibraryW(L"dbghelp.dll");
            auto writeDump = dbghelp ? reinterpret_cast<MiniDumpWriteDumpFn>(::GetProcAddress(dbghelp, "MiniDumpWriteDump")) : nullptr;
            if (writeDump) {
                auto path = dumpPath.utf8();
                HANDLE file = ::CreateFileA(reinterpret_cast<const char*>(path.data()), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file != INVALID_HANDLE_VALUE) {
                    MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithFullMemory | MiniDumpWithHandleData | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules);
                    BOOL ok = writeDump(::GetCurrentProcess(), processID, file, type, nullptr, nullptr, nullptr);
                    ::CloseHandle(file);
                    WTFLogAlways("ProcessLauncherWin: wrote the crash dump %s ok=%d exit=0x%08lx", reinterpret_cast<const char*>(path.data()), ok ? 1 : 0, static_cast<unsigned long>(exitCode));
                }
            }
        }
        ::CloseHandle(processCopy);
    });
}

void ProcessLauncher::launchProcess()
{
    // First, create the server and client identifiers.
    HANDLE serverIdentifier = INVALID_HANDLE_VALUE;
    HANDLE clientIdentifier = INVALID_HANDLE_VALUE;
    if (!IPC::createServerAndClientIdentifiers(serverIdentifier, clientIdentifier)) {
        // Without the pipe there is nothing to pass to the child, so do not go on with two uninitialized
        // handles: fail the launch the same way a failed CreateProcess does, by reporting no connection.
        WTFLogAlways("ProcessLauncherWin: could not create the ipc pipe for the child process");
        RefPtr<ProcessLauncher> protectedThis(this);
        RunLoop::mainSingleton().dispatch([protectedThis] {
            protectedThis->didFinishLaunchingProcess(0, IPC::Connection::Identifier { });
        });
        return;
    }
    // Ensure that the child process inherits the client identifier.
    ::SetHandleInformation(clientIdentifier, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    // To get the full file path to WebKit2WebProcess.exe, we fild the location of WebKit2.dll,
    // remove the last path component.
    HMODULE webKitModule = ::GetModuleHandle(L"WebKit2.dll");
    ASSERT(webKitModule);
    if (!webKitModule)
        return;

    WCHAR pathStr[MAX_PATH];
    if (!::GetModuleFileName(webKitModule, pathStr, std::size(pathStr)))
        return;

    ::PathRemoveFileSpec(pathStr);
    if (!::PathAppend(pathStr, processName(m_launchOptions.processType)))
        return;

    StringBuilder commandLineBuilder;
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(String(pathStr));
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(" -type "_s);
    commandLineBuilder.append(String::number(static_cast<int>(m_launchOptions.processType)));
    commandLineBuilder.append(" -processIdentifier "_s);
    commandLineBuilder.append(String::number(m_launchOptions.processIdentifier.toUInt64()));
    commandLineBuilder.append(" -clientIdentifier "_s);
    commandLineBuilder.append(String::number(reinterpret_cast<uintptr_t>(clientIdentifier)));
    if (m_client->shouldConfigureJSCForTesting())
        commandLineBuilder.append(" -configure-jsc-for-testing"_s);
    if (!m_client->isJITEnabled())
        commandLineBuilder.append(" -disable-jit"_s);
    commandLineBuilder.append('\0');

    auto commandLine = commandLineBuilder.toString().wideCharacters();

    STARTUPINFO startupInfo { };
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION processInformation { };
    BOOL result = FALSE;
    bool isGPUProcess = m_launchOptions.processType == ProcessType::GPU;
    bool contained = jobObjectContainmentEnabled() && auxiliaryProcessJobObject(isGPUProcess);
    bool appContainer = webProcessAppContainerEnabled() && m_launchOptions.processType == ProcessType::Web && webProcessAppContainerSid();

    std::array<PSID, 2> capabilitySids { };
    std::array<SID_AND_ATTRIBUTES, 2> capabilities { };
    SECURITY_CAPABILITIES securityCapabilities { };
    if (appContainer) {
        webProcessCapabilities(capabilities, capabilitySids);
        securityCapabilities.AppContainerSid = webProcessAppContainerSid();
        securityCapabilities.Capabilities = capabilities.data();
        securityCapabilities.CapabilityCount = static_cast<DWORD>(capabilities.size());
    }

    // A handle in PROC_THREAD_ATTRIBUTE_HANDLE_LIST must be inheritable, or CreateProcess rejects the whole
    // launch with ERROR_INVALID_PARAMETER. The log file used to be opened with a null security descriptor,
    // which makes it non-inheritable: turning on WEBKIT_APPCRASH_LOG therefore stopped the web process from
    // starting at all, and the failure was silent because the code below had no error path.
    SECURITY_ATTRIBUTES inheritable { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
    HANDLE childStandardError = INVALID_HANDLE_VALUE;
    HANDLE childStandardInput = INVALID_HANDLE_VALUE;
    if (appContainer) {
        auto* logPath = getenv("WEBKIT_APPCRASH_LOG");
        if (logPath && *logPath)
            childStandardError = ::CreateFileA(logPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        // STARTF_USESTDHANDLES with a null hStdInput hands the child an invalid stdin, which some crt
        // startup paths treat as a failure. Give it a real, empty, inheritable handle instead.
        if (childStandardError != INVALID_HANDLE_VALUE)
            childStandardInput = ::CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    unsigned attributeCount = (contained ? 1u : 0u) + (appContainer ? 1u : 0u);
    LPPROC_THREAD_ATTRIBUTE_LIST attributeList = nullptr;
    STARTUPINFOEXW startupInfoEx { };
    DWORD flags = 0;
    if (attributeCount) {
        SIZE_T attributeListSize = 0;
        ::InitializeProcThreadAttributeList(nullptr, attributeCount, 0, &attributeListSize);
        attributeList = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(::HeapAlloc(::GetProcessHeap(), 0, attributeListSize));
        if (attributeList && ::InitializeProcThreadAttributeList(attributeList, attributeCount, 0, &attributeListSize)) {
            bool ok = true;
            if (contained || appContainer) {
                HANDLE inheritHandles[3] = { clientIdentifier, nullptr, nullptr };
                unsigned handleCount = 1;
                if (childStandardError != INVALID_HANDLE_VALUE) {
                    inheritHandles[handleCount++] = childStandardError;
                    if (childStandardInput != INVALID_HANDLE_VALUE)
                        inheritHandles[handleCount++] = childStandardInput;
                }
                ok = ok && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritHandles, handleCount * sizeof(HANDLE), nullptr, nullptr);
            }
            if (ok && appContainer)
                ok = ok && ::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &securityCapabilities, sizeof(securityCapabilities), nullptr, nullptr);
            if (!ok) {
                ::DeleteProcThreadAttributeList(attributeList);
                ::HeapFree(::GetProcessHeap(), 0, attributeList);
                attributeList = nullptr;
            } else
                flags = EXTENDED_STARTUPINFO_PRESENT;
        } else if (attributeList) {
            ::HeapFree(::GetProcessHeap(), 0, attributeList);
            attributeList = nullptr;
        }
    }

    if (attributeList) {
        startupInfoEx.StartupInfo.cb = sizeof(startupInfoEx);
        startupInfoEx.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
        if (childStandardError != INVALID_HANDLE_VALUE) {
            startupInfoEx.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
            startupInfoEx.StartupInfo.hStdError = childStandardError;
            startupInfoEx.StartupInfo.hStdOutput = childStandardError;
            startupInfoEx.StartupInfo.hStdInput = childStandardInput != INVALID_HANDLE_VALUE ? childStandardInput : childStandardError;
        }
        startupInfoEx.StartupInfo.wShowWindow = SW_HIDE;
        startupInfoEx.lpAttributeList = attributeList;
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, flags, 0, 0, &startupInfoEx.StartupInfo, &processInformation);
        ::DeleteProcThreadAttributeList(attributeList);
        ::HeapFree(::GetProcessHeap(), 0, attributeList);
    } else
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, 0, 0, 0, &startupInfo, &processInformation);

    if (childStandardError != INVALID_HANDLE_VALUE)
        ::CloseHandle(childStandardError);
    if (childStandardInput != INVALID_HANDLE_VALUE)
        ::CloseHandle(childStandardInput);

    for (auto sid : capabilitySids) {
        if (sid)
            ::LocalFree(sid);
    }

    // We can now close the client identifier handle.
    ::CloseHandle(clientIdentifier);

    if (!result) {
        // Fail loudly and fail closed. The old code only had ASSERT_NOT_REACHED() here, which is a no-op in a
        // release build: processInformation stayed zeroed, the job object assign failed on a null handle, and
        // the launch was reported as successful with pid 0, so the tab sat there with no page and no message.
        auto error = ::GetLastError();
        const char* typeName = "auxiliary";
        switch (m_launchOptions.processType) {
        case ProcessType::Web: typeName = "web"; break;
        case ProcessType::Network: typeName = "network"; break;
#if ENABLE(GPU_PROCESS)
        case ProcessType::GPU: typeName = "gpu"; break;
#endif
        default: break;
        }
        WTFLogAlways("ProcessLauncherWin: CreateProcess failed for the %s process: error %lu", typeName, static_cast<unsigned long>(error));
        if (contained)
            WTFLogAlways("ProcessLauncherWin: the job object containment could not be applied because there is no child");
        ::CloseHandle(serverIdentifier);
        RefPtr<ProcessLauncher> protectedThis(this);
        RunLoop::mainSingleton().dispatch([protectedThis] {
            protectedThis->didFinishLaunchingProcess(0, IPC::Connection::Identifier { });
        });
        return;
    }

    if (contained) {
        // fail closed, a child that could not be contained must not run free
        if (!::AssignProcessToJobObject(auxiliaryProcessJobObject(isGPUProcess), processInformation.hProcess)) {
            WTFLogAlways("ProcessLauncherWin: could not assign the child to the job object, killing it");
            ::TerminateProcess(processInformation.hProcess, 1);
            ::CloseHandle(processInformation.hThread);
            ::CloseHandle(processInformation.hProcess);
            ::CloseHandle(serverIdentifier);
            return;
        }
    }

    // Don't leak the thread handle.
    ::CloseHandle(processInformation.hThread);

    // We've finished launching the process, message back to the run loop.
    RefPtr<ProcessLauncher> protectedThis(this);
    m_hProcess = Win32Handle::adopt(processInformation.hProcess);
    WTF::ProcessID pid = processInformation.dwProcessId;

    RunLoop::mainSingleton().dispatch([protectedThis, pid, serverIdentifier] {
        protectedThis->didFinishLaunchingProcess(pid, IPC::Connection::Identifier { serverIdentifier });
    });
}

void ProcessLauncher::terminateProcess(const String&)
{
    if (!m_hProcess)
        return;

    ::TerminateProcess(m_hProcess.get(), 0);
}

void ProcessLauncher::platformInvalidate()
{
    m_hProcess = { };
}

} // namespace WebKit
