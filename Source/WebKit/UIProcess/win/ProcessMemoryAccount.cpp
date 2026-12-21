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


#include <array>
#include "ProcessMemoryAccount.h"

#if PLATFORM(WIN)

#include <atomic>
#include <cerrno>
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <wchar.h>
#include <wtf/Condition.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/Threading.h>
#include <wtf/MonotonicTime.h>
#include <wtf/Seconds.h>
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
    // one scratch buffer for the life of the sampler thread, not a fresh 2 mb alloc per process per tick:
    // the alloc and free pair was itself churn the allocator's scavenger thread had to chase (issue 28).
    // only the sampler thread ever calls this.
    static Vector<unsigned char> buffer;
    if (buffer.size() < pageSize * 512)
        buffer.resize(pageSize * 512);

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

static std::optional<ProcessMemory> memoryForProcess(ProcessID, bool walkPrivate);

// the ceiling is a number for the whole browser a person is running, not for one process pool. two windows are two
// pools, each with its own sampler, and each one saw only its own ~600 mb and reported under budget while the pair
// summed 1042 mb and climbing. so the total that the flag and the policy read is counted across every webkit process
// on the machine, and the pool's own list is kept for the part the pool can actually ask to release.
static bool isBrowserImage(const PROCESSENTRY32W& entry)
{
    // the snapshot already carries the image base name, so matching on it avoids an OpenProcess plus a
    // QueryFullProcessImageNameW round trip for every process on the machine, which was most of what a
    // cheap tick cost (issue 28). same match as the path version: base name begins WebKit or MiniBrowser.
    return !_wcsnicmp(entry.szExeFile, L"WebKit", 6) || !_wcsnicmp(entry.szExeFile, L"MiniBrowser", 11);
}

struct SystemTotals {
    size_t privateWorkingSet { 0 };
    size_t commit { 0 };
    unsigned processes { 0 };
    unsigned browsers { 0 };
};

static SystemTotals systemWideBrowserMemory(bool walkPrivate)
{
    SystemTotals totals;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return totals;
    PROCESSENTRY32W entry { };
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == 0)
                continue;
            if (!isBrowserImage(entry))
                continue;
            totals.browsers++;
            if (auto memory = memoryForProcess(entry.th32ProcessID, walkPrivate)) {
                totals.privateWorkingSet += memory->privateWorkingSet;
                totals.commit += memory->commit;
                totals.processes++;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return totals;
}

