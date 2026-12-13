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

#include <WebCore/WCMediaPlatformLayer.h>
#include <atomic>
#include <windows.h>

namespace WebKit {

// the web process half of the stage 2 video layer. it asks the gpu process for a WCVideoLayer and
// hands its content buffer identifier to the wc scene through the platform layer path, so a real
// video element's graphics layer samples the compositor side texture instead of a cpu bitmap.
class WCVideoLayerProxy final : public WebCore::WCMediaPlatformLayer {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(WCVideoLayerProxy);
public:
    WCVideoLayerProxy();
    ~WCVideoLayerProxy() final;

    // WebCore::WCMediaPlatformLayer
    void updateVideoFrame(uint64_t sharedHandle, const WebCore::IntSize&, uint32_t sequence) final;

    // WebCore::WCPlatformLayer
    // the scene consumes an identifier when it binds the layer, so every time the layer update carries
    // a platform layer change ask the gpu process for a fresh one.
    Vector<uint64_t> takeContentBufferIdentifiers() final;

    uint64_t ensureSharedTextureHandle(const WebCore::IntSize&) final;
    uint64_t sharedTextureHandle() const final { return m_sharedTextureHandle; }

    // the last sequence the compositor says it copied for this layer. the writer uses it to pick a slot it may
    // write without ever waiting on the gpu.
    uint32_t paintedCredit() const final
    {
        auto* page = m_creditPage.load(std::memory_order_acquire);
        return page ? page->load(std::memory_order_relaxed) : 0;
    }

private:
    void createCreditPage(uint64_t identifier);
    void releaseCreditPage();
    HANDLE m_creditMapping { nullptr };
    mutable std::atomic<std::atomic<uint32_t>*> m_creditPage { nullptr };
    uint64_t m_identifier { 0 };
    mutable std::atomic<uint64_t> m_sharedTextureHandle { 0 };
    uint64_t m_lastIdentifier { 0 };
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
