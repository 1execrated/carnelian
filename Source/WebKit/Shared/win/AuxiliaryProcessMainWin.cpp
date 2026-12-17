/*
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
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
#include "AuxiliaryProcessMain.h"

#include <JavaScriptCore/ExecutableAllocator.h>
#include <cstdlib>
#include <cstring>
#include <dbghelp.h>
#include <windows.h>
#include <wtf/text/StringToIntegerConversion.h>
#include <wtf/win/WTFCRTDebug.h>

namespace WebKit {

AuxiliaryProcessMainCommon::AuxiliaryProcessMainCommon() = default;

static LONG WINAPI childCrashLogFilter(EXCEPTION_POINTERS* info)
{
    static unsigned logged = 0;
    if (logged >= 4 || !info || !info->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;

    switch (info->ExceptionRecord->ExceptionCode) {
    case 0x406D1388: // thread name, raised by every thread that sets one
    case 0xE06D7363: // c++ exception
    case 0x40080201: // winrt originate error
    case 0x40010006: // output debug string forwarded as an exception
    case 0xC000013A: // control-c exit
        return EXCEPTION_CONTINUE_SEARCH;
    default:
        break;
    }
    logged++;

    const char* prefix = getenv("WEBKIT_CHILD_CRASH_LOG");
    if (!prefix || !*prefix)
        return EXCEPTION_CONTINUE_SEARCH;

    char filePath[512];
    wsprintfA(filePath, "%s.%lu.txt", prefix, static_cast<unsigned long>(::GetCurrentProcessId()));
    FILE* file = fopen(filePath, "a");
    if (!file)
        return EXCEPTION_CONTINUE_SEARCH;

    auto* record = info->ExceptionRecord;
    fprintf(file, "exception %08lx at %p in thread %lu\n", static_cast<unsigned long>(record->ExceptionCode), record->ExceptionAddress, static_cast<unsigned long>(::GetCurrentThreadId()));
    for (DWORD i = 0; i < record->NumberParameters && i < 4; i++)
        fprintf(file, "  parameter %lu %p\n", static_cast<unsigned long>(i), reinterpret_cast<void*>(record->ExceptionInformation[i]));

    void* frames[48];
    USHORT count = RtlCaptureStackBackTrace(0, 48, frames, nullptr);

    HMODULE dbghelp = ::LoadLibraryW(L"dbghelp.dll");
    using SymSetOptionsFn = DWORD(WINAPI*)(DWORD);
    using SymInitializeFn = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
    using SymFromAddrFn = BOOL(WINAPI*)(HANDLE, DWORD64, DWORD64*, PSYMBOL_INFO);
    using SymGetLineFromAddrFn = BOOL(WINAPI*)(HANDLE, DWORD64, DWORD*, PIMAGEHLP_LINE64);
    auto setOptions = dbghelp ? reinterpret_cast<SymSetOptionsFn>(::GetProcAddress(dbghelp, "SymSetOptions")) : nullptr;
    auto initialize = dbghelp ? reinterpret_cast<SymInitializeFn>(::GetProcAddress(dbghelp, "SymInitialize")) : nullptr;
    auto fromAddr = dbghelp ? reinterpret_cast<SymFromAddrFn>(::GetProcAddress(dbghelp, "SymFromAddr")) : nullptr;
    auto lineFromAddr = dbghelp ? reinterpret_cast<SymGetLineFromAddrFn>(::GetProcAddress(dbghelp, "SymGetLineFromAddr64")) : nullptr;

    char modulePath[MAX_PATH] = { 0 };
    ::GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
    if (char* slash = strrchr(modulePath, '\\'))
        *slash = 0;

    bool haveSymbols = setOptions && initialize && fromAddr && setOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS) && initialize(::GetCurrentProcess(), modulePath, TRUE);

    for (USHORT i = 0; i < count; i++) {
        char symbolText[512] = "?";
        char lineText[512] = "";
        if (haveSymbols) {
            char buffer[sizeof(SYMBOL_INFO) + 512];
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(buffer);
            memset(symbol, 0, sizeof buffer);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 500;
            DWORD64 displacement = 0;
            if (fromAddr(::GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), &displacement, symbol))
                snprintf(symbolText, sizeof symbolText, "%s+0x%llx", symbol->Name, static_cast<unsigned long long>(displacement));
            IMAGEHLP_LINE64 line = { };
            line.SizeOfStruct = sizeof line;
            DWORD lineDisplacement = 0;
            if (lineFromAddr && lineFromAddr(::GetCurrentProcess(), reinterpret_cast<DWORD64>(frames[i]), &lineDisplacement, &line))
                snprintf(lineText, sizeof lineText, "%s:%lu", line.FileName, static_cast<unsigned long>(line.LineNumber));
        }
        // a frame with no symbol is still a frame: name the image that owns the address and the offset into it, so
        // the log can be symbolized offline against the pdb files instead of printing a column of question marks
        // nobody can use. VirtualQuery identifies the allocation, and MEM_IMAGE plus GetModuleFileName names it.
        char imageText[128] = "?";
        if (!haveSymbols || !strcmp(symbolText, "?")) {
            MEMORY_BASIC_INFORMATION memoryInfo { };
            if (::VirtualQuery(frames[i], &memoryInfo, sizeof memoryInfo) == sizeof memoryInfo) {
                if (memoryInfo.Type == MEM_IMAGE && memoryInfo.AllocationBase) {
                    char moduleName[MAX_PATH] = { 0 };
                    if (::GetModuleFileNameA(static_cast<HMODULE>(memoryInfo.AllocationBase), moduleName, MAX_PATH)) {
                        const char* leaf = strrchr(moduleName, '\\');
                        snprintf(imageText, sizeof imageText, "%s+0x%llx", leaf ? leaf + 1 : moduleName,
                            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(memoryInfo.AllocationBase)));
                    }
                } else
                    snprintf(imageText, sizeof imageText, "anon+0x%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(memoryInfo.AllocationBase)));
            }
        }
        fprintf(file, "  #%02u %p %s %s\n", i, frames[i], strcmp(symbolText, "?") ? symbolText : imageText, lineText);
    }
    fflush(file);
    fclose(file);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI childCrashDumpFilter(EXCEPTION_POINTERS*)
{
    auto* dumpPath = getenv("WEBKIT_CHILD_CRASH_DUMP");
    if (!dumpPath || !*dumpPath)
        return EXCEPTION_EXECUTE_HANDLER;
    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, int, void*, void*, void*);
    HMODULE dbghelp = ::LoadLibraryW(L"dbghelp.dll");
    auto writeDump = dbghelp ? reinterpret_cast<MiniDumpWriteDumpFn>(::GetProcAddress(dbghelp, "MiniDumpWriteDump")) : nullptr;
    if (writeDump) {
        char filePath[512];
        wsprintfA(filePath, "%s.%lu.dmp", dumpPath, static_cast<unsigned long>(::GetCurrentProcessId()));
        HANDLE file = ::CreateFileA(filePath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            writeDump(::GetCurrentProcess(), ::GetCurrentProcessId(), file, 2 /* MiniDumpWithFullMemory */, nullptr, nullptr, nullptr);
            ::CloseHandle(file);
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void AuxiliaryProcess::platformInitialize(const AuxiliaryProcessInitializationParameters&)
{
    WTF::disableCRTDebugAssertDialog();

    if (getenv("WEBKIT_CHILD_CRASH_DUMP"))
        ::SetUnhandledExceptionFilter(childCrashDumpFilter);

    if (getenv("WEBKIT_CHILD_CRASH_LOG"))
        ::AddVectoredExceptionHandler(1, childCrashLogFilter);

    // fail closed, with containment requested a child that is not in any job object must not run free
    if (!getenv("WEBKIT_NO_PROCESS_JOB")) {
        BOOL inJob = FALSE;
        if (!::IsProcessInJob(::GetCurrentProcess(), nullptr, &inJob) || !inJob) {
            WTFLogAlways("AuxiliaryProcessMainWin: not running inside a job object, exiting");
            ::ExitProcess(1);
        }
    }
}

bool AuxiliaryProcessMainCommon::parseCommandLine(int argc, char** argv)
{
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-clientIdentifier") && i + 1 < argc)
            m_parameters.connectionIdentifier = IPC::Connection::Identifier { reinterpret_cast<HANDLE>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(argv[++i])).value_or(0)) };
        else if (!strcmp(argv[i], "-processIdentifier") && i + 1 < argc)
            m_parameters.processIdentifier = ObjectIdentifier<WebCore::ProcessIdentifierType>(parseIntegerAllowingTrailingJunk<uint64_t>(StringView::fromLatin1(argv[++i])).value_or(0));
        else if (!strcmp(argv[i], "-configure-jsc-for-testing"))
            JSC::Config::configureForTesting();
        else if (!strcmp(argv[i], "-disable-jit"))
            JSC::ExecutableAllocator::disableJIT();
    }
    return true;
}

} // namespace WebKit
