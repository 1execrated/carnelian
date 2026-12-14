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

#include <WebCore/FloatSize.h>
#include <WebCore/IntSize.h>
#include <WebCore/ProcessIdentifier.h>
#include <optional>
#include <atomic>
#include <wtf/HashMap.h>
#include <wtf/NeverDestroyed.h>

namespace WebKit {

class WCVideoLayer;

// owns the gpu process side video layers, one per accelerated video element. creating one registers
// it with the content buffer manager so the wc scene can pick it up by identifier, and the layer is
// destroyed by the release message from the web process.
class WCVideoLayerManager {
public:
    WCVideoLayerManager() = default;
    static WCVideoLayerManager& singleton();

    std::optional<uint64_t> createLayer(WebCore::ProcessIdentifier, WebCore::FloatSize);
    std::optional<uint64_t> acquireIdentifier(uint64_t identifier);
    std::optional<uint64_t> acquireSharedTexture(uint64_t identifier, const WebCore::IntSize&);
    void updateTexture(uint64_t identifier, uint64_t sharedHandle, WebCore::IntSize, uint32_t sequence, uint32_t colorimetry);
    void destroyLayer(uint64_t identifier);

private:
    // the credit page is created by the web process the moment it learns its layer identifier, so the gpu side
    // opens it lazily and keeps it for the layer's lifetime.
    struct CreditPage {
        HANDLE mapping { nullptr };
        std::atomic<uint32_t>* value { nullptr };
    };
    void attachCreditPage(uint64_t identifier, WCVideoLayer&);
    HashMap<uint64_t, std::unique_ptr<CreditPage>> m_creditPages;
    HashMap<uint64_t, std::unique_ptr<WCVideoLayer>> m_layers;
    std::optional<WebCore::ProcessIdentifier> m_processIdentifier;
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
