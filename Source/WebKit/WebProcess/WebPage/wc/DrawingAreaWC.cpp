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

#include "DrawingAreaWC.h"

#if USE(GRAPHICS_LAYER_WC)

#include "DrawingAreaProxyMessages.h"
#include "GraphicsLayerWC.h"
#include "ImageBufferShareableBitmapBackend.h"
#include "MessageSenderInlines.h"
#include "RemoteRenderingBackendProxy.h"
#include "RemoteWCLayerTreeHostProxy.h"
#include "UpdateInfo.h"
#include "WebFrame.h"
#include "WebPage.h"
#include "WebPageCreationParameters.h"
#include "WebPageInlines.h"
#include "WebPreferencesKeys.h"
#include "WebProcess.h"
#include <WebCore/ImageBuffer.h>
#include <WebCore/LocalFrame.h>
#include <WebCore/LocalFrameView.h>
#include <WebCore/Page.h>
#include <WebCore/Settings.h>
#include <wtf/Borrow.h>
#include <wtf/text/MakeString.h>

namespace WebKit {
using namespace WebCore;

DrawingAreaWC::DrawingAreaWC(WebPage& webPage, const WebPageCreationParameters& parameters)
    : DrawingArea(parameters.drawingAreaIdentifier, webPage)
    , m_remoteWCLayerTreeHostProxy(makeUniqueWithoutRefCountedCheck<RemoteWCLayerTreeHostProxy>(webPage, parameters.usesOffscreenRendering))
    , m_usesOffscreenRendering(parameters.usesOffscreenRendering)
    , m_layerFactory(*this)
    , m_updateRenderingTimer(*this, &DrawingAreaWC::updateRendering)
    , m_commitQueue(WorkQueue::create("DrawingAreaWC CommitQueue"_s))
{
}

DrawingAreaWC::~DrawingAreaWC()
{
    while (auto layer = m_liveGraphicsLayers.removeHead())
        layer->clearObserver();
}

GraphicsLayerFactory* DrawingAreaWC::graphicsLayerFactory()
{
    return &m_layerFactory;
}

void DrawingAreaWC::updateRootLayers()
{
    for (auto& rootLayer : borrow(m_rootLayers).get()) {
        Vector<Ref<GraphicsLayer>> children;
        if (rootLayer.contentLayer) {
            children.append(*rootLayer.contentLayer);
            if (rootLayer.viewOverlayRootLayer)
                children.append(*rootLayer.viewOverlayRootLayer);
        }
        rootLayer.layer->setChildren(WTF::move(children));
    }
    triggerRenderingUpdate();
}

RemoteWCLayerTreeHostProxy& DrawingAreaWC::ensureRemoteWCLayerTreeHostProxy()
{
    if (!m_remoteWCLayerTreeHostProxy)
        // raw new wrapped in the unique_ptr, the same construction makeUniqueWithoutRefCountedCheck
        // does internally: that helper returns a const unique_ptr (it exists to initialize const
        // members) and WTF::makeUnique refuses this RefCounted type, so neither can reassign.
        m_remoteWCLayerTreeHostProxy = std::unique_ptr<RemoteWCLayerTreeHostProxy>(new RemoteWCLayerTreeHostProxy(m_webPage.get(), m_usesOffscreenRendering));
    return *m_remoteWCLayerTreeHostProxy;
}

void DrawingAreaWC::setRootCompositingLayer(WebCore::Frame& frame, GraphicsLayer* rootGraphicsLayer)
{
    if (FILE* file = diagnosticTraceFile("nav59")) {
        bool contentBefore = false;
        for (auto& rootLayer : m_rootLayers)
            if (rootLayer.frameID == frame.frameID() && rootLayer.contentLayer)
                contentBefore = true;
        fprintf(file, "srcl enter=%d frame=%llu contentBefore=%d roots=%zu\n", rootGraphicsLayer ? 1 : 0,
            static_cast<unsigned long long>(frame.frameID().toUInt64()), contentBefore ? 1 : 0, m_rootLayers.size());
        fclose(file);
    }
    for (auto& rootLayer : m_rootLayers) {
        if (rootLayer.frameID == frame.frameID())
            rootLayer.contentLayer = rootGraphicsLayer;
    }
    if (rootGraphicsLayer) {
        // issues.md row 59: entering accelerated compositing mode resumes the gpu scene if a previous
        // exit suspended it. the host itself is created lazily on the first update, so a fresh proxy
        // simply has nothing to resume.
        ensureRemoteWCLayerTreeHostProxy().setSuspended(false);
        send(Messages::DrawingAreaProxy::EnterAcceleratedCompositingMode(m_backingStoreStateID, { }));
    } else if (m_remoteWCLayerTreeHostProxy) {
        // issues.md row 59: leaving accelerated compositing mode suspends the gpu scene instead of
        // releasing it. the scene stops presenting - the hwnd's swap chain stays alive but idle - so
        // gdi painting of the non-accelerated page is visible over the bitblt front buffer, and the
        // scene's layer map stays intact, so re-entering accelerated compositing mode resumes
        // presenting against the deltas that accumulated while suspended. releasing and recreating
        // the host instead lost the root layer (the web process only ever sends deltas, and the root
        // layer's add was already consumed by the old host), so the recreated scene never presented
        // again.
        m_remoteWCLayerTreeHostProxy->setSuspended(true);
        send(Messages::DrawingAreaProxy::ExitAcceleratedCompositingMode(m_backingStoreStateID, UpdateInfo()));
    }
    updateRootLayers();
}

void DrawingAreaWC::addRootFrame(WebCore::FrameIdentifier frameID)
{
    auto layer = GraphicsLayer::create(graphicsLayerFactory(), this->m_rootLayerClient);
    layer->setName(makeString("drawing area root "_s, frameID.toUInt64()));
    layer->setAnchorPoint({ });
    m_rootLayers.append(RootLayerInfo {
        WTF::move(layer),
        nullptr,
        nullptr,
        frameID
    });
}

void DrawingAreaWC::attachViewOverlayGraphicsLayer(WebCore::FrameIdentifier frameID, GraphicsLayer* layer)
{
    if (auto* layerInfo = rootLayerInfoWithFrameIdentifier(frameID)) {
        layerInfo->viewOverlayRootLayer = layer;
        updateRootLayers();
    }
}

void DrawingAreaWC::updatePreferences(const WebPreferencesStore& store)
{
    Settings& settings = m_webPage->corePage()->settings();
    settings.setAcceleratedCompositingForFixedPositionEnabled(settings.acceleratedCompositingEnabled());
    settings.setForceCompositingMode(store.getBoolValueForKey(WebPreferencesKey::siteIsolationEnabledKey()));
}

bool DrawingAreaWC::shouldUseTiledBackingForFrameView(const WebCore::LocalFrameView& frameView) const
{
    return frameView.frame().isRootFrame();
}

void DrawingAreaWC::setLayerTreeStateIsFrozen(bool isFrozen)
{
    if (FILE* file = diagnosticTraceFile("nav59")) {
        fprintf(file, "freeze frozen=%d was=%d\n", isFrozen ? 1 : 0, m_isRenderingSuspended ? 1 : 0);
        fclose(file);
    }
    if (m_isRenderingSuspended == isFrozen)
        return;
    m_isRenderingSuspended = isFrozen;
    if (!m_isRenderingSuspended && m_hasDeferredRenderingUpdate) {
        m_hasDeferredRenderingUpdate = false;
        triggerRenderingUpdate();
    }
}

void DrawingAreaWC::updateGeometryWC(uint64_t backingStoreStateID, IntSize viewSize, float deviceScaleFactor, float intrinsicDeviceScaleFactor)
{
    if (FILE* file = diagnosticTraceFile("nav59")) {
        fprintf(file, "geom %dx%d stateID=%llu\n", viewSize.width(), viewSize.height(), static_cast<unsigned long long>(backingStoreStateID));
        fclose(file);
    }
    m_backingStoreStateID = backingStoreStateID;
    m_webPage->setDeviceScaleFactor(deviceScaleFactor);
    m_webPage->setIntrinsicDeviceScaleFactor(intrinsicDeviceScaleFactor);
    m_webPage->setSize(viewSize);
}

void DrawingAreaWC::setNeedsDisplay()
{
    static unsigned s_sndCalls = 0;
    ++s_sndCalls;
    if (s_sndCalls <= 40 || !(s_sndCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "sndFull n=%u\n", s_sndCalls);
            fclose(file);
        }
    }
    m_dirtyRegion = m_webPage->bounds();
    m_scrollRect = { };
    m_scrollOffset = { };
    triggerRenderingUpdate();
}

