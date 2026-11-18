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

#pragma once

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)

#include <WebCore/TextureMapperPlatformLayer.h>
#include <memory>
#include <wtf/TZoneMalloc.h>

namespace WebCore {
class TextureMapper;
}

namespace WebKit {

// the wc compositor half of the stage 2 frame path. owns one d3d11 nv12 twin plus the two angle
// pbuffer surfaces that expose it to the compositor as gl textures, and the gpu copy from a decoded
// frame into the twin. no cpu pixels, the compositor only ever sees the gl textures.
//
// today the frame comes from a small decode pipeline it runs itself, gated by
// WEBKIT_STAGE2_TEXTURE_TEST, so the compositor path can be measured before any player moves. the
// real source becomes the gpu process player or a shared handle in the next step.
class WCVideoLayer final : public WebCore::TextureMapperPlatformLayer {
    WTF_MAKE_TZONE_ALLOCATED(WCVideoLayer);
public:
    WCVideoLayer();
    ~WCVideoLayer() final;

    // TextureMapperPlatformLayer
    void paintToTextureMapper(WebCore::TextureMapper&, const WebCore::FloatRect&, const WebCore::TransformationMatrix&, float) final;

    bool failed() const { return m_failed; }
    unsigned copyCount() const { return m_copyCount; }
    unsigned bindCount() const { return m_bindCount; }

private:
    bool ensureInitialized();
    void releasePlanes();
    bool bindPlanes();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_initialized { false };
    bool m_failed { false };
    unsigned m_copyCount { 0 };
    unsigned m_bindCount { 0 };
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
