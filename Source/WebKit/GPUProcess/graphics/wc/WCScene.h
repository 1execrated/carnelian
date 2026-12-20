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

#include "UpdateInfo.h"
#include <WebCore/GraphicsLayer.h>
#include <WebCore/ProcessIdentifier.h>
#include <WebCore/TextureMapperFPSCounter.h>
#include <atomic>
#include <wtf/Forward.h>
#include <memory>
#include <wtf/Threading.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>

namespace WebCore {
class TextureMapper;
class TextureMapperLayer;
class TextureMapperPlatformLayer;
class TextureMapperTiledBackingStore;
}

namespace WebKit {

#if USE(GSTREAMER)
class WCVideoLayer;
#endif

class WCSceneContext;
struct WCUpdateInfo;

class WCScene {
    WTF_MAKE_TZONE_ALLOCATED(WCScene);
public:
    // issues.md row 59: while suspended the scene presents nothing. set from the stream work queue;
    // read from any thread that asks for a repaint, hence atomic.
    void setSuspended(bool suspended) { m_suspended.store(suspended); }

    WCScene(WebCore::ProcessIdentifier, bool usesOffscreenRendering);
    ~WCScene();
    void initialize(WCSceneContext&);
    std::optional<UpdateInfo> update(WCUpdateInfo&&);

    // a gpu process side platform layer, video today, asks for a repaint without a web process layer
    // update, the scene caches the last frame state and paints again.
    void scheduleRepaint();

    // stage 3, one present tick, frame arrivals only set a flag and the tick presents the newest frame at the
    // display rate, so several frames that arrive inside one composition cost one paint.
    void startPresentTick();
    bool presentTickEnabled() const { return m_presentTickTest; }

private:
    struct Layer;
    using LayerMap = HashMap<WebCore::PlatformLayerIdentifier, std::unique_ptr<Layer>>;

    WebCore::ProcessIdentifier m_webProcessIdentifier;
    WCSceneContext* m_context { nullptr };
    std::unique_ptr<WebCore::TextureMapper> m_textureMapper;
    WebCore::TextureMapperFPSCounter m_fpsCounter;
    void repaintLastFrame();

    LayerMap m_layers;
    bool m_usesOffscreenRendering;
    // set on the caller's thread and cleared on the graphics queue, a plain bool lost requests
    std::atomic<bool> m_repaintScheduled { false };
    // a repaint request that arrives while a dispatch is still waiting in the queue is a frame somebody
    // asked for. dropping it cost half the presents at 60 fps, so it is remembered and answered with one
    // more repaint after the current one.
    std::atomic<bool> m_repaintWanted { false };
    // stage 3 present tick state, only used when WEBKIT_STAGE3_PRESENT_TICK is set
    bool m_presentTickTest { false };
    std::atomic<bool> m_presentTickRunning { false };
    std::atomic<bool> m_presentPending { false };
    std::atomic<bool> m_presentPaintInFlight { false };
    std::atomic<unsigned> m_paintCompletionCount { 0 };
    std::atomic<unsigned> m_presentTickStalls { 0 };
    void* m_presentTickEvent { nullptr };
    RefPtr<WTF::Thread> m_presentTickThread;
    bool m_hasFrameState { false };
    std::atomic<bool> m_suspended { false }; // issues.md row 59: see setSuspended
    WebCore::IntSize m_lastViewport;
    bool m_lastOffscreenFrame { false };
    Markable<WebCore::PlatformLayerIdentifier> m_rootLayerID;
#if USE(GSTREAMER)
    // stage 2 compositor half, only created when WEBKIT_STAGE2_TEXTURE_TEST is set
    std::unique_ptr<WCVideoLayer> m_videoLayer;
    std::unique_ptr<WebCore::TextureMapperLayer> m_videoOverlayLayer;
    bool m_stage2TextureTest { false };
    bool m_stage2OverlayTest { false };
    bool m_frameHistogramTest { false };
    bool m_gpuFinishTest { false };
#endif
};

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
