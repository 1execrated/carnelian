/*
 * Copyright (C) 2021 Sony Interactive Entertainment Inc.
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


#include <EGL/egl.h>
#include <cstdarg>
#include <process.h>
#include "WCSceneContext.h"

#if USE(GRAPHICS_LAYER_WC)

#include <WebCore/GLContext.h>
#include <WebCore/PlatformDisplay.h>
#include <WebCore/TextureMapper.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCSceneContext);

// the present line says which interval a run used, and a run whose interval is wrong has to say why rather
// than only what: a failed eglSwapInterval, a display that was never resolved and a call that never happened
// all used to print the same default 1.
static void swapIntervalLog(const char* message)
{
    if (FILE* file = diagnosticTraceFile("scene-repaints")) {
        fprintf(file, "%s", message);
        fclose(file);
    }
}

WCSceneContext::WCSceneContext(uint64_t nativeWindow)
    : m_glContext(WebCore::GLContext::create(WebCore::PlatformDisplay::sharedDisplay(), reinterpret_cast<GLNativeWindowType>(nativeWindow)))
{
    char line[128];
    snprintf(line, sizeof(line), "scene context built: pid=%d ctx=%p interval=%d\n",
        _getpid(), static_cast<void*>(this), m_swapInterval);
    swapIntervalLog(line);
}

WCSceneContext::~WCSceneContext()
{
    if (FILE* file = diagnosticTraceFile("nav59")) {
        fprintf(file, "gpuSceneContextDtor ctx=%p\n", static_cast<void*>(this));
        fclose(file);
    }
}

bool WCSceneContext::makeContextCurrent()
{
    if (!m_glContext)
        return false;
    return m_glContext->makeContextCurrent();
}

std::unique_ptr<WebCore::TextureMapper> WCSceneContext::createTextureMapper()
{
    return WebCore::TextureMapper::create();
}

void WCSceneContext::swapBuffers()
{
#if PLATFORM(WIN)
    // the desktop present path here waits three refresh periods per swap at interval 1, which on a 100 hz
    // panel is 30.9 presents a second and 15.5 video copies a second while the player is pushing 60, and on
    // youtube it was 14 presents a second against a player pushing 60. a closing window is not worth half the
    // frame rate, so 0 is the default and WEBKIT_EGL_SWAP_INTERVAL_1 asks for vsync back.
    //
    // the condition is the value itself and not a "done" flag: a flag is a second piece of state that has to
    // agree with this one, and a measured run had a fresh context report the flag as already set on its first
    // swap while the interval was still the untouched default. a value test cannot disagree with itself, and
    // a refused request lands on -1 so the call is made once per context either way.
    if (m_swapInterval == 1) {
        if (getenv("WEBKIT_EGL_SWAP_INTERVAL_1")) {
            m_swapInterval = 1;
            char line[160];
            snprintf(line, sizeof(line), "swap interval: pid=%d ctx=%p kept at 1, WEBKIT_EGL_SWAP_INTERVAL_1 is set\n",
                _getpid(), static_cast<void*>(this));
            swapIntervalLog(line);
        } else {
            // the display has to come from the shared platform display: eglGetCurrentDisplay() answers no
            // display on this thread, which is why every earlier run that set this knob ran at interval 1
            // and nobody could tell.
            auto& platformDisplay = WebCore::PlatformDisplay::sharedDisplay();
            EGLDisplay display = platformDisplay.angleEGLDisplay();
            if (display == EGL_NO_DISPLAY)
                display = platformDisplay.eglDisplay();
            // -1 means asked and refused, which is a different fact from the unset 1 and has to be visible:
            // the knob silently doing nothing is what made every earlier "interval 0" run a lie.
            EGLBoolean accepted = display != EGL_NO_DISPLAY ? eglSwapInterval(display, 0) : EGL_FALSE;
            m_swapInterval = accepted ? 0 : -1;
            char line[224];
            snprintf(line, sizeof(line), "swap interval: pid=%d ctx=%p display=%p accepted=%d error=0x%04x -> %d\n",
                _getpid(), static_cast<void*>(this),
                reinterpret_cast<void*>(display), accepted, eglGetError(), m_swapInterval);
            swapIntervalLog(line);
        }
    }
#endif
    m_glContext->swapBuffers();
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