void DrawingAreaWC::setNeedsDisplayInRect(const IntRect& rect)
{
    static unsigned s_sndrCalls = 0;
    ++s_sndrCalls;
    bool acMode = isCompositingMode();
    if (s_sndrCalls <= 40 || !(s_sndrCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "sndr n=%u ac=%d rect=%d,%d %dx%d\n", s_sndrCalls, acMode ? 1 : 0, rect.x(), rect.y(), rect.width(), rect.height());
            fclose(file);
        }
    }
    if (acMode)
        return;
    IntRect dirtyRect = rect;
    dirtyRect.intersect(m_webPage->bounds());
    m_dirtyRegion.unite(dirtyRect);
    triggerRenderingUpdate();
}

void DrawingAreaWC::scroll(const IntRect& scrollRect, const IntSize& scrollDelta)
{
    static unsigned s_scrollCalls = 0;
    ++s_scrollCalls;
    if (s_scrollCalls <= 40 || !(s_scrollCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "scroll n=%u ac=%d\n", s_scrollCalls, isCompositingMode() ? 1 : 0);
            fclose(file);
        }
    }
    if (isCompositingMode())
        return;

    if (scrollRect != m_scrollRect) {
        // Just repaint the entire current scroll rect, we'll scroll the new rect instead.
        setNeedsDisplayInRect(m_scrollRect);
        m_scrollRect = { };
        m_scrollOffset = { };
    }
    // Get the part of the dirty region that is in the scroll rect.
    Region dirtyRegionInScrollRect = intersect(scrollRect, m_dirtyRegion);
    if (!dirtyRegionInScrollRect.isEmpty()) {
        // There are parts of the dirty region that are inside the scroll rect.
        // We need to subtract them from the region, move them and re-add them.
        m_dirtyRegion.subtract(scrollRect);
        // Move the dirty parts.
        Region movedDirtyRegionInScrollRect = intersect(translate(dirtyRegionInScrollRect, scrollDelta), scrollRect);
        // And add them back.
        m_dirtyRegion.unite(movedDirtyRegionInScrollRect);
    }
    // Compute the scroll repaint region.
    Region scrollRepaintRegion = subtract(scrollRect, translate(scrollRect, scrollDelta));
    m_dirtyRegion.unite(scrollRepaintRegion);
    m_scrollRect = scrollRect;
    m_scrollOffset += scrollDelta;
    triggerRenderingUpdate();
}

