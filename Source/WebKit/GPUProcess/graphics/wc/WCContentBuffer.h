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

#include "WCContentBufferIdentifier.h"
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

#include "WCContentBufferManager.h"
#include <WebCore/ProcessIdentifier.h>
#include <WebCore/TextureMapperPlatformLayer.h>
#include <wtf/TZoneMallocInlines.h>

namespace WebKit {

class WCContentBuffer final : WebCore::TextureMapperPlatformLayer::Client {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(WCContentBuffer);
public:
    class Client {
    public:
        virtual void platformLayerWillBeDestroyed() = 0;
        virtual void platformLayerNeedsDisplay() { }
    };
    
    WCContentBuffer(WCContentBufferManager& manager, WebCore::ProcessIdentifier processIdentifier, WebCore::TextureMapperPlatformLayer* platformLayer)
        : m_manager(manager)
        , m_processIdentifier(processIdentifier)
        , m_platformLayer(platformLayer)
    {
        m_platformLayer->setClient(this);
        if (FILE* file = diagnosticTraceFile("scene-repaints")) {
            fprintf(file, "buffer ctor buffer=%p platformLayer=%p id=%llu\n", static_cast<void*>(this),
                static_cast<void*>(m_platformLayer), identifier().toUInt64());
            fclose(file);
        }
    }

    ~WCContentBuffer()
    {
        if (FILE* file = diagnosticTraceFile("scene-repaints")) {
            fprintf(file, "buffer dtor buffer=%p platformLayer=%p id=%llu\n", static_cast<void*>(this),
                static_cast<void*>(m_platformLayer), identifier().toUInt64());
            fclose(file);
        }
        m_platformLayer->setClient(nullptr);
    }

    // who currently owns the door. a layer that is going away may only clear it if it still holds it: the watch
    // page attaches the same buffer to a new layer while the old one is being torn down, and an unconditional
    // clear in the old layer's destructor takes the client away from the live layer.
    Client* client() const { return m_client; }

    void setClient(Client* client)
    {
        m_client = client;
    }

    WebCore::TextureMapperPlatformLayer* platformLayer() const
    {
        return m_platformLayer;
    }

    WCContentBufferIdentifier identifier()
    {
        return m_identifier;
    }

private:
    void platformLayerWillBeDestroyed() override
    {
        if (m_client)
            m_client->platformLayerWillBeDestroyed();
        m_manager.removeContentBuffer(m_processIdentifier, *this);
    }
    void setPlatformLayerNeedsDisplay() override
    {
        // this is the only door a decoded frame has into the scene, and it is shut whenever m_client is null.
        static unsigned s_needsDisplayCalls = 0;
        static unsigned s_needsDisplayDropped = 0;
        ++s_needsDisplayCalls;
        if (!m_client)
            ++s_needsDisplayDropped;
        if (s_needsDisplayCalls <= 10 || !(s_needsDisplayCalls % 60)) {
            if (FILE* file = diagnosticTraceFile("scene-repaints")) {
                fprintf(file, "needsDisplay n=%u dropped=%u attached=%d\n",
                    s_needsDisplayCalls, s_needsDisplayDropped, m_client ? 1 : 0);
                fclose(file);
            }
        }
        if (m_client)
            m_client->platformLayerNeedsDisplay();
    }

    WCContentBufferManager& m_manager;
    WebCore::ProcessIdentifier m_processIdentifier;
    WCContentBufferIdentifier m_identifier { WCContentBufferIdentifier::generate() };
    WebCore::TextureMapperPlatformLayer* m_platformLayer;
    Client* m_client { nullptr };
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
