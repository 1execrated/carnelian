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

#include "WCVideoLayerManager.h"

#include <windows.h>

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
    attachCreditPage(value, *m_layers.get(value));
    WTFLogAlways("WCVideoLayerManager: created layer %llu for the web process", static_cast<unsigned long long>(value));
    // a page that plays ads makes and breaks video elements, and each one is a layer with textures behind it.
    // created minus destroyed is the only number that says whether those layers are actually going away.
    if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
        static unsigned created = 0;
        fprintf(file, "layer created id=%llu created=%u live=%u\n", static_cast<unsigned long long>(value), ++created, m_layers.size());
        fclose(file);
    }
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

void WCVideoLayerManager::updateTexture(uint64_t identifier, uint64_t sharedHandle, WebCore::IntSize size, uint32_t sequence, uint32_t colorimetry)
{
    auto* layer = m_layers.get(identifier);
    if (!layer)
        return;
    if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
        fprintf(file, "update texture handle=%llu size=%dx%d seq=%u\n", static_cast<unsigned long long>(sharedHandle), size.width(), size.height(), sequence);
        fclose(file);
    }
    if (!m_creditPages.contains(identifier))
        attachCreditPage(identifier, *layer);
    layer->setExternalTexture(sharedHandle, size, sequence, colorimetry);
}

void WCVideoLayerManager::attachCreditPage(uint64_t identifier, WCVideoLayer& layer)
{
    // no message and no generator: both sides derive the name from the layer identifier, the web process
    // creates it, the gpu process opens it. one relaxed store per painted frame in exchange for a writer that
    // knows which slot the compositor has finished with.
    static const bool creditEnabled = getenv("WEBKIT_VIDEO_CREDIT");
    if (!creditEnabled)
        return;
    WCHAR name[64];
    swprintf(name, 64, L"Local\carnelian-video-credit-%llx", static_cast<unsigned long long>(identifier));
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
    if (!mapping) {
        static unsigned openFailures = 0;
        if (openFailures++ < 8) {
            if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
                fprintf(file, "credit page not there yet for layer=%llx errno=%lu\n", static_cast<unsigned long long>(identifier), GetLastError());
                fclose(file);
            }
        }
        return;
    }
    auto* value = static_cast<std::atomic<uint32_t>*>(MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(std::atomic<uint32_t>)));
    if (!value) {
        CloseHandle(mapping);
        return;
    }
    auto page = makeUniqueWithoutFastMallocCheck<CreditPage>();
    page->mapping = mapping;
    page->value = value;
    m_creditPages.add(identifier, WTF::move(page));
    layer.setCreditPointer(value);
    if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
        fprintf(file, "credit page attached for layer=%llx\n", static_cast<unsigned long long>(identifier));
        fclose(file);
    }
}

void WCVideoLayerManager::destroyLayer(uint64_t identifier)
{
    if (auto page = m_creditPages.take(identifier)) {
        if (page->value)
            UnmapViewOfFile(page->value);
        if (page->mapping)
            CloseHandle(page->mapping);
    }
    auto layer = m_layers.take(identifier);
    if (!layer)
        return;
    // destroying the layer notifies the content buffer client, which clears the scene contents layer
    // and removes the content buffer from the manager.
    WTFLogAlways("WCVideoLayerManager: destroying layer %llu", static_cast<unsigned long long>(identifier));
    if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
        static unsigned destroyed = 0;
        fprintf(file, "layer destroyed id=%llu destroyed=%u live=%u\n", static_cast<unsigned long long>(identifier), ++destroyed, m_layers.size());
        fclose(file);
    }
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