void DrawingAreaWC::updateRenderingWithForcedRepaintAsync(WebPage&, CompletionHandler<void()>&& completionHandler)
{
    m_forceRepaintCompletionHandler = WTF::move(completionHandler);
    m_isForceRepaintCompletionHandlerDeferred = m_waitDidUpdate;
    setNeedsDisplay();
}

void DrawingAreaWC::triggerRenderingUpdate()
{
    // the web process defers every rendering update while it waits for the gpu process to say it displayed
    // the last one. a stall where the page is alive but nothing paints is exactly this flag never clearing.
    static unsigned s_triggerCalls = 0;
    ++s_triggerCalls;
    if (s_triggerCalls <= 40 || !(s_triggerCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("scene-repaints")) {
            fprintf(file, "trigger %u suspended=%d waitDidUpdate=%d deferred=%d\n", s_triggerCalls,
                m_isRenderingSuspended ? 1 : 0, m_waitDidUpdate ? 1 : 0, m_hasDeferredRenderingUpdate ? 1 : 0);
            fclose(file);
        }
    }
    if (m_isRenderingSuspended || m_waitDidUpdate) {
        m_hasDeferredRenderingUpdate = true;
        return;
    }
    if (m_updateRenderingTimer.isActive())
        return;
    m_updateRenderingTimer.startOneShot(0_s);
}

bool DrawingAreaWC::isCompositingMode()
{
    auto& mainWebFrame = m_webPage->mainWebFrame();
    if (!mainWebFrame.isRootFrame())
        return true;
    return rootLayerInfoWithFrameIdentifier(mainWebFrame.frameID())->contentLayer;
}

