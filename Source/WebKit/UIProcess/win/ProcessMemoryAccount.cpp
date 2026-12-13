/*
 * Copyright (C) 2026 carnelian
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1.  Redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer.
 * 2.  Redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS "AS IS" AND ANY
 * EXPRESS OR IMPLIED WARRANTIES ARE DISCLAIMED.
 */

#include "config.h"
#include "ProcessMemoryAccount.h"

#if PLATFORM(WIN)

#include <cstdio>
#include <cstdlib>
#include <windows.h>
#include <psapi.h>
#include <wtf/MainThread.h>
#include <wtf/MonotonicTime.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/WTFString.h>
#include <wtf/RunLoop.h>

namespace WebKit {

namespace {

struct ProcessMemory {
    size_t workingSet { 0 };
    size_t privateWorkingSet { 0 };
    size_t commit { 0 };
};

// private working set, the task manager number. sums the pages that are resident and not shared with any
// other process, which needs a per page query rather than one counter. same walk as plan/spike/memtool.cpp.
size_t queryPrivateWorkingSet(HANDLE process)
{
    SYSTEM_INFO systemInfo { };
    GetSystemInfo(&systemInfo);
    const size_t pageSize = systemInfo.dwPageSize;

    size_t privateBytes = 0;
    Vector<unsigned char> buffer(pageSize * 512);

    unsigned char* address = nullptr;
    MEMORY_BASIC_INFORMATION info { };
    while (VirtualQueryEx(process, address, &info, sizeof(info)) == sizeof(info)) {
        if (info.State == MEM_COMMIT && (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0) {
            size_t remaining = info.RegionSize;
            unsigned char* regionStart = static_cast<unsigned char*>(info.BaseAddress);
            size_t pagesPerChunk = std::max<size_t>(1, buffer.size() / sizeof(PSAPI_WORKING_SET_EX_INFORMATION));
            auto* entries = reinterpret_cast<PSAPI_WORKING_SET_EX_INFORMATION*>(buffer.mutableSpan().data());

            while (remaining > 0) {
                size_t pages = std::min(remaining / pageSize, pagesPerChunk);
                if (!pages)
                    break;
                for (size_t i = 0; i < pages; i++)
                    entries[i].VirtualAddress = regionStart + i * pageSize;
                if (QueryWorkingSetEx(process, entries, static_cast<DWORD>(pages * sizeof(PSAPI_WORKING_SET_EX_INFORMATION)))) {
                    for (size_t i = 0; i < pages; i++) {
                        if (entries[i].VirtualAttributes.Valid && !entries[i].VirtualAttributes.Shared)
                            privateBytes += pageSize;
                    }
                }
                regionStart += pages * pageSize;
                remaining -= pages * pageSize;
            }
        }
        unsigned char* next = static_cast<unsigned char*>(info.BaseAddress) + info.RegionSize;
        if (next <= address)
            break;
        address = next;
    }
    return privateBytes;
}

std::optional<ProcessMemory> memoryForProcess(ProcessID processID)
{
    HANDLE handle = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, static_cast<DWORD>(processID));
    if (!handle)
        return std::nullopt;
    PROCESS_MEMORY_COUNTERS_EX counters { };
    counters.cb = sizeof(counters);
    ProcessMemory memory;
    bool ok = GetProcessMemoryInfo(handle, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    if (ok) {
        memory.workingSet = counters.WorkingSetSize;
        memory.commit = counters.PrivateUsage;
        memory.privateWorkingSet = queryPrivateWorkingSet(handle);
    }
    CloseHandle(handle);
    if (!ok)
        return std::nullopt;
    return memory;
}

class Sampler {
public:
    Sampler(ProcessMemoryAccount::ProcessIdentityProvider&& provider, ProcessMemoryAccount::PressureHandler&& pressureHandler, String&& logPath, size_t ceilingBytes, Seconds interval)
        : m_provider(WTF::move(provider))
        , m_pressureHandler(WTF::move(pressureHandler))
        , m_logPath(WTF::move(logPath))
        , m_ceilingBytes(ceilingBytes)
        , m_interval(interval)
        , m_timer(RunLoop::mainSingleton(), "ProcessMemoryAccount"_s, [this] {
            sample();
        })
    {
        m_timer.startRepeating(m_interval);
    }

    void sample()
    {
        ASSERT(isMainThread());
        auto logPath = m_logPath.utf8();
        auto file = fopen(reinterpret_cast<const char*>(logPath.data()), "a");
        if (!file)
            return;
        size_t totalWorkingSet = 0;
        size_t totalPrivateWorkingSet = 0;
        size_t totalCommit = 0;
        unsigned processCount = 0;
        unsigned failureCount = 0;
        StringBuilder detail;

        auto addProcessMemory = [&](ProcessID processID) {
            auto counters = memoryForProcess(processID);
            if (!counters) {
                failureCount++;
                return;
            }
            totalWorkingSet += counters->workingSet;
            totalPrivateWorkingSet += counters->privateWorkingSet;
            totalCommit += counters->commit;
            processCount++;
            if (!detail.isEmpty())
                detail.append(' ');
            detail.append(processID, '/', counters->privateWorkingSet / (1024 * 1024));
        };

        addProcessMemory(GetCurrentProcessId());
        for (auto processID : m_provider())
            addProcessMemory(processID);

        // the 1 gb ceiling is summed private working set: total working set counts every process's shared
        // pages again and reads a browser holding 640 mb of its own as over budget.
        bool overCeiling = m_ceilingBytes && totalPrivateWorkingSet > m_ceilingBytes;

        // the policy, which is the half this file did not have. one sample over the ceiling is noise, two in
        // a row is a browser that will not come back under it by itself. frees are not free either, so a
        // release runs at most once every thirty seconds: asking every process to drop its caches while a
        // video plays costs a refill, and a browser that spends its time refilling is slower, not smaller.
        bool released = false;
        auto pressureTime = MonotonicTime::now();
        if (overCeiling)
            ++m_consecutiveOverCeiling;
        else
            m_consecutiveOverCeiling = 0;
        if (m_consecutiveOverCeiling >= 2 && m_pressureHandler
            && (m_lastReleaseTime.isNaN() || pressureTime - m_lastReleaseTime > 30_s)) {
            m_lastReleaseTime = pressureTime;
            released = true;
            m_pressureHandler();
        }

        fprintf(file, "t=%.0f total_ws=%zu privWS=%zu commit=%zu procs=%u failed=%u over=%d ceiling_mb=%zu released=%d detail=[%s]\n",
            MonotonicTime::now().secondsSinceEpoch().milliseconds() / 1000.0,
            totalWorkingSet / (1024 * 1024), totalPrivateWorkingSet / (1024 * 1024),
            totalCommit / (1024 * 1024), processCount, failureCount, overCeiling ? 1 : 0, m_ceilingBytes / (1024 * 1024),
            released ? 1 : 0,
            reinterpret_cast<const char*>(detail.toString().utf8().data()));
        fclose(file);
    }

private:
    ProcessMemoryAccount::ProcessIdentityProvider m_provider;
    ProcessMemoryAccount::PressureHandler m_pressureHandler;
    unsigned m_consecutiveOverCeiling { 0 };
    MonotonicTime m_lastReleaseTime;
    String m_logPath;
    size_t m_ceilingBytes { 0 };
    Seconds m_interval;
    RunLoop::Timer m_timer;
};

} // namespace

void ProcessMemoryAccount::startIfEnabled(ProcessIdentityProvider&& provider, PressureHandler&& pressureHandler)
{
    auto* logSetting = getenv("WEBKIT_PROCESS_MEMORY_LOG");
    if (!logSetting || !*logSetting)
        return;
    auto path = String::fromUTF8(logSetting);
    if (path == "1"_s)
        path = "M:/logs/process-memory.txt"_s;

    size_t ceilingBytes = 0;
    if (auto* limitSetting = getenv("WEBKIT_PROCESS_MEMORY_LIMIT_MB"))
        ceilingBytes = static_cast<size_t>(atoi(limitSetting)) * 1024 * 1024;

    static Sampler* sampler = new Sampler(WTF::move(provider), WTF::move(pressureHandler), WTF::move(path), ceilingBytes, 15_s);
    UNUSED_PARAM(sampler);
}

void ProcessMemoryAccount::stop()
{
}

} // namespace WebKit

#endif // PLATFORM(WIN)
