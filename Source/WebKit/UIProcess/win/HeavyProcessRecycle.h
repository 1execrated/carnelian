/*
 * Copyright (C) 2026 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#if PLATFORM(WIN)

#include <windows.h>
#include <psapi.h>
#include <cstdlib>
#include <wtf/ProcessID.h>

namespace WebKit {

// carnelian row 58 floor (M:/plan/issues.md addendum 4): a web process that hosted a heavy page
// keeps its retained documents alive indefinitely when a navigation stays in-process - upstream
// treats site-less targets (about:, data:) as same-origin and same-site navigations never swap,
// and the retained documents hold native refs that no cache prune and no gc can reach (measured:
// the youtube watch document sits at refs=14 after teardown and survives sustained gc pressure;
// only process exit frees it - gcfloor1 returned 429 mb when the process was suspended and
// pruned). this helper is the shared heaviness test for the two recycle hooks: the navigation
// swap decision in WebProcessPool::processForNavigationInternal and the suspension decision in
// WebPageProxy::suspendCurrentPageIfPossible. it reads the process's private commit with one
// cheap GetProcessMemoryInfo call (no region walk) at navigation time. the threshold defaults to
// 256 mb of private commit - a fresh process measures ~100-150 mb, a process carrying a retained
// heavy document measures ~760-1000 mb - and is overridable with WEBKIT_HEAVY_PROCESS_COMMIT_MB
// for testing.
inline bool carnelianProcessIsHeavyForNavigationRecycle(ProcessID processID)
{
    static const size_t thresholdBytes = [] {
        if (const char* env = getenv("WEBKIT_HEAVY_PROCESS_COMMIT_MB")) {
            if (unsigned mb = static_cast<unsigned>(atoi(env)))
                return static_cast<size_t>(mb) * 1024 * 1024;
        }
        return static_cast<size_t>(256) * 1024 * 1024;
    }();

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(processID));
    if (!process)
        return false;
    PROCESS_MEMORY_COUNTERS_EX counters { sizeof(counters) };
    BOOL ok = K32GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    CloseHandle(process);
    return ok && counters.PrivateUsage >= thresholdBytes;
}

} // namespace WebKit

#endif // PLATFORM(WIN)
