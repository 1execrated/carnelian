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
    void updateTexture(uint64_t identifier, uint64_t sharedHandle, WebCore::IntSize, uint32_t sequence);
    void destroyLayer(uint64_t identifier);

private:
    HashMap<uint64_t, std::unique_ptr<WCVideoLayer>> m_layers;
    std::optional<WebCore::ProcessIdentifier> m_processIdentifier;
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
