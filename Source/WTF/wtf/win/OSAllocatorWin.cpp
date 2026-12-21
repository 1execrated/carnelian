/*
 * Copyright (C) 2010, 2014 Apple Inc. All rights reserved.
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
#include <wtf/OSAllocator.h>

#include <windows.h>
#include <wtf/Assertions.h>
#include <wtf/DataLog.h>
#include <wtf/MathExtras.h>
#include <wtf/PageBlock.h>
#include <wtf/SoftLinking.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>

// Diagnostic traces are opt-in, the same rule as every other trace in this tree: nothing is opened and nothing is
// written unless WEBKIT_TRACE_DIR names a directory. This definition is the one from WebCore/Modules/mediasource/
// SourceBuffer.cpp, guarded so a patched header and a patched source can share a translation unit.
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

SOFT_LINK_LIBRARY(kernelbase)
SOFT_LINK_OPTIONAL(kernelbase, VirtualAlloc2, void*, WINAPI, (HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG))

namespace WTF {

// --- who commits the big regions -------------------------------------------------------------------------------
//
// issues.md 41: every process in the tree carries ~200 mb of private committed memory that it never writes - 225.1 mb
// of committed private regions in carnelian.exe with 0.2 mb written, 219.8 in WebKitNetworkProcess with 0.4, in a
// 128.0 mb region plus a ~62 mb one, the same sizes in a process with no page and no renderer at all. Five processes
// is ~1 gb of the 2.2 gb the tree commits, which is commit charge, and commit charge is what runs a 4 gb box out.
//
// guessing the owner is what this project has already spent sessions on, so this names it instead. Every large
// reservation and commit in the engine ends in this file, and the stack is printed the way the crash log prints
// frames - image + offset - so M:/tmp/symframes.py resolves it against the shipped pdbs with no debugger.
//
// the sizes to look for are 128 mb and ~62 mb. a 128 mb *commit* whose bytes are never touched is the shape the
// measurement found, and the two candidate mechanisms are a reserveAndCommit of that size and a protect() over a
// reserved range: since upstream 912cfd18d9b, tryProtect() commits each region it walks (bug 315080, VirtualProtect
// fails on a reserved-only region), so a protect over a big reservation commits the whole thing as a side effect.
// that is why tryProtect logs how many bytes it committed that were not committed when it was called.
static constexpr size_t largeCommitThreshold = 256 * 1024;

static void traceLargeCommit(const char* kind, size_t bytes, void* requested, void* result, size_t committedByCall)
{
    if (bytes < largeCommitThreshold)
        return;
    FILE* file = diagnosticTraceFile("largecommit");
    if (!file)
        return;

    void* frames[48];
    USHORT count = RtlCaptureStackBackTrace(1, 48, frames, nullptr);
    fprintf(file, "%s bytes=%zu at=%p -> %p pid=%lu committed_by_call=%zu frames=%u\n",
        kind, bytes, requested, result, static_cast<unsigned long>(GetCurrentProcessId()), committedByCall,
        static_cast<unsigned>(count));
    for (USHORT i = 0; i < count; ++i) {
        char module[64] = "anon";
        unsigned long long offset = 0;
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(frames[i], &info, sizeof(info)) == sizeof(info) && info.AllocationBase) {
            auto moduleBase = static_cast<char*>(info.AllocationBase);
            offset = static_cast<unsigned long long>(static_cast<char*>(frames[i]) - moduleBase);
            wchar_t path[MAX_PATH];
            if (GetModuleFileNameW(static_cast<HMODULE>(info.AllocationBase), path, MAX_PATH)) {
                wchar_t* slash = wcsrchr(path, L'\\');
                WideCharToMultiByte(CP_UTF8, 0, slash ? slash + 1 : path, -1, module, sizeof(module), nullptr, nullptr);
            }
        }
        fprintf(file, "  #%u %p %s+0x%llx\n", static_cast<unsigned>(i), frames[i], module, offset);
    }
    fclose(file);
}

static inline DWORD protection(bool writable, bool executable)
{
    return executable ?
        (writable ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ) :
        (writable ? PAGE_READWRITE : PAGE_READONLY);
}

void* OSAllocator::tryReserveUncommitted(size_t bytes, Usage, void* address, bool writable, bool executable, bool, unsigned)
{
    return VirtualAlloc(address, bytes, MEM_RESERVE, protection(writable, executable));
}

void* OSAllocator::reserveUncommitted(size_t bytes, Usage usage, void* address, bool writable, bool executable, bool jitCageEnabled, unsigned numGuardPagesToAddOnEachEnd)
{
    void* result = tryReserveUncommitted(bytes, usage, address, writable, executable, jitCageEnabled, numGuardPagesToAddOnEachEnd);
    RELEASE_ASSERT(result);
    return result;
}

void* OSAllocator::tryReserveUncommittedAligned(size_t bytes, size_t alignment, Usage usage, void* address, bool writable, bool executable, bool, unsigned)
{
    ASSERT(hasOneBitSet(alignment) && alignment >= pageSize());

    if (VirtualAlloc2Ptr()) {
        MEM_ADDRESS_REQUIREMENTS addressReqs = { };
        MEM_EXTENDED_PARAMETER param = { };
        addressReqs.Alignment = alignment;
        param.Type = MemExtendedParameterAddressRequirements;
        param.Pointer = &addressReqs;
        void* result = VirtualAlloc2Ptr()(nullptr, address, bytes, MEM_RESERVE, protection(writable, executable), &param, 1);
        return result;
    }

    void* result = tryReserveUncommitted(bytes + alignment, usage, address);
    // There's no way to release the reserved memory on Windows, from what I can tell as the whole segment has to be released at once.
    char* aligned = reinterpret_cast<char*>(roundUpToMultipleOf(alignment, reinterpret_cast<uintptr_t>(result)));
    return aligned;
}

void* OSAllocator::tryReserveAndCommit(size_t bytes, Usage, void* address, bool writable, bool executable, bool, unsigned)
{
    void* result = VirtualAlloc(address, bytes, MEM_RESERVE | MEM_COMMIT, protection(writable, executable));
    traceLargeCommit("reserveAndCommit", bytes, address, result, result ? bytes : 0);
    return result;
}

void* OSAllocator::reserveAndCommit(size_t bytes, Usage usage, void* address, bool writable, bool executable, bool jitCageEnabled, unsigned numGuardPagesToAddOnEachEnd)
{
    void* result = tryReserveAndCommit(bytes, usage, address, writable, executable, jitCageEnabled, numGuardPagesToAddOnEachEnd);
    RELEASE_ASSERT(result);
    return result;
}

void OSAllocator::commit(void* address, size_t bytes, bool writable, bool executable)
{
    void* result = VirtualAlloc(address, bytes, MEM_COMMIT, protection(writable, executable));
    traceLargeCommit("commit", bytes, address, result, result ? bytes : 0);
    if (!result)
        CRASH();
}

void OSAllocator::decommit(void* address, size_t bytes)
{
    // Symmetric decommit on Windows. MEM_DECOMMIT releases both physical pages
    // and Windows commit charge. The matching OSAllocator::commit() call must
    // happen before any re-access; touching a decommitted page faults.
    //
    // Unlike POSIX, Windows has yet another metrics (commit charge), and even though
    // there is no physical backing pages, commit charge has low hard limit.
    //
    // To workaround this limit, Windows is explicitly decommiting and explicitly committing.
    if (!bytes)
        return;

    bool result = VirtualFree(address, bytes, MEM_DECOMMIT);
    if (!result)
        CRASH();
}

void OSAllocator::releaseDecommitted(void* address, size_t bytes, unsigned)
{
    // See comment in OSAllocator::decommit(). Similarly, when bytes is 0, we
    // don't want to release anything. So, don't call VirtualFree() below.
    if (!bytes)
        return;
    // According to http://msdn.microsoft.com/en-us/library/aa366892(VS.85).aspx,
    // dwSize must be 0 if dwFreeType is MEM_RELEASE.
    bool result = VirtualFree(address, 0, MEM_RELEASE);
    if (!result)
        CRASH();
}

void OSAllocator::hintMemoryNotNeededSoon(void*, size_t)
{
}

static bool tryCommitWithRetry(void* address, size_t bytes, DWORD protection)
{
    // A commit that hits the commit limit is retried the way libpas does it, with the same numbers
    // (virtual_alloc_with_retry in pas_page_malloc.c).
    constexpr unsigned maxRetries = 10;
    constexpr DWORD retryDelayMS = 50;
    for (unsigned retry = 0; ; ++retry) {
        if (VirtualAlloc(address, bytes, MEM_COMMIT, protection))
            return true;
        DWORD error = GetLastError();
        if (error != ERROR_COMMITMENT_LIMIT && error != ERROR_NOT_ENOUGH_MEMORY)
            return false;
        if (retry == maxRetries)
            return false;
        Sleep(retryDelayMS);
    }
}

bool OSAllocator::tryProtect(void* address, size_t bytes, bool readable, bool writable)
{
    if (!bytes)
        return true;
    if (!readable && !writable) {
        MEMORY_BASIC_INFORMATION pageInfo;
        SIZE_T queried = VirtualQuery(address, &pageInfo, sizeof(pageInfo));
        if (!queried)
            return false;
        // Assert that the region size is at least the size we're trying to protect.
        ASSERT(pageInfo.RegionSize >= bytes);
        if (pageInfo.RegionSize < bytes) {
            // if the region size is less than the size we're trying to protect, return false.
            return false;
        }
        if (pageInfo.State == MEM_FREE) {
            // Memory is not reserved, so its reserved as noaccess.
            return VirtualAlloc(address, bytes, MEM_RESERVE, PAGE_NOACCESS);
        }
        if (pageInfo.State == MEM_RESERVE) {
            // Memory is reserved, so its already noaccess.
            return true;
        }
        if (pageInfo.State == MEM_COMMIT) {
            // Memory is committed, so its protection is flipped to noaccess.
            DWORD oldProtection;
            return VirtualProtect(address, bytes, PAGE_NOACCESS, &oldProtection);
        }
        return false;
    }
    DWORD protection = 0;
    if (readable) {
        if (writable)
            protection = PAGE_READWRITE;
        else
            protection = PAGE_READONLY;
    }

    // VirtualAlloc(MEM_COMMIT) cannot span multiple MEM_RESERVE regions, so walk
    // the range with VirtualQuery and commit one region at a time. See 306171@main.
    size_t totalSeen = 0;
    size_t committedByThisCall = 0;
    char* currentPtr = static_cast<char*>(address);
    while (totalSeen < bytes) {
        MEMORY_BASIC_INFORMATION memInfo;
        if (!VirtualQuery(currentPtr, &memInfo, sizeof(memInfo)))
            return false;
        ASSERT(memInfo.RegionSize > 0);
        ASSERT(static_cast<char*>(memInfo.BaseAddress) == currentPtr);
        size_t chunkSize = std::min(static_cast<size_t>(memInfo.RegionSize), bytes - totalSeen);
        // This walk is upstream 912cfd18d9b (bug 315080): VirtualProtect fails on a reserved-only region, so the
        // protection change is done with VirtualAlloc(MEM_COMMIT) instead. The side effect is a commit, and a commit
        // is commit charge - so a protect over a big reservation silently costs the memory that reservation was
        // careful not to spend, and the pages stay zero because nobody meant to write them. Counting it here is how
        // that stops being an inference.
        bool wasCommitted = memInfo.State == MEM_COMMIT;
        if (!tryCommitWithRetry(currentPtr, chunkSize, protection))
            return false;
        if (!wasCommitted)
            committedByThisCall += chunkSize;
        currentPtr += chunkSize;
        totalSeen += chunkSize;
    }
    if (committedByThisCall)
        traceLargeCommit("protect", bytes, address, address, committedByThisCall);
    return true;
}

void OSAllocator::protect(void* address, size_t bytes, bool readable, bool writable)
{
    if (bool result = tryProtect(address, bytes, readable, writable); !result) [[unlikely]] {
        dataLogLn("mprotect failed: ", static_cast<int>(GetLastError()));
        RELEASE_ASSERT_NOT_REACHED();
    }
}

void OSAllocator::zeroFill(void* base, size_t size)
{
    memset(base, 0, size);
}

} // namespace WTF
