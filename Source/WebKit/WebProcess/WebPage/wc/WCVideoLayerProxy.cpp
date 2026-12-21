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
    createCreditPage(identifier);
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
    // reusing an identifier that the scene has already released was measured on 2026.12.13 to stop the local
    // 4k60 page presenting as well (paints 7, schedule 21, zero presents), so the fresh request stays.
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

void WCVideoLayerProxy::updateVideoFrame(uint64_t sharedHandle, const WebCore::IntSize& size, uint32_t sequence, uint32_t colorimetry)
{
    if (!m_identifier || !sharedHandle)
        return;
    // proof the credit channel works before anything depends on it: the writer side says what it announced and
    // what the compositor says it has copied. if the second number never moves, nothing may be built on it.
    static unsigned announcements = 0;
    ++announcements;
    // the count that separates the two halves: this line says how many frames left the web process, and
    // setExternal in the gpu process says how many arrived. anything between them is the message.
    if (announcements <= 10 || !(announcements % 60)) {
        if (FILE* file = diagnosticTraceFile("scene-ack")) {
            fprintf(file, "web announce n=%u seq=%u\n", announcements, sequence);
            fclose(file);
        }
    }
    if (!(announcements % 120)) {
        if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
            fprintf(file, "credit announced=%u credit=%u\n", sequence, paintedCredit());
            fclose(file);
        }
    }
    if (auto* connection = WebProcess::singleton().existingGPUProcessConnection())
        connection->connection().send(Messages::GPUConnectionToWebProcess::UpdateWCVideoLayerTexture(m_identifier, sharedHandle, size, sequence, colorimetry), 0);
}

uint32_t WCVideoLayerProxy::paintedCredit() const
{
    auto* page = m_creditPage.load(std::memory_order_acquire);
    auto credit = page ? page->load(std::memory_order_relaxed) : 0;
    // a compositor that stalls will not stall on request, and the writer's behaviour during a stall is the last
    // thing a1c has to prove: it must drop frames, never wait, and recover the moment the credit returns. so the
    // stall is produced here instead of hoped for, by freezing this answer for a window that starts a fixed time
    // after the first read. the writer only ever sees a credit that stops moving, which is exactly what a stalled
    // compositor looks like from there.
    static const unsigned stallMs = [] {
        auto* value = getenv("WEBKIT_VIDEO_CREDIT_STALL_MS");
        return value ? static_cast<unsigned>(atoi(value)) : 0u;
    }();
    if (!stallMs)
        return credit;
    static const unsigned long long afterMs = [] {
        auto* value = getenv("WEBKIT_VIDEO_CREDIT_STALL_AFTER_MS");
        return value ? static_cast<unsigned long long>(atoll(value)) : 6000ull;
    }();
    static const unsigned long long firstRead = GetTickCount64();
    static unsigned long long stallFrom = 0;
    static unsigned long long stallUntil = 0;
    static uint32_t anchor = 0;
    static bool released = false;
    auto now = GetTickCount64();
    if (!stallFrom && now - firstRead >= afterMs) {
        stallFrom = now;
        stallUntil = now + stallMs;
        anchor = credit;
        WTFLogAlways("WCVideoLayerProxy: credit stalled at %u for %u ms", credit, stallMs);
    }
    if (stallFrom && now < stallUntil)
        return anchor;
    if (stallFrom && !released) {
        released = true;
        WTFLogAlways("WCVideoLayerProxy: credit released at %u after %u ms", credit, stallMs);
    }
    return credit;
}

void WCVideoLayerProxy::createCreditPage(uint64_t identifier)
{
    // the gpu process opens this by name the first time it paints the layer, so there is no message, no
    // generator and no argument plumbed through an existing one. one page, one counter.
    // set is not the same as on: an env knob read with getenv alone turns on for the value zero.
    auto* creditValue = getenv("WEBKIT_VIDEO_CREDIT");
    if (!creditValue || !creditValue[0] || creditValue[0] == '0')
        return;
    WCHAR name[64];
    swprintf(name, 64, L"Local\carnelian-video-credit-%llx", static_cast<unsigned long long>(identifier));
    m_creditMapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 4096, name);
    if (!m_creditMapping) {
        WTFLogAlways("WCVideoLayerProxy: credit page could not be created errno=%lu", GetLastError());
        return;
    }
    auto* value = static_cast<std::atomic<uint32_t>*>(MapViewOfFile(m_creditMapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(std::atomic<uint32_t>)));
    if (!value) {
        CloseHandle(m_creditMapping);
        m_creditMapping = nullptr;
        return;
    }
    value->store(0, std::memory_order_relaxed);
    m_creditPage.store(value, std::memory_order_release);
    WTFLogAlways("WCVideoLayerProxy: credit page ready for layer %llx", static_cast<unsigned long long>(identifier));
}

void WCVideoLayerProxy::releaseCreditPage()
{
    if (auto* page = m_creditPage.exchange(nullptr))
        UnmapViewOfFile(page);
    if (m_creditMapping) {
        CloseHandle(m_creditMapping);
        m_creditMapping = nullptr;
    }
}

WCVideoLayerProxy::~WCVideoLayerProxy()
{
    releaseCreditPage();
    if (!m_identifier)
        return;
    if (auto* connection = WebProcess::singleton().existingGPUProcessConnection())
        connection->connection().send(Messages::GPUConnectionToWebProcess::ReleaseWCVideoLayer(m_identifier), 0);
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
