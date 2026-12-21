/*
 * Copyright (C) 2011-2025 Apple Inc. All rights reserved.
 * Copyright (C) 2013 Nokia Corporation and/or its subsidiary(-ies).
 * Copyright (C) 2016-2019 Igalia S.L.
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

#include "DrawingAreaProxyWC.h"

#if USE(GRAPHICS_LAYER_WC)

#include "DrawingAreaMessages.h"
#include "MessageSenderInlines.h"
#include "UpdateInfo.h"
#include "WebPageProxy.h"
#include <WebCore/PlatformScreen.h>
#include <WebCore/Region.h>

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(DrawingAreaProxyWC);

Ref<DrawingAreaProxyWC> DrawingAreaProxyWC::create(WebPageProxy& page, WebProcessProxy& webProcessProxy)
{
    return adoptRef(*new DrawingAreaProxyWC(page, webProcessProxy));
}

DrawingAreaProxyWC::DrawingAreaProxyWC(WebPageProxy& webPageProxy, WebProcessProxy& webProcessProxy)
    : DrawingAreaProxy(webPageProxy, webProcessProxy)
    , m_exitACRepaintTimer([this] {
        // issues.md row 59: deferred full repaint after the page left accelerated compositing mode.
        // member destruction cancels the timer, so the captured this cannot outlive the object.
        if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "uiExitRepaint fire\n"); fclose(file); }
        if (RefPtr page = this->page())
            page->setViewNeedsDisplay(WebCore::Region(WebCore::IntRect({ }, page->viewSize())));
    })
{
}

void DrawingAreaProxyWC::paint(PlatformPaintContextPtr context, const WebCore::IntRect& rect, WebCore::Region& unpaintedRegion)
{
    unpaintedRegion = rect;

    if (FILE* file = diagnosticTraceFile("nav59")) {
        fprintf(file, "uiDAPAINT backingStore=%d rect=%d,%d %dx%d\n", m_backingStore ? 1 : 0, rect.x(), rect.y(), rect.width(), rect.height());
        fclose(file);
    }
    if (!m_backingStore)
        return;
    m_backingStore->paint(context, rect);
    unpaintedRegion.subtract(WebCore::IntRect({ }, m_backingStore->size()));
}

void DrawingAreaProxyWC::deviceScaleFactorDidChange(CompletionHandler<void()>&& completionHandler)
{
    sizeDidChange();
    completionHandler();
}

// The page needs the panel's real rate or it schedules against a 60 hz assumption, which on a
// 100 hz display means every frame is up to 10 ms stale against a vblank it cannot see.
std::optional<WebCore::FramesPerSecond> DrawingAreaProxyWC::displayNominalFramesPerSecond()
{
    return WebCore::screenRefreshRate();
}

void DrawingAreaProxyWC::sizeDidChange()
{
    discardBackingStore();
    m_currentBackingStoreStateID++;
    if (page())
        send(Messages::DrawingArea::UpdateGeometryWC(m_currentBackingStoreStateID, size(), page()->deviceScaleFactor(), page()->intrinsicDeviceScaleFactor()));
}

void DrawingAreaProxyWC::update(uint64_t backingStoreStateID, UpdateInfo&& updateInfo)
{
    // the web process paints one frame and then waits for this answer before it paints the next one, so a stall
    // where the page is alive and nothing paints is either this function never being called or the answer never
    // arriving. the count here and the count in the web process say which.
    static unsigned s_updatesReceived = 0;
    if (++s_updatesReceived <= 40 || !(s_updatesReceived % 10)) {
        if (FILE* file = diagnosticTraceFile("scene-ack")) {
            fprintf(file, "ui update recv=%u stateID=%llu current=%llu\n", s_updatesReceived,
                static_cast<unsigned long long>(backingStoreStateID), static_cast<unsigned long long>(m_currentBackingStoreStateID));
            fclose(file);
        }
    }
    static unsigned s_uiUpdateLogged = 0;
    if (++s_uiUpdateLogged <= 40 || !(s_uiUpdateLogged % 10)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "uiUpdate n=%u id=%llu cur=%llu incorporate=%d\n", s_uiUpdateLogged,
                static_cast<unsigned long long>(backingStoreStateID), static_cast<unsigned long long>(m_currentBackingStoreStateID),
                backingStoreStateID == m_currentBackingStoreStateID ? 1 : 0);
            fclose(file);
        }
    }
    if (backingStoreStateID == m_currentBackingStoreStateID)
        incorporateUpdate(WTF::move(updateInfo));
    send(Messages::DrawingArea::DisplayDidRefresh(MonotonicTime::now()));
}

void DrawingAreaProxyWC::enterAcceleratedCompositingMode(uint64_t backingStoreStateID, const LayerTreeContext&)
{
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "uiEnterAC stateID=%llu\n", static_cast<unsigned long long>(backingStoreStateID)); fclose(file); }
    m_presentsViaGPU = true;
    discardBackingStore();
}

void DrawingAreaProxyWC::exitAcceleratedCompositingMode(uint64_t, UpdateInfo&&)
{
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "uiExitAC\n"); fclose(file); }
    m_presentsViaGPU = false;
    // issues.md row 59: the web process suspends the gpu-side scene when the page leaves accelerated
    // compositing mode (the layer tree host is kept, not released). kick a full repaint on a short
    // timer anyway: a static page's single first paint can otherwise be lost to the transition and
    // the view stays on the old frame (the youtube -> about:blank repro). discarding the backing
    // store forces the next update to re-incorporate into a fresh one.
    discardBackingStore();
    m_exitACRepaintTimer.startOneShot(WTF::Seconds(0.150));
}

void DrawingAreaProxyWC::incorporateUpdate(UpdateInfo&& updateInfo)
{
    if (FILE* file = diagnosticTraceFile("nav59")) {
        fprintf(file, "uiIncorporate bounds=%d,%d %dx%d rects=%zu handle=%d\n",
            updateInfo.updateRectBounds.x(), updateInfo.updateRectBounds.y(),
            updateInfo.updateRectBounds.width(), updateInfo.updateRectBounds.height(),
            updateInfo.updateRects.size(), updateInfo.bitmapHandle ? 1 : 0);
        fclose(file);
    }
    if (updateInfo.updateRectBounds.isEmpty())
        return;

    if (!m_backingStore)
        m_backingStore.emplace(updateInfo.viewSize, updateInfo.deviceScaleFactor);

    RefPtr page = this->page();
    if (!page)
        return;

    WebCore::Region damageRegion;
    if (updateInfo.scrollRect.isEmpty()) {
        for (const auto& rect : updateInfo.updateRects)
            damageRegion.unite(rect);
    } else
        damageRegion = WebCore::IntRect({ }, page->viewSize());

    m_backingStore->incorporateUpdate(WTF::move(updateInfo));

    page->setViewNeedsDisplay(damageRegion);
}

void DrawingAreaProxyWC::discardBackingStore()
{
    m_backingStore = std::nullopt;
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