std::optional<ProcessMemory> memoryForProcess(ProcessID processID, bool walkPrivate)
{
    // the cheap half is two counters and no region walk; the region walk (private working set) is what cost
    // 15-60 ms per process per tick on an idle browser (issue 28), so it happens only when the caller's cheap
    // numbers say the ceiling could be in reach.
    HANDLE handle = OpenProcess(PROCESS_QUERY_INFORMATION | (walkPrivate ? PROCESS_VM_READ : 0), FALSE, static_cast<DWORD>(processID));
    if (!handle)
        return std::nullopt;
    PROCESS_MEMORY_COUNTERS_EX counters { };
    counters.cb = sizeof(counters);
    ProcessMemory memory;
    bool ok = GetProcessMemoryInfo(handle, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    if (ok) {
        memory.workingSet = counters.WorkingSetSize;
        memory.commit = counters.PrivateUsage;
        if (walkPrivate)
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
    {
        // the process list belongs to the ui process and is only touched on the main thread: read it here, once,
        // and refresh it from the main thread on every tick.
        refreshProcessList();
        // a timer on the main run loop was the first shape of this, and it starved: with a youtube page loading
        // the ui process sits in nested windows loops, thirty samples produced one line, and a hidden 2160p page
        // was never sampled at all in 175 s. a watchdog that stops watching exactly when the browser is heavy is
        // not a watchdog, so the counting happens on its own thread and only the release is posted back.
        m_thread = Thread::create("ProcessMemoryAccount"_s, [this] {
            run();
        });
    }

    ~Sampler()
    {
        {
            Locker locker { m_stopLock };
            m_stopping = true;
            m_stopCondition.notifyOne();
        }
        if (m_thread)
            m_thread->waitForCompletion();
    }

    void run()
    {
        while (!m_stopping) {
            sample();
            callOnMainRunLoop([this] {
                refreshProcessList();
            });
            // one wait for the whole interval, not a 200 ms poll of the clock: the poll woke this thread
            // five times a second just to find out it should keep sleeping (issue 28).
            Locker locker { m_stopLock };
            if (!m_stopping)
                m_stopCondition.waitFor(m_stopLock, m_interval);
        }
    }

    void refreshProcessList()
    {
        ASSERT(isMainThread());
        auto processIDs = m_provider();
        Locker locker { m_processListLock };
        m_processIDs = WTF::move(processIDs);
    }

    void sample()
    {
        // the log is optional, the policy is not: with no path this still counts and still releases.
        FILE* file = nullptr;
        if (!m_logPath.isEmpty()) {
            auto logPath = m_logPath.utf8();
            file = fopen(reinterpret_cast<const char*>(logPath.data()), "a");
            if (!file) {
                static int failures = 0;
                if (failures++ < 5) {
                    if (FILE* diag = diagnosticTraceFile("ui-errors")) {
                        fprintf(diag, "memory account: sample cannot open %s errno=%d\n", reinterpret_cast<const char*>(logPath.data()), errno);
                        fclose(diag);
                    }
                }
            }
        }

        // issue 28: on an idle browser this thread was the single biggest cpu consumer in the ui process,
        // because every tick walked the region map of every browser process on the machine for the private
        // working set (15-60 ms bursts every 15 s) and then polled the clock every 200 ms to sleep. the walk
        // now runs only when the cheap counters say the ceiling could be in reach. that is sound, not an
        // approximation: private working set never exceeds commit, so commit at or under 70 percent of the
        // ceiling proves the summed private number is under it, and a cheap tick records "not over" without
        // walking anything. the first tick always walks, so a log opens with real numbers; a disarmed
        // ceiling (limit 0) keeps a slow once-a-minute walk so its diagnostic log stays meaningful.
        const MonotonicTime now = MonotonicTime::now();
        const bool ceilingArmed = m_ceilingBytes != 0;
        const size_t deepTriggerBytes = m_ceilingBytes * 7 / 10;

        Vector<ProcessID> processIDs;
        {
            Locker locker { m_processListLock };
            processIDs = m_processIDs;
        }

        // cheap pass over the pool: commit and working set are single counters, no region walk.
        size_t poolCommit = 0;
        for (auto processID : processIDs) {
            if (auto counters = memoryForProcess(processID, false))
                poolCommit += counters->commit;
        }
        if (auto self = memoryForProcess(GetCurrentProcessId(), false))
            poolCommit += self->commit;
        const auto systemCheap = systemWideBrowserMemory(false);

        const bool commitNearCeiling = ceilingArmed
            && (systemCheap.commit > deepTriggerBytes || poolCommit > deepTriggerBytes);
        const bool walkPrivate = m_firstSample || commitNearCeiling
            || (!ceilingArmed && now - m_lastDeepSample > 60_s);
        m_firstSample = false;
        if (walkPrivate)
            m_lastDeepSample = now;

        // the measured pass: full depth when the cheap numbers say it is worth it, otherwise the cheap
        // numbers are reused and the private columns of the log carry commit, which bounds them.
        size_t totalWorkingSet = 0;
        size_t totalPrivateWorkingSet = 0;
        size_t totalCommit = 0;
        unsigned processCount = 0;
        unsigned failureCount = 0;
        StringBuilder detail;

        auto addProcessMemory = [&](ProcessID processID) {
            auto counters = memoryForProcess(processID, walkPrivate);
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
            // on a cheap tick the per-process column is commit, the bound on the private number.
            detail.append(processID, '/', (walkPrivate ? counters->privateWorkingSet : counters->commit) / (1024 * 1024));
        };

        addProcessMemory(GetCurrentProcessId());
        for (auto processID : processIDs)
            addProcessMemory(processID);

        // the 1 gb ceiling is summed private working set, counted across every browser process on the
        // machine, because that is the number the objective names: two windows are two pools, each blind to
        // the other, and the pair read 1042 mb while both reported under. the system total already contains
        // this pool, so it is the session number and the pool's own total is kept beside it; adding the two
        // counted every process twice (the first version read 1590 mb where memtool read 925).
        const auto systemTotals = walkPrivate ? systemWideBrowserMemory(true) : systemCheap;
        // on a cheap tick the private columns hold commit, an upper bound, and deep=0 says so.
        const size_t sessionPrivateWorkingSet = walkPrivate ? systemTotals.privateWorkingSet : systemTotals.commit;
        const size_t loggedPrivateWorkingSet = walkPrivate ? totalPrivateWorkingSet : totalCommit;
        bool overCeiling = ceilingArmed && walkPrivate && sessionPrivateWorkingSet > m_ceilingBytes;

        // the policy, which is the half this file did not have. one sample over the ceiling is noise, two in
        // a row is a browser that will not come back under it by itself. frees are not free either, so a
        // release runs at most once every thirty seconds: asking every process to drop its caches while a
        // video plays costs a refill, and a browser that spends its time refilling is slower, not smaller.
        bool released = false;
        auto pressureTime = MonotonicTime::now();
        // two samples in a row was the original rule and it never fires on a page whose total breathes around the
        // line: measured on the watch page, twelve samples over the ceiling and not one consecutive pair, because
        // a sample under 1024 separates every pair. two of the last three is the same noise rejection and it holds
        // against an oscillation the consecutive rule cannot see. a cheap tick records a sound "not over", so it
        // takes its place in the window like any other sample.
        m_recentOver[m_recentOverIndex % m_recentOver.size()] = overCeiling;
        ++m_recentOverIndex;
        unsigned recentOverCount = 0;
        for (bool wasOver : m_recentOver) {
            if (wasOver)
                ++recentOverCount;
        }
        m_consecutiveOverCeiling = overCeiling ? ++m_consecutiveOverCeiling : 0;
        if (recentOverCount >= 2 && m_pressureHandler
            && (m_lastReleaseTime.isNaN() || pressureTime - m_lastReleaseTime > 30_s)) {
            m_lastReleaseTime = pressureTime;
            released = true;
            // the release touches web process proxies, so it runs where they live.
            callOnMainRunLoop([this] {
                if (m_pressureHandler && !m_stopping)
                    m_pressureHandler();
            });
        }

        if (file) {
            fprintf(file, "t=%.0f total_ws=%zu privWS=%zu session_privWS=%zu others=%u others_procs=%u commit=%zu procs=%u failed=%u over=%d streak=%u handler=%d ceiling_mb=%zu released=%d deep=%d detail=[%s]\n",
                MonotonicTime::now().secondsSinceEpoch().milliseconds() / 1000.0,
                totalWorkingSet / (1024 * 1024), loggedPrivateWorkingSet / (1024 * 1024),
                sessionPrivateWorkingSet / (1024 * 1024), systemTotals.browsers, systemTotals.processes,
                totalCommit / (1024 * 1024), processCount, failureCount, overCeiling ? 1 : 0,
                static_cast<unsigned>(recentOverCount), m_pressureHandler ? 1 : 0, m_ceilingBytes / (1024 * 1024),
                released ? 1 : 0, walkPrivate ? 1 : 0,
                reinterpret_cast<const char*>(detail.toString().utf8().data()));
            fclose(file);
        }
    }

private:
    ProcessMemoryAccount::ProcessIdentityProvider m_provider;
    ProcessMemoryAccount::PressureHandler m_pressureHandler;
    Vector<ProcessID> m_processIDs;
    Lock m_processListLock;
    unsigned m_consecutiveOverCeiling { 0 };
    std::array<bool, 3> m_recentOver { false, false, false };
    unsigned m_recentOverIndex { 0 };
    MonotonicTime m_lastReleaseTime;
    String m_logPath;
    size_t m_ceilingBytes { 0 };
    Seconds m_interval;
    std::atomic<bool> m_stopping { false };
    // the interval wait and its stop signal: one wake per interval instead of a 200 ms clock poll (issue 28).
    Lock m_stopLock;
    Condition m_stopCondition;
    bool m_firstSample { true };
    MonotonicTime m_lastDeepSample { MonotonicTime::now() };
    RefPtr<Thread> m_thread;
};

} // namespace

void ProcessMemoryAccount::startIfEnabled(ProcessIdentityProvider&& provider, PressureHandler&& pressureHandler)
{
    auto* logSetting = getenv("WEBKIT_PROCESS_MEMORY_LOG");
    // a sampler that silently declines to start is indistinguishable from one that starts and finds nothing,
    // and that cost an afternoon: youtube never produced a line while example.com did, from the same shell.
    if (FILE* file = diagnosticTraceFile("ui-errors")) {
        fprintf(file, "memory account: start log=%s limit=%s\n", logSetting && *logSetting ? logSetting : "(unset)",
            getenv("WEBKIT_PROCESS_MEMORY_LIMIT_MB") ? getenv("WEBKIT_PROCESS_MEMORY_LIMIT_MB") : "(unset)");
        fprintf(file, " thread=%lu main=%d\n", (unsigned long)GetCurrentThreadId(), isMainThread());
        fclose(file);
    }
    // the ceiling is a policy, not an experiment: it is armed on every launch with the 1 gb budget the
    // objective sets, and the log file is the part that is opt in. a policy that only runs when someone
    // remembers to export a variable does not hold a browser under a ceiling, it documents one.
    String path;
    if (logSetting && *logSetting) {
        path = String::fromUTF8(logSetting);
        // a bare "1" means the usual place, which is the trace directory like every other diagnostic in the port.
        // it used to mean a fixed path on the author's drive. with no trace directory the path stays empty, which
        // is a supported state: the sampler still counts and still holds the ceiling, it just writes no file.
        if (path == "1"_s) {
            if (auto* directory = getenv("WEBKIT_TRACE_DIR"); directory && *directory) {
                StringBuilder builder;
                builder.append(String::fromUTF8(directory), '/', "process-memory.txt"_s);
                path = builder.toString();
            } else
                path = emptyString();
        }
    }

    size_t ceilingBytes = 1024u * 1024 * 1024;
    if (auto* limitSetting = getenv("WEBKIT_PROCESS_MEMORY_LIMIT_MB"))
        ceilingBytes = static_cast<size_t>(atoi(limitSetting)) * 1024 * 1024;

    // the pool is created before the main run loop is running on some launches, and a timer started on a run
    // loop that is not turning yet never fires: youtube produced no sample at all while example.com produced
    // them from the same shell. dispatch instead of constructing here, so the sampler is born on a loop that
    // is already turning.
    callOnMainRunLoop([provider = WTF::move(provider), pressureHandler = WTF::move(pressureHandler), path = WTF::move(path), ceilingBytes]() mutable {
        static Sampler* sampler = new Sampler(WTF::move(provider), WTF::move(pressureHandler), WTF::move(path), ceilingBytes, 15_s);
        UNUSED_PARAM(sampler);
    });
}

void ProcessMemoryAccount::stop()
{
}

} // namespace WebKit

#endif // PLATFORM(WIN)