void DrawingAreaWC::updateRendering()
{
    static unsigned s_updCalls = 0;
    ++s_updCalls;
    if (s_updCalls <= 40 || !(s_updCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "upd n=%u ac=%d wait=%d susp=%d dirty=%d\n", s_updCalls, isCompositingMode() ? 1 : 0,
                m_waitDidUpdate ? 1 : 0, m_isRenderingSuspended ? 1 : 0, m_dirtyRegion.isEmpty() ? 0 : 1);
            fclose(file);
        }
    }
    if (m_isRenderingSuspended) {
        m_hasDeferredRenderingUpdate = true;
        return;
    }

    // This function is not reentrant, e.g. a rAF callback may force repaint.
    if (m_inUpdateRendering)
        return;
    SetForScope change(m_inUpdateRendering, true);

    ASSERT(!m_waitDidUpdate);
    m_waitDidUpdate = true;

    Ref webPage = m_webPage.get();
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "upd webcore begin n=%u\n", s_updCalls); fclose(file); }
    webPage->updateRendering();
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "upd webcore end n=%u\n", s_updCalls); fclose(file); }
    webPage->flushPendingEditorStateUpdate();

    OptionSet<FinalizeRenderingUpdateFlags> flags;
    webPage->finalizeRenderingUpdate(flags);
    webPage->didUpdateRendering();

    willStartRenderingUpdateDisplay();

    if (isCompositingMode())
        sendUpdateAC();
    else
        sendUpdateNonAC();
}

void DrawingAreaWC::sendUpdateAC()
{
    static unsigned s_acCalls = 0;
    ++s_acCalls;
    if (s_acCalls <= 40 || !(s_acCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "acSend n=%u proxy=%d roots=%zu\n", s_acCalls, m_remoteWCLayerTreeHostProxy ? 1 : 0, m_rootLayers.size());
            fclose(file);
        }
    }
    bool didProcessMainFrame = false;
    Borrow rootLayers = m_rootLayers;
    for (size_t i = 0; i < rootLayers->size(); i++) {
        auto& rootLayer = rootLayers.get()[i];
        auto frame = WebProcess::singleton().webFrame(rootLayer.frameID);
        ASSERT(frame);
        m_updateInfo.remoteContextHostedIdentifier = frame->layerHostingContextIdentifier();
        m_updateInfo.rootLayer = rootLayer.layer->primaryLayerID();

        bool isLastFrame = (i + 1) == rootLayers->size();
        bool isMainFrame = frame->isMainFrame();
        didProcessMainFrame = didProcessMainFrame || isMainFrame;
        bool willCallDisplayDidRefresh = isMainFrame || (!didProcessMainFrame && isLastFrame);
        IntSize size;
        if (isMainFrame)
            size = m_webPage->size();
        else
            size = frame->size();
        FloatSize viewport { size };
        viewport.scale(m_webPage->intrinsicDeviceScaleFactor());
        m_updateInfo.viewport = WebCore::expandedIntSize(viewport);
        updateRootLayerDeviceScaleFactor(rootLayer.layer);
        rootLayer.layer->flushCompositingStateForThisLayerOnly();

        // Because our view-relative overlay root layer is not attached to the FrameView's GraphicsLayer tree, we need to flush it manually.
        FloatRect visibleRect({ }, size);
        if (rootLayer.viewOverlayRootLayer)
            rootLayer.viewOverlayRootLayer->flushCompositingState(visibleRect);

        auto fence = m_webPage->ensureRemoteRenderingBackendProxy().flushImageBuffers();

        m_commitQueue->dispatch([this, weakThis = WeakPtr(*this), stateID = m_backingStoreStateID, updateInfo = std::exchange(m_updateInfo, { }), fence = WTF::move(fence), willCallDisplayDidRefresh]() mutable {
            fence();
            RunLoop::mainSingleton().dispatch([this, weakThis = WTF::move(weakThis), stateID, updateInfo = WTF::move(updateInfo), willCallDisplayDidRefresh]() mutable {
                if (!weakThis)
                    return;
                if (!m_remoteWCLayerTreeHostProxy) {
                    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "acDrop proxyNull refresh=%d\n", willCallDisplayDidRefresh ? 1 : 0); fclose(file); }
                    // the host was released when the page left accelerated compositing mode (issues.md
                    // row 59); this in-flight update is moot, but the refresh must still be answered or
                    // the web process's paint loop stalls.
                    if (willCallDisplayDidRefresh)
                        displayDidRefresh();
                    return;
                }
                m_remoteWCLayerTreeHostProxy->update(WTF::move(updateInfo), [this, weakThis = WTF::move(weakThis), stateID, willCallDisplayDidRefresh](std::optional<UpdateInfo> updateInfo) {
                    if (!weakThis)
                        return;
                    if (updateInfo && stateID == m_backingStoreStateID) {
                        ASSERT(willCallDisplayDidRefresh);
                        static unsigned s_updatesSent = 0;
                        if (++s_updatesSent <= 20 || !(s_updatesSent % 30)) {
                            if (FILE* file = diagnosticTraceFile("scene-ack")) {
                                fprintf(file, "web update sent=%u stateID=%llu\n", s_updatesSent,
                                    static_cast<unsigned long long>(m_backingStoreStateID));
                                fclose(file);
                            }
                        }
                        send(Messages::DrawingAreaProxy::Update(m_backingStoreStateID, WTF::move(*updateInfo)));
                        return;
                    }
                    if (willCallDisplayDidRefresh)
                        displayDidRefresh();
                });
            });
        });
    }
}

