/*
 * Copyright (C) 2023 Sony Interactive Entertainment Inc. All rights reserved.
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
#include <wtf/win/Win32Handle.h>

#include <cstdarg>
#include <cstdlib>
#include <wtf/Assertions.h>

namespace WTF {

static void closeHandle(HANDLE handle)
{
    if (handle == INVALID_HANDLE_VALUE)
        return;

    ::CloseHandle(handle);
}

static HANDLE duplicateHandle(HANDLE handle)
{
    if (handle == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    auto processHandle = ::GetCurrentProcess();
    HANDLE duplicate;
    if (!::DuplicateHandle(processHandle, handle, processHandle, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return INVALID_HANDLE_VALUE;

    return duplicate;
}

Win32Handle Win32Handle::adopt(HANDLE handle)
{
    return Win32Handle(handle);
}

Win32Handle::Win32Handle(HANDLE handle)
    : m_handle(handle)
{
}

Win32Handle::Win32Handle(const Win32Handle& other)
    : m_handle(duplicateHandle(other.get()))
{
}

Win32Handle::Win32Handle(Win32Handle&& other)
    : m_handle(other.leak())
{
}

Win32Handle::~Win32Handle()
{
    closeHandle(m_handle);
}

Win32Handle& Win32Handle::operator=(Win32Handle&& other)
{
    if (this != &other) {
        closeHandle(m_handle);
        m_handle = other.leak();
    }

    return *this;
}

HANDLE Win32Handle::leak()
{
    return std::exchange(m_handle, INVALID_HANDLE_VALUE);
}

static void logHandleTransfer(const char* format, ...) WTF_ATTRIBUTE_PRINTF(1, 2);

// The peer a message encoded on this thread is going to, as a process handle that can be a DuplicateHandle
// target, or null. Set by HandOffScope, which IPC::Connection wraps around every outbound encode.
static thread_local HANDLE handOffTarget { nullptr };

Win32Handle::HandOffScope::HandOffScope(DWORD processID)
{
    if (!processID || processID == GetCurrentProcessId())
        return;
    HANDLE process = ::OpenProcess(PROCESS_DUP_HANDLE, FALSE, processID);
    if (!process) {
        logHandleTransfer("ipc handle[%lu]: could not open the peer pid %lu to push handles: error %lu\n",
            static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(processID), static_cast<unsigned long>(GetLastError()));
        return;
    }
    m_previous = handOffTarget;
    handOffTarget = process;
}

Win32Handle::HandOffScope::~HandOffScope()
{
    if (!m_previous && !handOffTarget)
        return;
    if (handOffTarget)
        ::CloseHandle(handOffTarget);
    handOffTarget = m_previous;
}

Win32Handle::IPCData Win32Handle::toIPCData()
{
    if (handOffTarget && m_handle != INVALID_HANDLE_VALUE) {
        HANDLE source = m_handle;
        HANDLE inPeer { INVALID_HANDLE_VALUE };
        SetLastError(0);
        if (::DuplicateHandle(GetCurrentProcess(), source, handOffTarget, &inPeer, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            closeHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
            logHandleTransfer("ipc handle[%lu]: pushed %p to the peer as %p\n",
                static_cast<unsigned long>(GetCurrentProcessId()), source, inPeer);
            return { reinterpret_cast<uintptr_t>(inPeer), 0 };
        }
        logHandleTransfer("ipc handle[%lu]: could not push %p to the peer: error %lu, falling back to a pull\n",
            static_cast<unsigned long>(GetCurrentProcessId()), source, static_cast<unsigned long>(GetLastError()));
    }
    HANDLE handle = leak();
    logHandleTransfer("ipc handle[%lu]: sending %p\n", static_cast<unsigned long>(GetCurrentProcessId()), handle);
    return { reinterpret_cast<uintptr_t>(handle), GetCurrentProcessId() };
}

// A handle that crosses a process boundary is the one ipc path with no message to read when it fails: the
// receiver gets an empty handle and the caller retries or crashes somewhere else entirely. WEBKIT_IPC_HANDLE_LOG=1
// makes every step say what it did on stderr, which is where a sandboxed child's log goes, so a denied open is
// named with the pid and the error instead of showing up as a dead tab.
static void logHandleTransfer(const char* format, ...)
{
    static bool enabled = getenv("WEBKIT_IPC_HANDLE_LOG");
    if (!enabled)
        return;
    va_list arguments;
    va_start(arguments, format);
    WTFLogAlwaysV(format, arguments);
    va_end(arguments);
}

Win32Handle Win32Handle::createFromIPCData(IPCData&& data)
{
    auto isValidHandle = [] (HANDLE h) {
        // Checking for INVALID_HANDLE_VALUE is insufficient because values like -2 also have meaning as a HANDLE.
        constexpr int32_t minimumKnownPseudoHandleValue = -12;
        int32_t valueAsInt = static_cast<int32_t>(reinterpret_cast<uintptr_t>(h));
        return valueAsInt >= 0 || valueAsInt < minimumKnownPseudoHandleValue;
    };

    auto handle = reinterpret_cast<HANDLE>(data.handle);
    if (!isValidHandle(handle)) {
        logHandleTransfer("ipc handle[%lu]: %p from pid %lu rejected as not a handle\n", static_cast<unsigned long>(GetCurrentProcessId()), handle, static_cast<unsigned long>(data.processID));
        return { };
    }
    // the sender pushed it into this process already, so the value is ours and there is nothing to open
    if (!data.processID) {
        logHandleTransfer("ipc handle[%lu]: adopted pushed handle %p\n", static_cast<unsigned long>(GetCurrentProcessId()), handle);
        return Win32Handle::adopt(handle);
    }
    auto sourceProcess = Win32Handle::adopt(OpenProcess(PROCESS_DUP_HANDLE, FALSE, data.processID));
    if (!sourceProcess) {
        logHandleTransfer("ipc handle[%lu]: could not open pid %lu for PROCESS_DUP_HANDLE: error %lu (handle %p)\n", static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(data.processID), static_cast<unsigned long>(GetLastError()), handle);
        return { };
    }
    HANDLE duplicatedHandle;
    // Copy the handle into our process and close the handle that the sending process created for us.
    if (!DuplicateHandle(sourceProcess.get(), handle, GetCurrentProcess(), &duplicatedHandle, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
        // The source process may exit after the above OpenProcess calling.
        // DuplicateHandle fails with ERROR_INVALID_HANDLE in such a case.
        DWORD error = GetLastError();
        logHandleTransfer("ipc handle[%lu]: DuplicateHandle from pid %lu failed: error %lu (handle %p)\n", static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(data.processID), static_cast<unsigned long>(error), handle);
        // Which side refused? Duplicating the same handle into the process that already owns it asks the
        // kernel about the source handle alone: if that succeeds the handle is there and the refusal is
        // about this process as the target; if it fails the same way, the source handle itself is the answer.
        if (getenv("WEBKIT_IPC_HANDLE_PROBE")) {
            HANDLE inSource = INVALID_HANDLE_VALUE;
            SetLastError(0);
            bool sourceSide = DuplicateHandle(sourceProcess.get(), handle, sourceProcess.get(), &inSource, 0, FALSE, DUPLICATE_SAME_ACCESS);
            logHandleTransfer("ipc handle[%lu]: probe: duplicate inside pid %lu %s (error %lu)\n", static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(data.processID), sourceSide ? "ok" : "also failed", static_cast<unsigned long>(GetLastError()));
            if (sourceSide)
                CloseHandle(inSource);
        }
        return { };
    }
    logHandleTransfer("ipc handle[%lu]: %p from pid %lu duplicated as %p\n", static_cast<unsigned long>(GetCurrentProcessId()), handle, static_cast<unsigned long>(data.processID), duplicatedHandle);
    return Win32Handle::adopt(duplicatedHandle);
}

} // namespace WTF
