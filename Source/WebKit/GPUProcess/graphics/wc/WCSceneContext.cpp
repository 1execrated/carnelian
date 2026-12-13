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

#include <EGL/egl.h>
#include <cstdlib>
#include "WCSceneContext.h"

#if USE(GRAPHICS_LAYER_WC)

#include <WebCore/GLContext.h>
#include <WebCore/PlatformDisplay.h>
#include <WebCore/TextureMapper.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCSceneContext);

WCSceneContext::WCSceneContext(uint64_t nativeWindow)
    : m_glContext(WebCore::GLContext::create(WebCore::PlatformDisplay::sharedDisplay(), reinterpret_cast<GLNativeWindowType>(nativeWindow)))
{
}

WCSceneContext::~WCSceneContext() = default;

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
    // panel is 30.9 presents a second and 15.5 video copies a second while the player is pushing 60. a
    // closing window is not worth half the frame rate, so 0 is the default and WEBKIT_EGL_SWAP_INTERVAL_1
    // asks for vsync back.
    static bool swapIntervalSet = false;
    if (!swapIntervalSet) {
        swapIntervalSet = true;
        if (!getenv("WEBKIT_EGL_SWAP_INTERVAL_1")) {
            // the display has to come from the shared platform display: eglGetCurrentDisplay() answers no
            // display on this thread, which is why every earlier run that set this knob ran at interval 1
            // and nobody could tell.
            auto& platformDisplay = WebCore::PlatformDisplay::sharedDisplay();
            EGLDisplay display = platformDisplay.angleEGLDisplay();
            if (display == EGL_NO_DISPLAY)
                display = platformDisplay.eglDisplay();
            // -1 means asked and refused, which is a different fact from the default 1 and has to be visible:
            // the knob silently doing nothing is what made every earlier "interval 0" run a lie.
            m_swapInterval = (display != EGL_NO_DISPLAY && eglSwapInterval(display, 0)) ? 0 : -1;
        }
    }
#endif
    m_glContext->swapBuffers();
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
