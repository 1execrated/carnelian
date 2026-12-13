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

#pragma once

#if USE(GRAPHICS_LAYER_WC)

#include <wtf/TZoneMalloc.h>

namespace WebCore {
class GLContext;
class TextureMapper;
}

namespace WebKit {

class WCSceneContext {
    WTF_MAKE_TZONE_ALLOCATED(WCSceneContext);
public:
    explicit WCSceneContext(uint64_t nativeWindow);
    ~WCSceneContext();

    bool makeContextCurrent();
    std::unique_ptr<WebCore::TextureMapper> createTextureMapper();
    void swapBuffers();
    // 1 is the egl default, which is vsync. a measurement that says "presented at 15 a second" is meaningless
    // without saying which of the two it was, so the value a run actually ran with travels with the line.
    int swapInterval() const { return m_swapInterval; }

private:
    const std::unique_ptr<WebCore::GLContext> m_glContext;
    // 1 means "not asked yet and the egl default". it is the state the request needs, so there is no
    // separate flag to disagree with it: a flag did disagree, on the first swap of a fresh context.
    int m_swapInterval { 1 };
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
