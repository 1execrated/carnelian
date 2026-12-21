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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS AS IS''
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
#include <cstdio>
#include <cstdlib>

// Diagnostic traces are opt-in. They used to write to a fixed M:/logs path on every one of these code paths, which
// is an absolute path a user machine does not have, unbacked file growth, and on the frame and video paths real I/O
// in the hot loop. Set WEBKIT_TRACE_DIR to a directory to get them; without it nothing is written and nothing is
// opened. One guarded definition so a patched header and a patched source can share a translation unit.
#ifndef WEBKIT_DIAGNOSTIC_TRACE_FILE
#define WEBKIT_DIAGNOSTIC_TRACE_FILE
inline FILE* diagnosticTraceFile(const char* topic)
{
    static const char* directory = getenv("WEBKIT_TRACE_DIR");
    if (!directory || !*directory)
        return nullptr;
    // Optional allowlist: WEBKIT_TRACE_TOPICS="seek-log,stage2-bridge" restricts writing to the named
    // topics only, so a cheap trace can be captured without the per-frame topics file I/O perturbing
    // the timing being measured. Unset means every topic is written, exactly as before.
    static const char* topics = getenv("WEBKIT_TRACE_TOPICS");
    if (topics && *topics) {
        size_t topicLength = strlen(topic);
        bool allowed = false;
        for (const char* token = topics; *token && !allowed;) {
            const char* comma = strchr(token, ',');
            size_t tokenLength = comma ? static_cast<size_t>(comma - token) : strlen(token);
            if (tokenLength == topicLength && !strncmp(token, topic, topicLength))
                allowed = true;
            if (!comma)
                break;
            token = comma + 1;
        }
        if (!allowed)
            return nullptr;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/%s.txt", directory, topic);
    return fopen(path, "a");
}
#endif

#include "WebPageProxy.h"
#include "WebProcessPool.h"
#include "ProcessMemoryAccount.h"

#include "WebMemoryPressureHandler.h"
#include "WebProcessCreationParameters.h"
#include <WebCore/NotImplemented.h>

#if ENABLE(REMOTE_INSPECTOR)
#include "AutomationClientWin.h"
#include <JavaScriptCore/RemoteInspector.h>
#include <JavaScriptCore/RemoteInspectorServer.h>
#include <WebCore/WebCoreBundleWin.h>
#include <wtf/text/StringToIntegerConversion.h>
#endif

namespace WebKit {

#if ENABLE(REMOTE_INSPECTOR)
static void initializeRemoteInspectorServer(StringView address)
{
    if (Inspector::RemoteInspectorServer::singleton().isRunning())
        return;

    auto pos = address.find(':');
    if (pos == notFound)
        return;

    auto host = address.left(pos);
    auto port = parseInteger<uint16_t>(address.substring(pos + 1));
    if (!port)
        return;

    auto backendCommands = WebCore::webKitBundlePath({ "WebKit.Resources"_s, "WebInspectorUI"_s, "Protocol"_s, "InspectorBackendCommands.js"_s });
    Inspector::RemoteInspector::singleton().setBackendCommandsPath(backendCommands);
    Inspector::RemoteInspectorServer::singleton().start(host.utf8(), port.value());
}
#endif

void WebProcessPool::platformInitialize(NeedsGlobalStaticInitialization)
{
    WebKit::installMemoryPressureHandler();

    ProcessMemoryAccount::startIfEnabled([this]() -> Vector<ProcessID> {
        Vector<ProcessID> processIDs;
        for (auto& process : m_processes) {
            if (auto processID = process->processID())
                processIDs.append(processID);
        }
        if (auto* gpuProcess = this->gpuProcess()) {
            if (auto processID = gpuProcess->processID())
                processIDs.append(processID);
        }
        for (auto& networkProcess : NetworkProcessProxy::allNetworkProcesses()) {
            if (auto processID = networkProcess->processID())
                processIDs.append(processID);
        }
        return processIDs;
    }, [this]() {
        // the acting half of the budget, in the order the roadmap wrote down: background processes first, and never
        // the page a person is looking at. the gpu process is not asked either, because what it holds is the frames
        // on screen and releasing those is a dropped frame rather than a saved megabyte.
        //
        // this used to ask every web process, which is the one thing the policy forbids. the distinction inside the
        // web process (visible page takes the conservative release) cannot help when the release itself is what
        // evicts the decoded frames a playing page is about to show.
        unsigned tapped = 0;
        unsigned skippedVisible = 0;
        char detail[256];
        size_t used = 0;
        detail[0] = 0;
        for (auto& process : m_processes) {
            if (process->state() != AuxiliaryProcessProxy::State::Running)
                continue;
            // the diagnostic column: the pid and what the proxy says about its pages, so a run can tell "the ladder
            // chose not to tap" from "the page was never marked visible in the first place".
            unsigned pageVisible = 0;
            unsigned pageCount = 0;
            for (Ref page : process->pages()) {
                pageCount++;
                if (page->isViewVisible())
                    pageVisible++;
            }
            int written = snprintf(detail + used, sizeof(detail) - used, " %d:v%u/p%u/%u", (int)process->coreProcessIdentifier().toUInt64(), process->visiblePageCount(), pageVisible, pageCount);
            if (written > 0 && used + (size_t)written < sizeof(detail))
                used += (size_t)written;
            // the decision comes from the pages themselves, not from the process-wide counter. measured: a page in the
            // foreground reported isViewVisible() == 1 while WebProcessProxy::visiblePageCount() still read 0, because
            // that counter is a token taken when the activity state *transitions* and a page can become visible while
            // the process is not yet attached. asking the page cannot disagree with the page.
            if (pageVisible) {
                skippedVisible++;
                continue;
            }
            process->releaseMemory([] { });
            tapped++;
        }
        // the second half of the policy, and the only half that returns real memory: a release inside a live document
        // is measured at about 8 mb, because the heap and the decoded resources belong to the document. a page that has
        // been out of sight for twenty seconds gives up the document instead, shows a plain notice, and reloads itself
        // when its window is on screen again. the page decides, and says why: visible, visible recently, a navigation in
        // flight, or not a page that can be replaced.
        unsigned suspended = 0;
        char suspension[192];
        size_t suspensionUsed = 0;
        suspension[0] = 0;
        for (auto& process : m_processes) {
            if (process->state() != AuxiliaryProcessProxy::State::Running)
                continue;
            for (Ref page : process->pages()) {
                auto result = page->suspendForMemoryPressure();
                if (result == WebPageProxy::MemorySuspensionResult::Suspended)
                    suspended++;
                // why a page was left alone belongs on the record: the first version of this refused every live page
                // with a reason nobody could see, and the count read zero for a run that looked healthy.
                static const char* const names[] = { "suspended", "already", "no-frame", "visible", "recent", "pending", "not-navigable" };
                int written = snprintf(suspension + suspensionUsed, sizeof(suspension) - suspensionUsed, " %d:%s",
                    (int)process->coreProcessIdentifier().toUInt64(), names[(unsigned)result]);
                if (written > 0 && suspensionUsed + (size_t)written < sizeof(suspension))
                    suspensionUsed += (size_t)written;
            }
        }
        // the decision goes in the same file as every other ui side failure, so a gate can read whether the ladder
        // ran or whether the browser chose to do nothing and said so.
        if (FILE* file = diagnosticTraceFile("ui-errors")) {
            SYSTEMTIME now;
            GetLocalTime(&now);
            fprintf(file, "%02u:%02u:%02u.%03u memory policy: tapped=%u skippedVisible=%u suspended=%u%s%s\n",
                now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, tapped, skippedVisible, suspended, detail, suspension);
            fclose(file);
        }
    });

#if ENABLE(REMOTE_INSPECTOR)
    if (const char* address = getenv("WEBKIT_INSPECTOR_SERVER"))
        initializeRemoteInspectorServer(StringView::fromLatin1(address));

    // Currently the socket port Remote Inspector can have only one client at most.
    // Therefore, if multiple process pools are created, the first one is targeted and the second and subsequent ones are ignored.
    if (!Inspector::RemoteInspector::singleton().client())
        setAutomationClient(WTF::makeUnique<AutomationClient>(*this));
#endif
}

void WebProcessPool::platformInitializeNetworkProcess(NetworkProcessCreationParameters&)
{
    notImplemented();
}

void WebProcessPool::platformInitializeWebProcess(const WebProcessProxy&, WebProcessCreationParameters&)
{
    notImplemented();
}

void WebProcessPool::platformInvalidateContext()
{
    notImplemented();
}

void WebProcessPool::platformResolvePathsForSandboxExtensions()
{
}

} // namespace WebKit
