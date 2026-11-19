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

#include "config.h"
#include "WCVideoLayerManager.h"

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)

#include "WCContentBufferIdentifier.h"
#include "WCContentBufferManager.h"
#include "WCVideoLayer.h"
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

WCVideoLayerManager& WCVideoLayerManager::singleton()
{
    static NeverDestroyed<WCVideoLayerManager> manager;
    return manager;
}

std::optional<uint64_t> WCVideoLayerManager::createLayer(WebCore::ProcessIdentifier processIdentifier, WebCore::FloatSize size)
{
    UNUSED_PARAM(size);
    auto layer = makeUnique<WCVideoLayer>();
    auto identifier = WCContentBufferManager::singleton().acquireContentBufferIdentifier(processIdentifier, layer.get());
    if (!identifier)
        return std::nullopt;
    auto value = identifier->toUInt64();
    m_processIdentifier = processIdentifier;
    m_layers.add(value, WTF::move(layer));
    WTFLogAlways("WCVideoLayerManager: created layer %llu for the web process", static_cast<unsigned long long>(value));
    return value;
}

std::optional<uint64_t> WCVideoLayerManager::acquireIdentifier(uint64_t identifier)
{
    auto* layer = m_layers.get(identifier);
    if (!layer)
        return std::nullopt;
    if (!m_processIdentifier)
        return std::nullopt;
    auto contentBufferIdentifier = WCContentBufferManager::singleton().acquireContentBufferIdentifier(*m_processIdentifier, layer);
    if (!contentBufferIdentifier)
        return std::nullopt;
    return contentBufferIdentifier->toUInt64();
}

std::optional<uint64_t> WCVideoLayerManager::acquireSharedTexture(uint64_t identifier, const WebCore::IntSize& size)
{
    auto* layer = m_layers.get(identifier);
    if (!layer)
        return std::nullopt;
    auto handle = layer->createOwnedSharedTexture(size);
    if (!handle)
        return std::nullopt;
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
}

void WCVideoLayerManager::updateTexture(uint64_t identifier, uint64_t sharedHandle, WebCore::IntSize size, uint32_t sequence)
{
    auto* layer = m_layers.get(identifier);
    if (!layer)
        return;
    if (FILE* file = fopen("M:/logs/wc-video-layer.txt", "a")) {
        fprintf(file, "update texture handle=%llu size=%dx%d seq=%u\n", static_cast<unsigned long long>(sharedHandle), size.width(), size.height(), sequence);
        fclose(file);
    }
    layer->setExternalTexture(sharedHandle, size, sequence);
}

void WCVideoLayerManager::destroyLayer(uint64_t identifier)
{
    auto layer = m_layers.take(identifier);
    if (!layer)
        return;
    // destroying the layer notifies the content buffer client, which clears the scene contents layer
    // and removes the content buffer from the manager.
    WTFLogAlways("WCVideoLayerManager: destroying layer %llu", static_cast<unsigned long long>(identifier));
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
