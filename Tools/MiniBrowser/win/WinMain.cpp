/*
 * Copyright (C) 2006-2023 Apple Inc.  All rights reserved.
 * Copyright (C) 2009, 2011 Brent Fulgham.  All rights reserved.
 * Copyright (C) 2009, 2010, 2011 Appcelerator, Inc. All rights reserved.
 * Copyright (C) 2013 Alex Christensen. All rights reserved.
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
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE. 
 */

#pragma warning(disable: 4091)

#include "stdafx.h"
#include <cstdio>
#include <cstdlib>

// Diagnostic traces are opt-in, the same rule the engine follows: nothing is written unless WEBKIT_TRACE_DIR names a
// directory. This used to open a fixed M:/logs path from the test browser's own error paths.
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

#include "Common.h"
#include "MiniBrowserLibResource.h"
#include "WebKitBrowserWindow.h"
#include <wtf/RunLoop.h>

// the first line of every session, written before anything else can fail. it exists because the failure that
// costs the most time here is a helper process that never starts: the browser window draws, the page stays
// blank, a system dialog names one dll, and not one carnelian log is created because the process that would
// write them is the one that could not load. this line says which executable ran, where it lives and whether
// the gstreamer runtime is actually beside it, which is the difference between a working launch and that
// dialog.
static void writeStartupBanner()
{
    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);

    wchar_t exeDir[MAX_PATH] = { 0 };
    wcscpy_s(exeDir, exePath);
    if (wchar_t* slash = wcsrchr(exeDir, L'\\'))
        *slash = 0;

    wchar_t probe[MAX_PATH] = { 0 };
    swprintf_s(probe, L"%s\\gstapp-1.0-0.dll", exeDir);
    bool staged = GetFileAttributesW(probe) != INVALID_FILE_ATTRIBUTES;

    wchar_t plugins[MAX_PATH] = { 0 };
    swprintf_s(plugins, L"%s\\..\\lib\\gstreamer-1.0", exeDir);
    bool pluginsStaged = GetFileAttributesW(plugins) != INVALID_FILE_ATTRIBUTES;

    if (FILE* file = diagnosticTraceFile("ui-errors")) {
        SYSTEMTIME now;
        GetLocalTime(&now);
        fprintf(file, "%02u:%02u:%02u.%03u browser started pid=%lu\n", now.wHour, now.wMinute, now.wSecond,
            now.wMilliseconds, GetCurrentProcessId());
        fprintf(file, "  gstreamer runtime beside the exe: %s\n", staged ? "yes" : "NO - helper processes will fail to load");
        fprintf(file, "  gstreamer plugins beside the exe: %s\n", pluginsStaged ? "yes" : "NO - decoding will have no elements");
        wchar_t* wide = exePath;
        int size = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
        if (size > 1) {
            if (char* utf8 = static_cast<char*>(malloc(static_cast<size_t>(size)))) {
                WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8, size, nullptr, nullptr);
                fprintf(file, "  exe: %s\n", utf8);
                free(utf8);
            }
        }
        fclose(file);
    }
}

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    hInst = hInstance;
    writeStartupBanner();
#ifdef _CRTDBG_MAP_ALLOC
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
#endif

    HACCEL hAccelTable, hPreAccelTable;

    INITCOMMONCONTROLSEX InitCtrlEx;

    InitCtrlEx.dwSize = sizeof(INITCOMMONCONTROLSEX);
    InitCtrlEx.dwICC  = 0x00004000; // ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&InitCtrlEx);

    auto options = parseCommandLine();

    if (options.useFullDesktop)
        computeFullDesktopFrame();

    // Init COM
    OleInitialize(nullptr);

    auto factory = WebKitBrowserWindow::create;
    auto& mainWindow = MainWindow::create().leakRef();
    HRESULT hr = mainWindow.init(factory, hInst, options.usesLayeredWebView);
    if (FAILED(hr))
        goto exit;

    ShowWindow(mainWindow.hwnd(), nCmdShow);

    hAccelTable = LoadAccelerators(hInst, MAKEINTRESOURCE(IDC_MINIBROWSER));
    hPreAccelTable = LoadAccelerators(hInst, MAKEINTRESOURCE(IDR_ACCELERATORS_PRE));

    if (options.requestedURL.length())
        mainWindow.loadURL(options.requestedURL.GetBSTR());
    else
        mainWindow.goHome();

#pragma warning(disable:4509)

    // Main message loop:
    __try {
        RunLoop::setWindowsMessageHandler([hAccelTable, hPreAccelTable] (MSG& msg) {
            if (TranslateAccelerator(msg.hwnd, hPreAccelTable, &msg))
                return true;
            bool processed = false;
            if (MainWindow::isInstance(msg.hwnd))
                processed = TranslateAccelerator(msg.hwnd, hAccelTable, &msg);
            return processed;
        });
        RunLoop::run();
    } __except(createCrashReport(GetExceptionInformation()), EXCEPTION_EXECUTE_HANDLER) { }

exit:
#ifdef _CRTDBG_MAP_ALLOC
    _CrtDumpMemoryLeaks();
#endif

    // Shut down COM.
    OleUninitialize();

    return 0;
}
