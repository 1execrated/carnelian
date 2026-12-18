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
#include <cstdio>
#include <cstdlib>
#include <shlwapi.h>
#include <aclapi.h>
#include <dbghelp.h>
#include <sddl.h>
#include <userenv.h>
#include <winternl.h>
#include <cwchar>
#include <wtf/NeverDestroyed.h>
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
// reproducible media pipeline freeze when applied to it (20 minute soak test, 2026.11.18, on the pre-stage-2
// media path). issue 35 tail, re-tested 2026.12.17 against the current path: the freeze did not reproduce -
// an 8 minute 4k60 loop soak with the restrictions on played the whole way (title counter 96 -> 2045, memory
// flat, M:/logs/gpusoak-samples.txt) and the sandbox gate's media phases are green with them on
// (M:/logs/sandbox-gpuui.log). the gpu process therefore gets the restricted job like every other auxiliary
// process. WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS still drops the restrictions everywhere for comparison, and
// WEBKIT_GPU_JOB_NO_UIRESTRICTIONS keeps just the gpu process on the plain job.
static HANDLE auxiliaryProcessJobObject(bool isGPUProcess)
{
    static HANDLE restrictedJob = createAuxiliaryJobObject(!getenv("WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS"));
    static HANDLE unrestrictedJob = createAuxiliaryJobObject(false);
    if (isGPUProcess && getenv("WEBKIT_GPU_JOB_NO_UIRESTRICTIONS"))
        return unrestrictedJob;
    return restrictedJob;
}

