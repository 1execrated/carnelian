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

#include <WebCore/IntSize.h>
#include <WebCore/WCMediaPlatformLayer.h>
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
// two sources, the real one, a shared texture handle from the web process player, handed over by the
// WCVideoLayerManager, and a synthetic clip it decodes itself under WEBKIT_STAGE2_SYNTHETIC so the
// compositor path can be measured on its own. the synthetic one never feeds a page's video.
class WCVideoLayer final : public WebCore::TextureMapperPlatformLayer {
    WTF_MAKE_TZONE_ALLOCATED(WCVideoLayer);
public:
    WCVideoLayer();
    ~WCVideoLayer() final;

    // TextureMapperPlatformLayer
    void paintToTextureMapper(WebCore::TextureMapper&, const WebCore::FloatRect&, const WebCore::TransformationMatrix&, float) final;

    // the real frame source, a keyed mutex shared texture from the web process player.
    void setExternalTexture(uint64_t sharedHandle, const WebCore::IntSize&, uint32_t sequence, uint32_t colorimetry);
    // the credit the writer needs: the last sequence this layer actually copied for a paint. it lives in a
    // named page shared with the web process, so publishing it costs one relaxed store and no message.
    void setCreditPointer(std::atomic<uint32_t>* credit) { m_credit = credit; }

    // tier 2 seam, the gpu process allocates the shared texture and the web process opens the handle.
    void* createOwnedSharedTexture(const WebCore::IntSize&);

    bool failed() const { return m_failed; }
    unsigned copyCount() const { return m_copyCount; }
    unsigned bindCount() const { return m_bindCount; }

private:
    bool ensureCompositorResources();
    bool ensureSyntheticSource();
    bool openExternalTexture();
    void releaseExternalTexture();
    void destroySyntheticSource();
    void releasePlanes();
    void destroyPlanes();
    bool bindPlanes();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
    bool m_initialized { false };
    bool m_syntheticInitialized { false };
    bool m_failed { false };
    std::atomic<uint32_t>* m_credit { nullptr };
    unsigned m_copyCount { 0 };
    unsigned m_bindCount { 0 };
    unsigned m_paintEntries { 0 };
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