void DrawingAreaWC::updateRootLayerDeviceScaleFactor(WebCore::GraphicsLayer& layer)
{
    TransformationMatrix m;
    m.scale(m_webPage->intrinsicDeviceScaleFactor());
    layer.setTransform(m);
}

static bool shouldPaintBoundsRect(const IntRect& bounds, const Vector<IntRect, 1>& rects)
{
    constexpr size_t rectThreshold = 10;
    constexpr double wastedSpaceThreshold = 0.75;

    if (rects.size() <= 1 || rects.size() > rectThreshold)
        return true;
    // Attempt to guess whether or not we should use the region bounds rect or the individual rects.
    // We do this by computing the percentage of "wasted space" in the bounds. If that wasted space
    // is too large, then we will do individual rect painting instead.
    unsigned boundsArea = bounds.width() * bounds.height();
    unsigned rectsArea = 0;
    for (size_t i = 0; i < rects.size(); ++i)
        rectsArea += rects[i].width() * rects[i].height();

    double wastedSpace = 1 - (static_cast<double>(rectsArea) / boundsArea);
    return wastedSpace <= wastedSpaceThreshold;
}

void DrawingAreaWC::sendUpdateNonAC()
{
    static unsigned s_nonacCalls = 0;
    ++s_nonacCalls;
    if (s_nonacCalls <= 40 || !(s_nonacCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "nonac n=%u dirty=%d\n", s_nonacCalls, m_dirtyRegion.isEmpty() ? 0 : 1);
            fclose(file);
        }
    }
    if (m_dirtyRegion.isEmpty()) {
        if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac EMPTY n=%u\n", s_nonacCalls); fclose(file); }
        displayDidRefresh();
        return;
    }
    IntRect bounds = m_dirtyRegion.bounds();
    Ref webPage = m_webPage.get();
    ASSERT(webPage->bounds().contains(bounds));
    IntSize bitmapSize = bounds.size();
    float deviceScaleFactor = webPage->corePage()->deviceScaleFactor();
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac pre-image n=%u %dx%d dsf=%f\n", s_nonacCalls, bitmapSize.width(), bitmapSize.height(), deviceScaleFactor); fclose(file); }
    auto image = createImageBuffer(bitmapSize, deviceScaleFactor);
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-image n=%u image=%d\n", s_nonacCalls, image ? 1 : 0); fclose(file); }
    auto rects = m_dirtyRegion.rects();
    if (shouldPaintBoundsRect(bounds, rects)) {
        rects.clear();
        rects.append(bounds);
    }
    m_dirtyRegion = { };

    UpdateInfo updateInfo;
    updateInfo.viewSize = webPage->size();
    updateInfo.deviceScaleFactor = deviceScaleFactor;
    updateInfo.updateRectBounds = bounds;
    updateInfo.updateRects = rects;
    updateInfo.scrollRect = m_scrollRect;
    updateInfo.scrollOffset = m_scrollOffset;
    m_scrollRect = { };
    m_scrollOffset = { };

    auto& graphicsContext = image->context();
    graphicsContext.translate(-bounds.x(), -bounds.y());
    for (const auto& rect : rects)
        webPage->drawRect(graphicsContext, rect);
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-draw n=%u\n", s_nonacCalls); fclose(file); }
    image->flushDrawingContextAsync();
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-flush n=%u\n", s_nonacCalls); fclose(file); }

    auto fence = m_webPage->ensureRemoteRenderingBackendProxy().flushImageBuffers();
    if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-backendflush n=%u\n", s_nonacCalls); fclose(file); }

    m_commitQueue->dispatch([this, weakThis = WeakPtr(*this), stateID = m_backingStoreStateID, updateInfo = WTF::move(updateInfo), image = WTF::move(image), fence = WTF::move(fence)]() mutable {
        if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac commitq enter n=%u\n", s_nonacCalls); fclose(file); }
        fence();
        if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-fence n=%u\n", s_nonacCalls); fclose(file); }
        RunLoop::mainSingleton().dispatch([this, weakThis = WTF::move(weakThis), stateID, updateInfo = WTF::move(updateInfo), image = WTF::move(image)]() mutable {
            if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac mainq enter n=%u\n", s_nonacCalls); fclose(file); }
            if (!weakThis)
                return;
            if (stateID != m_backingStoreStateID) {
                if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac DROP cap=%llu cur=%llu\n", static_cast<unsigned long long>(stateID), static_cast<unsigned long long>(m_backingStoreStateID)); fclose(file); }
                displayDidRefresh();
                return;
            }

            auto* sharing = image->toBackendSharing();
            if (is<ImageBufferBackendHandleSharing>(sharing)) {
                if (auto handle = downcast<ImageBufferBackendHandleSharing>(*sharing).createBackendHandle())
                    updateInfo.bitmapHandle = std::get<ShareableBitmap::Handle>(WTF::move(*handle));
            }
            if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac post-handle n=%u\n", s_nonacCalls); fclose(file); }

            if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "nonac SEND stateID=%llu\n", static_cast<unsigned long long>(stateID)); fclose(file); }
            send(Messages::DrawingAreaProxy::Update(stateID, WTF::move(updateInfo)));
        });
    });
}

