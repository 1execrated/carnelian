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
#include <cstdlib>
#include <shlwapi.h>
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
static HANDLE auxiliaryProcessJobObject()
{
    static HANDLE job = [] {
        HANDLE handle = ::CreateJobObjectW(nullptr, nullptr);
        if (!handle) {
            WTFLogAlways("ProcessLauncherWin: could not create the auxiliary job object");
            return static_cast<HANDLE>(nullptr);
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info { };
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!::SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
            WTFLogAlways("ProcessLauncherWin: could not configure the auxiliary job object");
            ::CloseHandle(handle);
            return static_cast<HANDLE>(nullptr);
        }

        // tier 1 containment, renderers get no say over the session: no clipboard, no desktop, no system
        // parameter or display setting changes, no global atoms. the web process still needs its own
        // window station for gdi fonts, so the desktop restriction is deliberately left out.
        // default on after the 10 minute mse gate and speedometer passed under them on 2026.11.18,
        // WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS turns them back off for comparison.
        if (!getenv("WEBKIT_NO_PROCESS_JOB_UIRESTRICTIONS")) {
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
    }();
    return job;
}

void ProcessLauncher::launchProcess()
{
    // First, create the server and client identifiers.
    HANDLE serverIdentifier, clientIdentifier;
    if (!IPC::createServerAndClientIdentifiers(serverIdentifier, clientIdentifier)) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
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
    bool contained = jobObjectContainmentEnabled() && auxiliaryProcessJobObject();
    LPPROC_THREAD_ATTRIBUTE_LIST attributeList = nullptr;
    STARTUPINFOEXW startupInfoEx { };
    if (contained) {
        SIZE_T attributeListSize = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeListSize);
        attributeList = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(::HeapAlloc(::GetProcessHeap(), 0, attributeListSize));
        if (attributeList && ::InitializeProcThreadAttributeList(attributeList, 1, 0, &attributeListSize)) {
            HANDLE inheritHandles[] = { clientIdentifier };
            if (!::UpdateProcThreadAttribute(attributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inheritHandles, sizeof(inheritHandles), nullptr, nullptr)) {
                ::DeleteProcThreadAttributeList(attributeList);
                ::HeapFree(::GetProcessHeap(), 0, attributeList);
                attributeList = nullptr;
            }
        } else if (attributeList) {
            ::HeapFree(::GetProcessHeap(), 0, attributeList);
            attributeList = nullptr;
        }
        startupInfoEx.StartupInfo.cb = sizeof(startupInfoEx);
        startupInfoEx.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
        startupInfoEx.StartupInfo.wShowWindow = SW_HIDE;
        startupInfoEx.lpAttributeList = attributeList;
        DWORD flags = attributeList ? EXTENDED_STARTUPINFO_PRESENT : 0;
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, flags, 0, 0, attributeList ? &startupInfoEx.StartupInfo : &startupInfo, &processInformation);
    } else
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, 0, 0, 0, &startupInfo, &processInformation);

    if (attributeList) {
        ::DeleteProcThreadAttributeList(attributeList);
        ::HeapFree(::GetProcessHeap(), 0, attributeList);
    }

    // We can now close the client identifier handle.
    ::CloseHandle(clientIdentifier);

    if (!result) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

    if (contained) {
        // fail closed, a child that could not be contained must not run free
        if (!::AssignProcessToJobObject(auxiliaryProcessJobObject(), processInformation.hProcess)) {
            WTFLogAlways("ProcessLauncherWin: could not assign the child to the job object, killing it");
            ::TerminateProcess(processInformation.hProcess, 1);
            ::CloseHandle(processInformation.hThread);
            ::CloseHandle(processInformation.hProcess);
            ::CloseHandle(clientIdentifier);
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