static bool webProcessAppContainerEnabled()
{
    // default flip 2026.12.17 (issue 35): the sandbox is ON unless explicitly opted out. it used to be opt-in
    // behind WEBKIT_PROCESS_APPCONTAINER=1, which meant every ordinary launch ran the renderer with the shell's
    // full privileges - the single largest security gap in the build. the grants the container needs are ensured
    // before the first child launches: the shell checks and self-grants its four trees at startup
    // (core::ensureSandboxAccess in M:/browser/src/core/sandboxaccess.cpp), and deploy.sh --sandbox-acls remains
    // the explicit installer step. WEBKIT_PROCESS_APPCONTAINER=1 still works (it is simply the default now);
    // WEBKIT_NO_APPCONTAINER=1 returns to the old unsandboxed launch for comparison.
    static bool enabled = !getenv("WEBKIT_NO_APPCONTAINER");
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

// A handle crosses a process boundary in this tree by the *receiver* calling
// OpenProcess(PROCESS_DUP_HANDLE, sender) and then DuplicateHandle (Source/WTF/wtf/win/Win32Handle.cpp:112).
// A receiver that runs in an appcontainer is denied that open even on its own parent, because the kernel runs
// the dacl check twice - once for the token's normal sids, once for its restricted sids, and the package sid
// is in the second set. Measured on this box with M:/tmp/acdup.cpp, which launches exactly the container this
// launcher builds: the child is denied with error 5, and one ace naming the package sid with
// PROCESS_DUP_HANDLE makes the same open, the duplicate and a read through it succeed. So an appcontainer
// launch grants that one right, and nothing else, on every process the child can receive a handle from: the
// ui process and the other auxiliary processes (the network process hands over connection handles and file
// mappings directly, and so does the gpu process). The pre-container trust model is unchanged - a receiver
// could always duplicate handles out of its sender - but a container child is still a low integrity token with
// no filesystem access beyond what the acls grant it and which cannot open a process it was not given.
static bool daclGrantsTo(PSID sid, ACCESS_MASK mask, PACL acl)
{
    if (!acl)
        return false;
    ACL_SIZE_INFORMATION info { };
    if (!::GetAclInformation(acl, &info, sizeof(info), AclSizeInformation))
        return false;
    for (DWORD i = 0; i < info.AceCount; i++) {
        void* entry = nullptr;
        if (!::GetAce(acl, i, &entry))
            continue;
        auto* header = static_cast<ACE_HEADER*>(entry);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(entry);
        if ((allowed->Mask & mask) == mask && ::EqualSid(reinterpret_cast<PSID>(&allowed->SidStart), sid))
            return true;
    }
    return false;
}

static bool grantContainerHandleTransfer(HANDLE process, PSID containerSid)
{
    // the pid is only for the log lines; a container that cannot be granted has no other way to say so
    DWORD data = ::GetProcessId(process);
    // GetCurrentProcess() is (HANDLE)-1, which is INVALID_HANDLE_VALUE, so a guard on that value would skip the
    // ui process itself and leave the one process every child must open ungranted. Only null means nothing.
    if (!process || !containerSid)
        return false;

    PACL existingAcl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    DWORD readError = ::GetSecurityInfo(process, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &existingAcl, nullptr, &descriptor);
    if (readError != ERROR_SUCCESS) {
        WTFLogAlways("ProcessLauncherWin: could not read the dacl of pid %lu: error %lu", static_cast<unsigned long>(data), static_cast<unsigned long>(readError));
        return false;
    }

    bool changed = false;
    // the sid in ascii, because a log line takes a char format and %s of a wchar_t would print a pointer
    char containerSidText[192] = "(unprintable)";
    LPWSTR containerSidWide = nullptr;
    if (::ConvertSidToStringSidW(containerSid, &containerSidWide) && containerSidWide) {
        ::WideCharToMultiByte(CP_UTF8, 0, containerSidWide, -1, containerSidText, sizeof(containerSidText), nullptr, nullptr);
        ::LocalFree(containerSidWide);
    }
    bool already = daclGrantsTo(containerSid, PROCESS_DUP_HANDLE, existingAcl);
    WTFLogAlways("ProcessLauncherWin: dacl of pid %lu, container sid %s, already granted: %s", static_cast<unsigned long>(data),
        containerSidText, already ? "yes" : "no");
    if (!already) {
        EXPLICIT_ACCESSW entry { };
        entry.grfAccessPermissions = PROCESS_DUP_HANDLE;
        entry.grfAccessMode = GRANT_ACCESS;
        entry.grfInheritance = NO_INHERITANCE;
        entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        entry.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
        entry.Trustee.ptstrName = reinterpret_cast<LPWCH>(containerSid);

        PACL updatedAcl = nullptr;
        DWORD status = ::SetEntriesInAclW(1, &entry, existingAcl, &updatedAcl);
        if (status == ERROR_SUCCESS) {
            status = ::SetSecurityInfo(process, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updatedAcl, nullptr);
            if (status == ERROR_SUCCESS)
                changed = true;
            else
                WTFLogAlways("ProcessLauncherWin: could not grant the container handle transfer right: error %lu", static_cast<unsigned long>(status));
        } else
            WTFLogAlways("ProcessLauncherWin: could not build the dacl for the container handle transfer: error %lu", static_cast<unsigned long>(status));
        if (updatedAcl)
            ::LocalFree(updatedAcl);
    }
    if (descriptor)
        ::LocalFree(descriptor);
    return changed;
}

// The network and gpu processes a web process may receive handles from. Web processes are not kept: on this
// platform a web process talks to the ui process and to the network process, never to another web process.
static Vector<DWORD>& auxiliaryProcessIDs()
{
    static NeverDestroyed<Vector<DWORD>> ids;
    return ids;
}

static bool& containerChildIsRunning()
{
    static bool running = false;
    return running;
}

static void grantHandleTransfersForContainerChild(PSID containerSid, HANDLE justLaunched)
{
    if (!containerSid)
        return;
    bool uiProcessChanged = grantContainerHandleTransfer(::GetCurrentProcess(), containerSid);
    WTFLogAlways("ProcessLauncherWin: container handle transfer on the ui process: %s", uiProcessChanged ? "ace written" : "already granted (or the dacl could not be read)");
    for (auto pid : auxiliaryProcessIDs()) {
        HANDLE process = ::OpenProcess(READ_CONTROL | WRITE_DAC, FALSE, pid);
        if (!process) {
            WTFLogAlways("ProcessLauncherWin: could not open auxiliary pid %lu to grant it: error %lu", static_cast<unsigned long>(pid), static_cast<unsigned long>(::GetLastError()));
            continue;
        }
        bool changed = grantContainerHandleTransfer(process, containerSid);
        WTFLogAlways("ProcessLauncherWin: container handle transfer on auxiliary pid %lu: %s", static_cast<unsigned long>(pid), changed ? "ace written" : "already granted (or the dacl could not be read)");
        ::CloseHandle(process);
    }
    if (justLaunched)
        grantContainerHandleTransfer(justLaunched, containerSid);
}

// issue 50: the loader searches the inherited DllPath after the exe's folder and before system32, and the kernel
// hands each child a DllPath cached from its parent's creation rather than the parent's current PEB value - measured
// with M:/tmp/scrubspawn.exe: scrubbing the parent's PEB does not change what the child inherits, and neither does
// passing an explicit clean environment block, but writing the CHILD's PEB while it is still suspended does (the
// child's bare-name LoadLibrary("dbghelp.dll") then resolves from system32 instead of the inherited directory).
// on this box every process descends from the vibe app server, whose inherited DllPath is its private python
// `_internal` directory, which carries its own dbghelp.dll, D3DCOMPILER_47.dll, VCRUNTIME140.dll, sqlite3.dll,
// libffi-8.dll, python3.dll - different bytes from the system copies (md5-compared). so a bare-name load of any
// name missing from the exe's folder silently loaded another application's copy, in the shell and in every
// sandboxed child. the launcher therefore creates each child suspended, rewrites the child's DllPath in place to
// name only places this project controls, and only then lets it run. the child exe's own folder is searched
// before DllPath anyway (deploy.sh puts every runtime file there); system32 and the windows folder follow for
// system dlls. the rewrite must stay inside the inherited buffer - see the measurement note in the function.
static void scrubLaunchedProcessDllPath(HANDLE childProcess, const WCHAR* childExePath)
{
    typedef LONG(WINAPI* QueryInformationProcessFn)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (!ntdll || !childProcess || !childExePath)
        return;
    QueryInformationProcessFn query = reinterpret_cast<QueryInformationProcessFn>(
        reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtQueryInformationProcess")));
    if (!query)
        return;
    PROCESS_BASIC_INFORMATION basic { };
    ULONG needed = 0;
    if (query(childProcess, ProcessBasicInformation, &basic, sizeof(basic), &needed) < 0 || !basic.PebBaseAddress) {
        WTFLogAlways("ProcessLauncherWin: could not read the child peb to scrub its dll path");
        return;
    }
    // x64 offsets: PEB+0x20 = ProcessParameters; params+0x50 = DllPath.Length, +0x52 MaximumLength, +0x58 Buffer.
    ULONG_PTR peb = reinterpret_cast<ULONG_PTR>(basic.PebBaseAddress);
    ULONG_PTR params = 0;
    SIZE_T bytes = 0;
    if (!::ReadProcessMemory(childProcess, reinterpret_cast<LPCVOID>(peb + 0x20), &params, sizeof(params), &bytes) || !params) {
        WTFLogAlways("ProcessLauncherWin: could not read the child process parameters to scrub its dll path");
        return;
    }
    USHORT length = 0, maximum = 0;
    ULONG_PTR buffer = 0;
    ::ReadProcessMemory(childProcess, reinterpret_cast<LPCVOID>(params + 0x50), &length, sizeof(length), &bytes);
    ::ReadProcessMemory(childProcess, reinterpret_cast<LPCVOID>(params + 0x52), &maximum, sizeof(maximum), &bytes);
    ::ReadProcessMemory(childProcess, reinterpret_cast<LPCVOID>(params + 0x58), &buffer, sizeof(buffer), &bytes);
    WCHAR before[512] { };
    if (buffer && length && length < sizeof(before))
        ::ReadProcessMemory(childProcess, reinterpret_cast<LPCVOID>(buffer), before, length, &bytes);

    WCHAR childDir[MAX_PATH] { };
    size_t exeLength = wcslen(childExePath);
    if (exeLength >= MAX_PATH)
        return;
    memcpy(childDir, childExePath, (exeLength + 1) * sizeof(WCHAR));
    if (WCHAR* slash = wcsrchr(childDir, L'\\'))
        *slash = 0;
    WCHAR systemDir[MAX_PATH] { };
    WCHAR windowsDir[MAX_PATH] { };
    ::GetSystemDirectoryW(systemDir, MAX_PATH);
    ::GetWindowsDirectoryW(windowsDir, MAX_PATH);

    // issue 50, measured with M:/tmp/scrubrun.exe (logs in M:/logs/scrubrun-np-*.log): the new string must be
    // written IN PLACE into the inherited buffer, updating only DllPath.Length. repointing DllPath.Buffer at a
    // fresh VirtualAllocEx buffer - even with a byte-perfect readback of the new string, length and maximum -
    // crashes the child during early loader init: av in ntdll!wcschr before the first file probe, exit
    // 0xc0000005, reproducible on notepad.exe. the loader keeps a creation-time reference to the original
    // buffer. writing in place loads normally and the scrub takes effect (zero probes into the old directory).
    // so the string has to fit the inherited buffer; try progressively shorter lists, and if none fits log the
    // inherited value loudly and let the child run (a short inherited path is already close to clean; the dirty
    // case this fix exists for is a long path, which always leaves room).
    WCHAR candidate[MAX_PATH * 3] { };
    size_t candidateLength = 0;
    auto buildCandidate = [&](std::initializer_list<const WCHAR*> parts) {
        candidateLength = 0;
        for (const WCHAR* part : parts) {
            size_t partLength = wcslen(part);
            if (!partLength)
                continue;
            if (candidateLength)
                candidate[candidateLength++] = L';';
            memcpy(candidate + candidateLength, part, partLength * sizeof(WCHAR));
            candidateLength += partLength;
        }
        candidate[candidateLength] = 0;
    };
    // the exe's own folder is searched before DllPath anyway, so the fallbacks may drop it without losing cover.
    const std::initializer_list<const WCHAR*> lists[] = {
        { childDir, systemDir, windowsDir },
        { systemDir, windowsDir },
        { systemDir },
    };
    bool scrubbed = false;
    for (auto& list : lists) {
        buildCandidate(list);
        SIZE_T needed = (candidateLength + 1) * sizeof(WCHAR);
        if (needed > maximum)
            continue;
        SIZE_T written = 0;
        USHORT newLength = static_cast<USHORT>(candidateLength * sizeof(WCHAR));
        bool ok = ::WriteProcessMemory(childProcess, reinterpret_cast<LPVOID>(buffer), candidate, needed, &written) && written == needed;
        ok = ok && ::WriteProcessMemory(childProcess, reinterpret_cast<LPVOID>(params + 0x50), &newLength, sizeof(newLength), &written);
        if (ok) {
            WTFLogAlways("ProcessLauncherWin: scrubbed the child's inherited dll path '%ls' -> '%ls' (issue 50)", before, candidate);
            scrubbed = true;
        } else
            WTFLogAlways("ProcessLauncherWin: could not write the child's scrubbed dll path (error %lu)", ::GetLastError());
        break;
    }
    if (!scrubbed)
        WTFLogAlways("ProcessLauncherWin: WARNING could not scrub the child's inherited dll path '%ls' (buffer maximum %u bytes); the child runs with it (issue 50)", before, static_cast<unsigned>(maximum));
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
    // The child's stderr is the only place an auxiliary process can say anything, and it used to be wired up
    // only for an appcontainer launch - so the moment the sandbox was off, the one instrument that explains a
    // child was missing. It is not a sandbox feature: any launch gets it when the variable is set.
    {
        auto* logPath = getenv("WEBKIT_APPCRASH_LOG");
        // Append, not create: every auxiliary process of the tree shares this one path, so a truncating open
        // would have each child erase the last child's last words. Each line the child writes carries its pid.
        if (logPath && *logPath)
            childStandardError = ::CreateFileA(logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        // STARTF_USESTDHANDLES with a null hStdInput hands the child an invalid stdin, which some crt
        // startup paths treat as a failure. Give it a real, empty, inheritable handle instead.
        if (childStandardError != INVALID_HANDLE_VALUE)
            childStandardInput = ::CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    bool wantsHandles = contained || appContainer || childStandardError != INVALID_HANDLE_VALUE;
    unsigned attributeCount = (wantsHandles ? 1u : 0u) + (appContainer ? 1u : 0u);
    LPPROC_THREAD_ATTRIBUTE_LIST attributeList = nullptr;
    STARTUPINFOEXW startupInfoEx { };
    DWORD flags = 0;
    if (attributeCount) {
        SIZE_T attributeListSize = 0;
        ::InitializeProcThreadAttributeList(nullptr, attributeCount, 0, &attributeListSize);
        attributeList = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(::HeapAlloc(::GetProcessHeap(), 0, attributeListSize));
        if (attributeList && ::InitializeProcThreadAttributeList(attributeList, attributeCount, 0, &attributeListSize)) {
            bool ok = true;
            if (wantsHandles) {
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

    // Grant before the child exists: the child's first handle transfer is the network process connection, and
    // it starts retrying the moment it is up, so the acl must already be there.
    if (appContainer)
        grantHandleTransfersForContainerChild(webProcessAppContainerSid(), nullptr);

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
        // issue 50: create suspended so the child's inherited dll path can be scrubbed before its entry point runs.
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, flags | CREATE_SUSPENDED, 0, 0, &startupInfoEx.StartupInfo, &processInformation);
        ::DeleteProcThreadAttributeList(attributeList);
        ::HeapFree(::GetProcessHeap(), 0, attributeList);
    } else
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, CREATE_SUSPENDED, 0, 0, &startupInfo, &processInformation);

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

    // issue 50: the child is still suspended here, so its entry point has not run and no dll has loaded through
    // the inherited path yet. repoint its dll path at the scrubbed list before anything else happens to it.
    // pathStr is the child's full exe path at this point.
    scrubLaunchedProcessDllPath(processInformation.hProcess, pathStr);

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

    // issue 50: the child was created suspended so its dll path could be scrubbed; let it run now. a failed
    // resume is logged and the child is killed rather than left suspended forever holding the ipc pipe.
    if (::ResumeThread(processInformation.hThread) == static_cast<DWORD>(-1)) {
        WTFLogAlways("ProcessLauncherWin: could not resume the child after scrubbing its dll path (error %lu), killing it", ::GetLastError());
        ::TerminateProcess(processInformation.hProcess, 1);
    }
    // Don't leak the thread handle.
    ::CloseHandle(processInformation.hThread);

    if (appContainer)
        containerChildIsRunning() = true;
    else {
        // A process launched after the container child needs the same ace, or the child cannot duplicate a
        // handle out of it. A network process restart is the ordinary way that happens.
        if (containerChildIsRunning())
            grantHandleTransfersForContainerChild(webProcessAppContainerSid(), processInformation.hProcess);
        if (m_launchOptions.processType != ProcessType::Web) {
            auxiliaryProcessIDs().append(processInformation.dwProcessId);
            if (auxiliaryProcessIDs().size() > 32)
                auxiliaryProcessIDs().removeAt(0);
        }
    }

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
