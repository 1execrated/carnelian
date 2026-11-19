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
#include "WCVideoLayerProxy.h"

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)

#include "GPUConnectionToWebProcessMessages.h"
#include "GPUProcessConnection.h"
#include "WebProcess.h"
#include <WebCore/FloatSize.h>

namespace WebKit {

WCVideoLayerProxy::WCVideoLayerProxy()
{
    auto& connection = WebProcess::singleton().ensureGPUProcessConnection().connection();
    auto sendResult = connection.sendSync(Messages::GPUConnectionToWebProcess::CreateWCVideoLayer({ 1920, 1080 }), { });
    if (!sendResult.succeeded())
        return;
    auto [identifier] = sendResult.reply();
    if (!identifier)
        return;
    m_identifier = identifier;
    m_lastIdentifier = identifier;
    addContentBufferIdentifier(identifier);
    WTFLogAlways("WCVideoLayerProxy: gpu side layer ready, identifier %llu", static_cast<unsigned long long>(identifier));
}

uint64_t WCVideoLayerProxy::ensureSharedTextureHandle(const WebCore::IntSize& size)
{
    auto existing = m_sharedTextureHandle.load();
    if (existing || !m_identifier)
        return existing;
    auto& connection = WebProcess::singleton().ensureGPUProcessConnection().connection();
    auto sendResult = connection.sendSync(Messages::GPUConnectionToWebProcess::AcquireWCVideoLayerSharedTexture(m_identifier, size), { });
    if (!sendResult.succeeded())
        return 0;
    auto [handle] = sendResult.reply();
    if (handle) {
        m_sharedTextureHandle = handle;
        WTFLogAlways("WCVideoLayerProxy: gpu owned shared texture handle %llu", static_cast<unsigned long long>(handle));
    }
    return handle;
}

Vector<uint64_t> WCVideoLayerProxy::takeContentBufferIdentifiers()
{
    // the first handoff uses the identifier from the create message, after the scene consumed it ask
    // for a fresh one, the gpu process keeps handing the same buffer identifier back after release.
    auto identifiers = WebCore::WCPlatformLayer::takeContentBufferIdentifiers();
    if (!identifiers.isEmpty() || !m_identifier)
        return identifiers;
    auto& connection = WebProcess::singleton().ensureGPUProcessConnection().connection();
    auto sendResult = connection.sendSync(Messages::GPUConnectionToWebProcess::AcquireWCVideoLayerIdentifier(m_identifier), { });
    if (!sendResult.succeeded())
        return identifiers;
    auto [newIdentifier] = sendResult.reply();
    if (newIdentifier) {
        identifiers.append(newIdentifier);
        m_lastIdentifier = newIdentifier;
    }
    return identifiers;
}

void WCVideoLayerProxy::updateVideoFrame(uint64_t sharedHandle, const WebCore::IntSize& size, uint32_t sequence)
{
    if (!m_identifier || !sharedHandle)
        return;
    if (auto* connection = WebProcess::singleton().existingGPUProcessConnection())
        connection->connection().send(Messages::GPUConnectionToWebProcess::UpdateWCVideoLayerTexture(m_identifier, sharedHandle, size, sequence), 0);
}

WCVideoLayerProxy::~WCVideoLayerProxy()
{
    if (!m_identifier)
        return;
    if (auto* connection = WebProcess::singleton().existingGPUProcessConnection())
        connection->connection().send(Messages::GPUConnectionToWebProcess::ReleaseWCVideoLayer(m_identifier), 0);
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
