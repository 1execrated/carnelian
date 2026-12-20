/*
 * Copyright (C) 2010-2019 Apple Inc. All rights reserved.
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
#include <wtf/RunLoop.h>

#include <algorithm>
#include <stdio.h>
#include <wtf/WindowsExtras.h>

#if USE(GSTREAMER)
#include <glib.h>
#endif

namespace WTF {

static const UINT PerformWorkMessage = WM_USER + 1;
static const UINT SetTimerMessage = WM_USER + 2;
static const UINT FireTimerMessage = WM_USER + 3;
// carnelian 2026.12.20: id of the win32 pump timer that makes RunLoop::Timer fire under hosts that
// pump a plain GetMessage loop (the carnelian shell) and never enter RunLoop::run()/cycle() - without
// it fireTimers() was never reached and NO ui-process timer ever fired (this silently killed WebKit's
// native unresponsive-renderer detection, ResponsivenessTimer). arbitrary id, only matched in wndProc.
static const UINT_PTR kTimerPumpMessageId = 0x5752;
static const LPCWSTR kRunLoopMessageWindowClassName = L"RunLoopMessageWindow";

#if USE(GSTREAMER)
static GMainContext* glibContextForCurrentRunLoop()
{
    // nothing sets a thread default on the main thread, so a gstreamer bus watch lands on the
    // global default context as a fallback and this is the loop that has to pump it
    if (RunLoop::isMain())
        return g_main_context_default();

    return g_main_context_get_thread_default();
}

static void drainGLibContext(GMainContext* context)
{
    if (!context)
        return;

    while (g_main_context_pending(context))
        g_main_context_iteration(context, FALSE);
}

// read back by the trace in RunLoop::run(), per thread because a run loop is per thread
static thread_local gint t_glibTimeout;
static thread_local gint t_glibFdCount;

// a real glib fd source can deliver at any moment, so poll it at the old 10 ms; glib's own wakeup
// pipe on its own only carries a source posted from another thread, where 50 ms is still immediate
// to a person and is twenty times fewer idle wakes
static constexpr DWORD kGLibPollWithSources = 10;
static constexpr DWORD kGLibPollWakeupOnly = 50;

static DWORD glibWaitTimeout(GMainContext* context, DWORD webkitTimeout)
{
    t_glibTimeout = -2;
    t_glibFdCount = -2;
    if (!context)
        return webkitTimeout;

    gint maxPriority = G_PRIORITY_DEFAULT;
    g_main_context_prepare(context, &maxPriority);
    gint glibTimeout = -1;
    gint fdCount = g_main_context_query(context, maxPriority, &glibTimeout, nullptr, 0);
    t_glibTimeout = glibTimeout;
    t_glibFdCount = fdCount;

    // fds are polled, not waited on: the wait watches one handle, so an fd source caps the sleep.
    // glib always registers its own wakeup pipe as exactly one fd, so one fd means "nothing but the
    // pipe" and it only has to be polled often enough to notice a source posted from another thread,
    // not at the 10 ms a real source needs. capping every process to 10 ms in that case pinned three
    // of them to a 100 hz wake and cost ~1% of a core on an idle page (§10 s1).
    if (glibTimeout >= 0) {
        DWORD timeout = static_cast<DWORD>(glibTimeout);
        if (fdCount > 1)
            timeout = std::min<DWORD>(timeout, kGLibPollWithSources);
        return std::min<DWORD>(webkitTimeout, timeout);
    }
    if (fdCount > 1)
        return std::min<DWORD>(webkitTimeout, kGLibPollWithSources);
    if (fdCount == 1)
        return std::min<DWORD>(webkitTimeout, kGLibPollWakeupOnly);
    return webkitTimeout;
}
#endif

LRESULT CALLBACK RunLoop::RunLoopWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (RunLoop* runLoop = static_cast<RunLoop*>(getWindowPointer(hWnd, 0)))
        return runLoop->wndProc(hWnd, message, wParam, lParam);

    if (message == WM_CREATE) {
        LPCREATESTRUCT createStruct = reinterpret_cast<LPCREATESTRUCT>(lParam);

        // Associate the RunLoop with the window.
        setWindowPointer(hWnd, 0, createStruct->lpCreateParams);
        return 0;
    }

    return ::DefWindowProc(hWnd, message, wParam, lParam);
}

LRESULT RunLoop::wndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message) {
    case PerformWorkMessage:
        performWork();
        return 0;
    case SetTimerMessage: {
        // carnelian 2026.12.20: was a no-op wake hint for RunLoop::run(); now also (re)arms the win32
        // pump timer from the current timer queue. This runs on the run loop's own thread (the message
        // is posted to m_runLoopMessageWindow), so SetTimer's owned-by-the-calling-thread rule holds
        // even when the timer was started from another thread. Any message loop dispatches WM_TIMER.
        Locker locker { m_loopLock };
        if (m_timers.isEmpty()) {
            ::KillTimer(hWnd, kTimerPumpMessageId);
        } else {
            auto now = MonotonicTime::now();
            auto ms = std::max<Seconds>(m_timers.last()->m_nextFireDate - now, 0_s).millisecondsAs<UINT>();
            // SetTimer clamps to USER_TIMER_MINIMUM and ignores 0; 1 ms keeps startOneShot(0) timely.
            ::SetTimer(hWnd, kTimerPumpMessageId, ms ? ms : 1, nullptr);
        }
        return 0;
    }
    case WM_TIMER:
        if (wParam == kTimerPumpMessageId) {
            // carnelian 2026.12.20: the pump fired - run the timer queue, then re-arm through the
            // SetTimerMessage path (fireTimers() only moves due timers; repeating ones re-register
            // themselves later in timerFired(), which also posts SetTimerMessage).
            fireTimers();
            ::PostMessage(hWnd, SetTimerMessage, 0, 0);
            return 0;
        }
        break;
    case FireTimerMessage:
        RunLoop::TimerBase* timer = nullptr;
        {
            Locker locker { m_loopLock };
            if (!m_timersToFire.isEmpty())
                timer = m_timersToFire.takeFirst();
        }
        if (timer)
            timer->timerFired();
        return 0;
    }

    return ::DefWindowProc(hWnd, message, wParam, lParam);
}

void RunLoop::run()
{
    auto& runLoop = RunLoop::currentSingleton();
    // Temporary diagnosis for §10 s1, dead unless WEBKIT_RUNLOOP_TRACE names a file: every wait is written out with
    // what it asked for and what it got, because the timer arithmetic says one thing and the page measures another.
    FILE* trace = nullptr;
    if (const char* tracePath = getenv("WEBKIT_RUNLOOP_TRACE")) {
        trace = fopen(tracePath, "a");
        if (trace)
            fprintf(trace, "--- run loop in pid %lu, deadline timer %s\n", static_cast<unsigned long>(GetCurrentProcessId()),
                runLoop.m_deadlineTimer ? "created" : "MISSING");
    }
    // Temporary diagnosis for §10 s1, dead unless WEBKIT_RUNLOOP_BUDGET names a file: prices one second of
    // this loop stage by stage, because the wait count says how often it wakes and nothing about what the
    // wake costs.
    FILE* budget = nullptr;
    if (const char* budgetPath = getenv("WEBKIT_RUNLOOP_BUDGET"))
        budget = fopen(budgetPath, "a");
    if (budget)
        fprintf(budget, "--- run loop budget in pid %lu\n", static_cast<unsigned long>(GetCurrentProcessId()));
    const bool timing = budget != nullptr;
    auto nowUs = [] {
        LARGE_INTEGER counter;
        LARGE_INTEGER frequency;
        QueryPerformanceCounter(&counter);
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(counter.QuadPart) * 1000000.0 / static_cast<double>(frequency.QuadPart);
    };
    double fireUs = 0, glibUs = 0, msgUs = 0, timerUs = 0, waitUs = 0;
    unsigned long iterations = 0;
    double windowUs = 0;
    auto threadCpuUs = [] {
        FILETIME creation, exit, kernel, user;
        if (!::GetThreadTimes(::GetCurrentThread(), &creation, &exit, &kernel, &user))
            return 0.0;
        auto toUs = [](const FILETIME& t) {
            return (static_cast<double>(t.dwHighDateTime) * 4294967296.0 + static_cast<double>(t.dwLowDateTime)) / 10.0;
        };
        return toUs(kernel) + toUs(user);
    };
    double threadCpuStart = timing ? threadCpuUs() : 0;

    while (true) {
        double t0 = timing ? nowUs() : 0;
        runLoop.fireTimers();
        double t1 = timing ? nowUs() : 0;
        if (timing)
            fireUs += t1 - t0;
#if USE(GSTREAMER)
        auto* glibContext = glibContextForCurrentRunLoop();
        drainGLibContext(glibContext);
#endif
        double t2 = timing ? nowUs() : 0;
        if (timing)
            glibUs += t2 - t1;
        MSG message;
        while (BOOL result = ::PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (result == -1)
                break;
            if (message.message == WM_QUIT)
                return;
            runLoop.dispatchMessage(message);
        }
        double t2b = timing ? nowUs() : 0;
        if (timing)
            msgUs += t2b - t2;

        DWORD timeout = runLoop.msTillNextTimer();
#if USE(GSTREAMER)
        timeout = glibWaitTimeout(glibContext, timeout);
#endif
        double t3 = timing ? nowUs() : 0;
        if (timing)
            timerUs += t3 - t2b;
        if (timeout > 0) {
            // The deadline goes on a waitable timer and the wait watches that handle. A *timeout* passed to
            // MsgWaitForMultipleObjectsEx is rounded up to the system clock tick, 15.6 ms by default, so a 1 ms
            // timer used to be delivered anywhere from 1 to 15 ms late: measured as one setTimeout(0) hop costing
            // 15.3 ms in this engine against 4.5 ms in chrome. Waiting on a signalling object has no such rounding.
            LARGE_INTEGER before;
            QueryPerformanceCounter(&before);
            if (runLoop.m_deadlineTimer) {
                LARGE_INTEGER dueTime;
                dueTime.QuadPart = -static_cast<LONGLONG>(timeout) * 10000LL; // relative, 100 ns units
                if (::SetWaitableTimerEx(runLoop.m_deadlineTimer, &dueTime, 0, nullptr, nullptr, nullptr, 0))
                    ::MsgWaitForMultipleObjectsEx(1, &runLoop.m_deadlineTimer, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                else
                    ::MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                ::CancelWaitableTimer(runLoop.m_deadlineTimer);
            } else
                ::MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (trace) {
                LARGE_INTEGER after;
                QueryPerformanceCounter(&after);
                fprintf(trace, "wait asked %lu ms, got %.3f ms, glib %d, fds %d, pid %lu\n", timeout,
                    static_cast<double>(after.QuadPart - before.QuadPart) * 1000.0 / 10000000.0,
                    t_glibTimeout, t_glibFdCount, static_cast<unsigned long>(GetCurrentProcessId()));
                fflush(trace);
            }
        }
        if (timing) {
            double t4 = nowUs();
            waitUs += t4 - t3;
            ++iterations;
            windowUs += t4 - t0;
            if (windowUs >= 1000000.0) {
                double n = static_cast<double>(iterations);
                double cpuNow = threadCpuUs();
                double cpuUs = cpuNow - threadCpuStart;
                // the stages only price the code between the syscalls; real thread cpu also carries the cost of
                // entering and leaving the wait, which is invisible inside a 50 ms sleep and is what is left over
                fprintf(budget, "pid %lu loop %.1f ms: %lu iters, per iter fire %.1f, glib %.1f, msgs %.1f, timers %.1f, wait %.1f us, "
                    "loop total %.1f us/iter, thread cpu %.0f us = %.3f%% of a core, unaccounted %.1f us\n",
                    static_cast<unsigned long>(GetCurrentProcessId()), windowUs / 1000.0, iterations,
                    fireUs / n, glibUs / n, msgUs / n, timerUs / n, waitUs / n, windowUs / n,
                    cpuUs, cpuUs * 100.0 / windowUs, cpuUs - (fireUs + glibUs + msgUs + timerUs));
                fflush(budget);
                fireUs = glibUs = msgUs = timerUs = waitUs = 0;
                iterations = 0;
                windowUs = 0;
                threadCpuStart = cpuNow;
            }
        }
    }
}

DWORD RunLoop::msTillNextTimer()
{
    Locker locker { m_loopLock };
    Seconds timeout = Seconds(3600);

    if (!m_timers.isEmpty()) {
        auto now = MonotonicTime::now();
        auto firstTimer = m_timers.last();

        timeout = std::max<Seconds>(firstTimer->m_nextFireDate - now, 0_s);
    }
    return timeout.milliseconds();
}

void RunLoop::fireTimers()
{
    Locker locker { m_loopLock };

    // Can bail here if there's no timers before we check the time
    if (m_timers.isEmpty())
        return;

    // Fire any timers ready from the front of the queue
    auto now = MonotonicTime::now();

    while (!m_timers.isEmpty()) {
        auto timer = m_timers.last();
        if (timer->m_nextFireDate > now)
            return;
        m_timersToFire.append(timer);
        ::PostMessage(m_runLoopMessageWindow, FireTimerMessage, 0, 0LL);
        m_timers.removeLast();
    }
}

void RunLoop::setWakeUpCallback(WTF::Function<void()>&& function)
{
    RunLoop::currentSingleton().m_wakeUpCallback = WTF::move(function);
}

void RunLoop::setWindowsMessageHandler(WindowsMessageHandler&& handler)
{
    RunLoop::currentSingleton().m_windowsMessageHandler = WTF::move(handler);
}

void RunLoop::stop()
{
    // RunLoop::stop() can be called from threads unrelated to this RunLoop.
    // We should post a message that call PostQuitMessage in RunLoop's thread.
    dispatch([] {
        ::PostQuitMessage(0);
    });
}

void RunLoop::registerRunLoopMessageWindowClass()
{
    WNDCLASS windowClass = { };
    windowClass.lpfnWndProc = RunLoop::RunLoopWndProc;
    windowClass.cbWndExtra = sizeof(RunLoop*);
    windowClass.lpszClassName = kRunLoopMessageWindowClassName;
    bool result = ::RegisterClass(&windowClass);
    RELEASE_ASSERT(result);
}

RunLoop::RunLoop()
{
    m_runLoopMessageWindow = ::CreateWindow(kRunLoopMessageWindowClassName, nullptr, 0,
        CW_USEDEFAULT, 0, CW_USEDEFAULT, 0, HWND_MESSAGE, nullptr, nullptr, this);
    RELEASE_ASSERT(::IsWindow(m_runLoopMessageWindow));

    // A high resolution waitable timer asks the kernel for sub-millisecond expiry without raising the clock tick for
    // the whole process the way timeBeginPeriod does, so timer heavy pages do not cost the machine extra wakeups.
    m_deadlineTimer = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!m_deadlineTimer)
        m_deadlineTimer = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

RunLoop::~RunLoop()
{
    if (m_deadlineTimer)
        ::CloseHandle(m_deadlineTimer);
    ::DestroyWindow(m_runLoopMessageWindow);
}

static void (*dispatchMainQueueCallback)(void*);

static void CALLBACK dispatchMainQueueSignaled(PVOID, BOOLEAN)
{
    RunLoop::mainSingleton().dispatch([] {
        dispatchMainQueueCallback(nullptr);
    });
}

void RunLoop::drainDispatchMainQueue()
{
    HMODULE dispatch = ::GetModuleHandleW(L"dispatch.dll");
    if (!dispatch)
        return;

    // libdispatch's CoreFoundation SPI (private/private.h). The handle is an auto-reset event that
    // libdispatch signals when the main queue becomes non-empty. The run loop's message pump may
    // belong to the embedder, so wait on a thread pool thread and post the drain to this run loop.
    auto getMainQueueHandle = reinterpret_cast<HANDLE (*)()>(::GetProcAddress(dispatch, "_dispatch_get_main_queue_handle_4CF"));
    dispatchMainQueueCallback = reinterpret_cast<void (*)(void*)>(::GetProcAddress(dispatch, "_dispatch_main_queue_callback_4CF"));
    if (!getMainQueueHandle || !dispatchMainQueueCallback)
        return;

    HANDLE event = getMainQueueHandle();
    if (!event)
        return;

    HANDLE waitHandle;
    bool registered = ::RegisterWaitForSingleObject(&waitHandle, event, dispatchMainQueueSignaled, nullptr, INFINITE, WT_EXECUTEINWAITTHREAD);
    ASSERT_UNUSED(registered, registered);
}

void RunLoop::wakeUp()
{
    // FIXME: No need to wake up the run loop if we've already called dispatch
    // before the run loop has had the time to respond.
    ::PostMessage(m_runLoopMessageWindow, PerformWorkMessage, reinterpret_cast<WPARAM>(this), 0);

    if (m_wakeUpCallback)
        m_wakeUpCallback();
}

RunLoop::CycleResult RunLoop::cycle(RunLoopMode)
{
    auto& runLoop = RunLoop::currentSingleton();
    runLoop.fireTimers();
#if USE(GSTREAMER)
    drainGLibContext(glibContextForCurrentRunLoop());
#endif
    MSG message;
    while (::PeekMessage(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT)
            return CycleResult::Stop;

        runLoop.dispatchMessage(message);
    }
    return CycleResult::Continue;
}

void RunLoop::dispatchMessage(MSG& message)
{
    if (m_windowsMessageHandler && m_windowsMessageHandler(message))
        return;

    ::TranslateMessage(&message);
    ::DispatchMessage(&message);
}

// RunLoop::Timer

void RunLoop::TimerBase::timerFired()
{
    {
        Locker locker { m_runLoop->m_loopLock };

        if (!m_isActive)
            return;

        if (!m_isRepeating) {
            m_isActive = false;
            m_nextFireDate = MonotonicTime::infinity();
        } else {
            m_nextFireDate = MonotonicTime::timePointFromNow(m_interval);
            m_runLoop->m_timers.appendAndBubble(this, [&] (TimerBase* otherTimer) -> bool {
                return m_nextFireDate > otherTimer->m_nextFireDate;
            });
            // carnelian 2026.12.20: re-arm the win32 pump so the next repeat is not slept through.
            ::PostMessage(m_runLoop->m_runLoopMessageWindow, SetTimerMessage, 0, 0);
        }
    }

    fired();
}

RunLoop::TimerBase::TimerBase(Ref<RunLoop>&& runLoop, ASCIILiteral description)
    : m_runLoop(WTF::move(runLoop))
    , m_description(description)
{
}

RunLoop::TimerBase::~TimerBase()
{
    stop();
}

void RunLoop::TimerBase::start(Seconds interval, bool repeat)
{
    Locker locker { m_runLoop->m_loopLock };
    if (isActiveWithLock()) {
        // Rescheduling timer that's already started
        m_runLoop->m_timers.removeFirstMatching([&] (TimerBase* t) -> bool {
            return this == t;
        });
    }

    m_isRepeating = repeat;
    m_isActive = true;
    m_interval = interval;
    m_nextFireDate = MonotonicTime::timePointFromNow(m_interval);
    m_runLoop->m_timers.appendAndBubble(this, [&] (TimerBase* otherTimer) -> bool {
        return m_nextFireDate > otherTimer->m_nextFireDate;
    });
    // carnelian 2026.12.20: always post, not only when this timer became the new earliest - the win32
    // pump re-arms from the whole queue on the run loop's thread (a cross-thread start cannot call
    // SetTimer itself), and a re-start that moves the earliest deadline earlier must re-arm too.
    ::PostMessage(m_runLoop->m_runLoopMessageWindow, SetTimerMessage, std::bit_cast<uintptr_t>(this), interval.millisecondsAs<UINT>());
}

void RunLoop::TimerBase::stop()
{
    Locker locker { m_runLoop->m_loopLock };
    if (!isActiveWithLock())
        return;

    // An active timer must be stopped/destroyed on its run loop's thread: timerFired() runs the timer's
    // callback on that thread after releasing m_loopLock and the TimerBase is not ref-counted, so
    // tearing it down from another thread races with the in-flight callback and risks a use-after-free.
    // (Starting a timer cross-thread is safe and supported -- that is how dispatch()/dispatchAfter()
    // schedule work onto another run loop.)
    assertIsCurrent(m_runLoop);
    m_isActive = false;
    m_nextFireDate = MonotonicTime::infinity();

    m_runLoop->m_timers.removeFirstMatching([&] (TimerBase* t) -> bool {
        return this == t;
    });
    m_runLoop->m_timersToFire.removeAllMatching([&] (TimerBase* t) -> bool {
        return this == t;
    });
    // carnelian 2026.12.20: re-arm (or kill, when the queue drained) the win32 pump for what remains.
    ::PostMessage(m_runLoop->m_runLoopMessageWindow, SetTimerMessage, 0, 0);
}

bool RunLoop::TimerBase::isActiveWithLock() const
{
    return m_isActive;
}

bool RunLoop::TimerBase::isActive() const
{
    Locker locker { m_runLoop->m_loopLock };
    return isActiveWithLock();
}

Seconds RunLoop::TimerBase::secondsUntilFire() const
{
    Locker locker { m_runLoop->m_loopLock };
    if (isActiveWithLock())
        return std::max<Seconds>(m_nextFireDate - MonotonicTime::now(), 0_s);
    return 0_s;
}

} // namespace WTF