void DrawingAreaWC::graphicsLayerAdded(GraphicsLayerWC& layer)
{
    m_liveGraphicsLayers.append(&layer);
    m_updateInfo.addedLayers.append(*layer.primaryLayerID());
}

void DrawingAreaWC::graphicsLayerRemoved(GraphicsLayerWC& layer)
{
    m_liveGraphicsLayers.remove(&layer);
    m_updateInfo.removedLayers.append(*layer.primaryLayerID());
}

void DrawingAreaWC::commitLayerUpdateInfo(WCLayerUpdateInfo&& info)
{
    m_updateInfo.changedLayers.append(WTF::move(info));
}

RefPtr<ImageBuffer> DrawingAreaWC::createImageBuffer(FloatSize size, float deviceScaleFactor)
{
    if (WebProcess::singleton().shouldUseRemoteRenderingFor(RenderingPurpose::DOM))
        return Ref { m_webPage.get() }->ensureRemoteRenderingBackendProxy().createImageBuffer(size, RenderingMode::Unaccelerated, RenderingPurpose::DOM, deviceScaleFactor, ColorSpace::SRGB(), { PixelFormat::BGRA8 });
    return ImageBuffer::create<ImageBufferShareableBitmapBackend>(size, deviceScaleFactor, ColorSpace::SRGB(), { PixelFormat::BGRA8 }, RenderingPurpose::DOM, { });
}

void DrawingAreaWC::displayDidRefresh(MonotonicTime)
{
    static unsigned s_didRefreshCalls = 0;
    ++s_didRefreshCalls;
    if (s_didRefreshCalls <= 40 || !(s_didRefreshCalls % 15)) {
        if (FILE* file = diagnosticTraceFile("nav59")) {
            fprintf(file, "didRefresh n=%u waitWas=%d deferred=%d\n", s_didRefreshCalls, m_waitDidUpdate ? 1 : 0, m_hasDeferredRenderingUpdate ? 1 : 0);
            fclose(file);
        }
    }
    m_waitDidUpdate = false;
    didCompleteRenderingUpdateDisplay();
    didCompleteRenderingFrame();
    if (m_forceRepaintCompletionHandler) {
        if (m_isForceRepaintCompletionHandlerDeferred)
            m_isForceRepaintCompletionHandlerDeferred = false;
        else
            m_forceRepaintCompletionHandler();
    }
    if (m_hasDeferredRenderingUpdate) {
        if (FILE* file = diagnosticTraceFile("nav59")) { fprintf(file, "didRefresh RETRIGGER n=%u\n", s_didRefreshCalls); fclose(file); }
        m_hasDeferredRenderingUpdate = false;
        triggerRenderingUpdate();
    }
}

DrawingAreaWC::RootLayerInfo* DrawingAreaWC::rootLayerInfoWithFrameIdentifier(WebCore::FrameIdentifier frameID)
{
    auto index = m_rootLayers.findIf([&] (const auto& layer) {
        return layer.frameID == frameID;
    });
    if (index == WTF::notFound) {
        ASSERT_NOT_REACHED();
        return nullptr;
    }
    return &m_rootLayers[index];
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
