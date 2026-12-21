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

#include "WCScene.h"

#if USE(GRAPHICS_LAYER_WC)

#include "RemoteGraphicsContextGL.h"
#include "WCContentBuffer.h"
#include "WCContentBufferManager.h"
#include "WCRemoteFrameHostLayerManager.h"
#include "WCSceneContext.h"
#include "WCUpdateInfo.h"
#include <WebCore/BitmapTexturePool.h>
#include <WebCore/NativeImage.h>
#include <WebCore/ShareableBitmap.h>
#include <WebCore/TextureMapper.h>
#include <WebCore/TextureMapperGLHeaders.h>
#include <WebCore/TextureMapperLayer.h>
#include <WebCore/TextureMapperPlatformLayer.h>
#include <WebCore/TextureMapperSparseBackingStore.h>
#include <algorithm>
#include <cstdio>
#if PLATFORM(WIN)
#include <windows.h>
#endif
#include <cstdlib>
#include <wtf/MonotonicTime.h>
#include "RemoteWCLayerTreeHost.h"
#include <wtf/RunLoop.h>
#include <wtf/Vector.h>
#include <wtf/TZoneMallocInlines.h>

#if USE(GSTREAMER)
#include "WCVideoLayer.h"
#endif

namespace {

#if USE(GSTREAMER)
// stage 2 frame histogram, only active when WEBKIT_STAGE2_TEXTURE_TEST is set, writes the same shape
// as plan/spike/frame-histogram.patch so the numbers are comparable with the spike run.
struct FrameHistogram {
    WTF::Vector<double> samples;
    WTF::Vector<double> paintSamples;
    WTF::Vector<double> gpuSamples;
    WTF::Vector<double> swapSamples;

    int acceleratedLayers { 0 };

    void add(double milliseconds, double paintMilliseconds, double gpuMilliseconds, double swapMilliseconds, int acceleratedLayersValue)
    {
        acceleratedLayers = acceleratedLayersValue;
        samples.append(milliseconds);
        paintSamples.append(paintMilliseconds);
        gpuSamples.append(gpuMilliseconds);
        swapSamples.append(swapMilliseconds);
        if (samples.size() < 60)
            return;
        std::sort(samples.begin(), samples.end());
        std::sort(paintSamples.begin(), paintSamples.end());
        std::sort(gpuSamples.begin(), gpuSamples.end());
        std::sort(swapSamples.begin(), swapSamples.end());
        auto at = [&](WTF::Vector<double>& values, double percentile) {
            size_t index = std::min(values.size() - 1, static_cast<size_t>(percentile * values.size()));
            return values[index];
        };
        size_t overBudget = 0;
        for (double sample : samples) {
            if (sample > 10.0)
                overBudget++;
        }
        if (FILE* file = diagnosticTraceFile("frames")) {
            fprintf(file, "n=%zu total p50=%.2f p90=%.2f | paint p50=%.2f p99=%.2f | gpu p50=%.2f p99=%.2f | swap p50=%.2f p90=%.2f max=%.2f | accel=%d | over10ms=%zu\n",
                samples.size(), at(samples, 0.50), at(samples, 0.90),
                at(paintSamples, 0.50), at(paintSamples, 0.99),
                at(gpuSamples, 0.50), at(gpuSamples, 0.99),
                at(swapSamples, 0.50), at(swapSamples, 0.90), swapSamples.last(), acceleratedLayers, overBudget);
            fclose(file);
        }
        samples.clear();
        paintSamples.clear();
        gpuSamples.clear();
        swapSamples.clear();
    }
};

// every repaint with its paint and swap cost, unconditionally: the histogram behind a flag only reports
// after sixty samples, and a stall is exactly the case where sixty samples do not arrive.
static void sceneRepaintLog(const char* format, ...)
{
    static const auto start = MonotonicTime::now();
    va_list args;
    va_start(args, format);
    if (FILE* file = diagnosticTraceFile("scene-repaints")) {
        fprintf(file, "t=%.3f ", (MonotonicTime::now() - start).seconds());
        vfprintf(file, format, args);
        fclose(file);
    }
    va_end(args);
}

FrameHistogram& frameHistogram()
{
    static FrameHistogram histogram;
    return histogram;
}
#endif

// a video node that stops painting is one of two things: the page detached its contents layer, or the node is
// still in the map and no longer under the root the scene paints from. walking children is the only way to tell
// them apart, and the budget stops a malformed tree from turning a once a second line into a hang.
static bool reachableFromRoot(WebCore::TextureMapperLayer* node, const WebCore::TextureMapperLayer* target, unsigned& budget)
{
    if (!node || !budget)
        return false;
    if (node == target)
        return true;
    if (!--budget)
        return false;
    for (auto* child : node->children()) {
        if (reachableFromRoot(child, target, budget))
            return true;
    }
    return false;
}

} // anonymous namespace

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCScene);

struct WCScene::Layer final : public WCContentBuffer::Client {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(WCScene::Layer);
public:
    explicit Layer(WCScene& scene)
        : scene(scene) { }
    ~Layer()
    {
        if (contentBuffer && contentBuffer->client() == this)
            contentBuffer->setClient(nullptr);
        if (hostIdentifier)
            WCRemoteFrameHostLayerManager::singleton().releaseRemoteFrameHostLayer(*hostIdentifier);
    }

    // WCContentBuffer::Client
    void platformLayerWillBeDestroyed() override
    {
        contentBuffer = nullptr;
        debugContentsLayer = nullptr;
        texmapLayer.setContentsLayer(nullptr);
    }

    void platformLayerNeedsDisplay() override
    {
        scene.scheduleRepaint();
    }

    WCScene& scene;

    WebCore::TextureMapperLayer texmapLayer;
    std::unique_ptr<WebCore::TextureMapperSparseBackingStore> backingStore;
    std::unique_ptr<WebCore::TextureMapperLayer> backdropLayer;
    WCContentBuffer* contentBuffer { nullptr };
    // the pointer handed to texmapLayer.setContentsLayer, kept so a diagnostic can tell "the page detached the
    // picture" from "the node is still here but no longer under the root". TextureMapperLayer has no getter.
    WebCore::TextureMapperPlatformLayer* debugContentsLayer { nullptr };
    Markable<WebCore::LayerHostingContextIdentifier> hostIdentifier;
};

void WCScene::initialize(WCSceneContext& context)
{
    // The creation of the TextureMapper needs an active OpenGL context.
    m_context = &context;
    if (!m_context->makeContextCurrent())
        return;
    m_textureMapper = m_context->createTextureMapper();
}

WCScene::WCScene(WebCore::ProcessIdentifier webProcessIdentifier, bool usesOffscreenRendering)
    : m_webProcessIdentifier(webProcessIdentifier)
    , m_usesOffscreenRendering(usesOffscreenRendering)
{
    m_presentTickTest = getenv("WEBKIT_STAGE3_PRESENT_TICK");
#if USE(GSTREAMER)
    m_stage2TextureTest = getenv("WEBKIT_STAGE2_TEXTURE_TEST");
    m_stage2OverlayTest = getenv("WEBKIT_STAGE2_OVERLAY");
    m_frameHistogramTest = getenv("WEBKIT_FRAME_HISTOGRAM");
    m_gpuFinishTest = getenv("WEBKIT_FRAME_HISTOGRAM_GLFINISH");
#endif
}

WCScene::~WCScene()
{
    if (m_presentTickRunning.exchange(false)) {
        if (m_presentTickEvent)
            SetEvent(static_cast<HANDLE>(m_presentTickEvent));
    }
    if (m_presentTickThread) {
        m_presentTickThread->waitForCompletion();
        m_presentTickThread = nullptr;
    }
    if (m_presentTickEvent) {
        CloseHandle(static_cast<HANDLE>(m_presentTickEvent));
        m_presentTickEvent = nullptr;
    }
    if (!m_context->makeContextCurrent())
        return;
    m_textureMapper = nullptr;
}

void WCScene::startPresentTick()
{
#if PLATFORM(WIN)
    if (!m_presentTickRunning.exchange(true)) {
        m_presentTickEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_presentTickThread = Thread::create("WCScene present tick"_s, [this] {
            while (m_presentTickRunning.load()) {
                WaitForSingleObject(static_cast<HANDLE>(m_presentTickEvent), 10);
                if (!m_presentTickRunning.load())
                    break;
                if (!m_presentPending.exchange(false))
                    continue;
                if (m_presentPaintInFlight.exchange(true)) {
                    m_presentPending = true;
                    if (m_presentTickEvent)
                        SetEvent(static_cast<HANDLE>(m_presentTickEvent));
                    continue;
                }
                remoteGraphicsStreamWorkQueue().dispatch([this] {
                    repaintLastFrame();
                });
                // a paint that does not complete quickly means the desktop stopped consuming our presents.
                // park the tick instead of piling paints behind a blocked swap, and fall back to the per
                // frame damage path the pre tick build used. waking on the event matters, waiting out the
                // budget on the tick thread was the 105 ms present interval seen in tick-intervals.txt, so
                // completion is published by the parking path and teardown sets the event as well.
                if (WaitForSingleObject(static_cast<HANDLE>(m_presentTickEvent), 100) == WAIT_TIMEOUT && m_presentTickRunning.load()) {
                    if (++m_presentTickStalls >= 3) {
                        m_presentTickTest = false;
                        m_presentTickRunning = false;
                        if (FILE* file = diagnosticTraceFile("scene-repaints")) {
                            fprintf(file, "present tick parked after %u stalled paints\n", m_presentTickStalls.load());
                            fclose(file);
                        }
                        remoteGraphicsStreamWorkQueue().dispatch([this] {
                            repaintLastFrame();
                        });
                        break;
                    }
                } else
                    m_presentTickStalls = 0;
            }
        }, ThreadType::Graphics, Thread::QOS::UserInteractive);
    }
#endif
}

// a repaint that never runs because a previous one was still flagged looks, from the outside, exactly like a
// repaint nobody asked for. counting arrivals, drops and runs tells those apart.
// every update runs on the same streaming work queue that presents frames, so how long one takes is a frame
// the scene cannot present. measured next to the present line because the two numbers are only meaningful
// together.
static unsigned s_updateCount = 0;
static double s_updateLastMs = 0;
static double s_updateMaxMs = 0;
static double s_updateTotalMs = 0;
// the two halves that could be the 40 ms: entering the gl context, and everything the update then touches.
static double s_updateContextTotalMs = 0;
static double s_updateContextMaxMs = 0;
static double s_updateRestTotalMs = 0;
static double s_updateRestMaxMs = 0;
// and the rest split again, because a body that does a millisecond of work cannot take forty on its own.
static double s_updateReleaseTotalMs = 0;
static double s_updateReleaseMaxMs = 0;
static double s_updateLayersTotalMs = 0;
static double s_updateLayersMaxMs = 0;
static double s_updatePaintTotalMs = 0;
static double s_updatePaintMaxMs = 0;
static double s_updateSwapTotalMs = 0;
static double s_updateSwapMaxMs = 0;
static double s_updateTailTotalMs = 0;
static double s_updateTailMaxMs = 0;
// stage marks for the update in flight, read and cleared by the timer above.
static double s_lastReleaseMs = 0;
static double s_lastLayersMs = 0;
static double s_lastPaintMs = 0;
static double s_lastSwapMs = 0;

static unsigned s_repaintRequests = 0;
// how long a dispatch waits before it runs: the difference between the rate repaints are asked for and the
// rate they happen is either this or the work itself, and the work is measured at under a millisecond.
static unsigned s_dispatchCount = 0;
static double s_dispatchTotalMs = 0;
static double s_dispatchMaxMs = 0;
static MonotonicTime s_dispatchStarted;
static unsigned s_repaintDropped = 0;
static unsigned s_repaintsRan = 0;
static unsigned s_repaintThrottled = 0;

void WCScene::scheduleRepaint()
{
    // the scene can be asked to repaint a hundred times and paint none of them, and the guard that drops them is
    // the whole answer: no frame state, the tick parked, or the queue. count the asks and print the state.
    static unsigned s_scheduleCalls = 0;
    ++s_scheduleCalls;
    if (s_scheduleCalls <= 10 || !(s_scheduleCalls % 60)) {
        if (FILE* file = diagnosticTraceFile("scene-repaints")) {
            fprintf(file, "schedule n=%u hasFrameState=%d tickTest=%d tickRunning=%d pending=%d\n",
                s_scheduleCalls, m_hasFrameState ? 1 : 0, m_presentTickTest ? 1 : 0,
                m_presentTickRunning.load() ? 1 : 0, m_presentPending.load() ? 1 : 0);
            fclose(file);
        }
    }
    // issues.md row 59: a suspended scene presents nothing. the page left accelerated compositing
    // mode, so gdi paints the view instead; a present here would blt the stale accelerated frame
    // over it.
    if (m_suspended.load())
        return;
    if (!m_hasFrameState)
        return;
    if (m_presentTickTest) {
        if (!m_presentTickRunning.load())
            startPresentTick();
        m_presentPending = true;
        if (m_presentTickEvent)
            SetEvent(static_cast<HANDLE>(m_presentTickEvent));
        return;
    }
    ++s_repaintRequests;
    m_repaintWanted = true;
    if (m_repaintScheduled.exchange(true)) {
        ++s_repaintDropped;
        return;
    }
    // the scene and its gl context live on the streaming work queue, not the main thread, a repaint
    // from any other thread fails eglMakeCurrent with EGL_BAD_ACCESS.
    s_dispatchStarted = MonotonicTime::now();
    // one layer that never stops being dirty asks for repaints as fast as the queue can answer them, and
    // measured on a wedged video layer that is 1996825 requests and 1005000 presents in five minutes, 10152
    // a second on a 100 hz panel. that starves the gpu until d3d calls on the video thread block, so no
    // presenter is allowed to run faster than 4 ms apart: 250 a second, still far above the panel.
    static MonotonicTime s_lastRepaintStarted;
    static const Seconds minRepaintInterval { 4_ms };
    auto now = MonotonicTime::now();
    auto delay = Seconds(0);
    if (!s_lastRepaintStarted.isNaN() && now - s_lastRepaintStarted < minRepaintInterval)
        delay = minRepaintInterval - (now - s_lastRepaintStarted);
    s_lastRepaintStarted = now + delay;
    auto repaintBlock = [this, delay] {
        if (delay > 0_s) {
            // the queue has no delayed dispatch, and the storm this guards against is exactly the case where
            // nothing else on the queue matters, so the wait happens here and costs at most 4 ms.
            ++s_repaintThrottled;
            WTF::sleep(delay);
        }
        if (s_dispatchStarted) {
            auto waited = (MonotonicTime::now() - s_dispatchStarted).milliseconds();
            ++s_dispatchCount;
            s_dispatchTotalMs += waited;
            s_dispatchMaxMs = std::max(s_dispatchMaxMs, waited);
            s_dispatchStarted = MonotonicTime();
        }
        m_repaintWanted = false;
        repaintLastFrame();
        m_repaintScheduled.store(false);
        // anything that arrived while this dispatch waited in the queue is answered with one more repaint,
        // which is the newest frame rather than a lost one.
        if (m_repaintWanted.exchange(false))
            scheduleRepaint();
    };
    remoteGraphicsStreamWorkQueue().dispatch(WTF::move(repaintBlock));
}

#if PLATFORM(WIN)
static void primaryDisplayInfo(WebCore::IntSize& size, double& hz)
{
    DEVMODEW mode { };
    mode.dmSize = sizeof(mode);
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode)) {
        size = { static_cast<int>(mode.dmPelsWidth), static_cast<int>(mode.dmPelsHeight) };
        hz = mode.dmDisplayFrequency ? static_cast<double>(mode.dmDisplayFrequency) : 0;
    }
}
#endif

void WCScene::repaintLastFrame()
{
    // issues.md row 59: a repaint block dispatched before the suspend landed still runs on this
    // queue after it; drop it here too so nothing presents while the page is non-accelerated.
    if (m_suspended.load())
        return;
    m_presentPaintInFlight = false;
    ++s_repaintsRan;
    static const bool presentLogEnabled = getenv("WEBKIT_PRESENT_LOG");
    static unsigned s_repaintCount = 0;
    ++s_repaintCount;
    if (!m_hasFrameState || m_lastOffscreenFrame)
        return;
    auto frameStart = MonotonicTime::now();
    if (m_presentTickTest && m_frameHistogramTest) {
        static MonotonicTime s_lastPresent;
        static Vector<double> s_intervals;
        if (!s_lastPresent.isNaN()) {
            s_intervals.append((frameStart - s_lastPresent).milliseconds());
            if (s_intervals.size() >= 100) {
                std::sort(s_intervals.begin(), s_intervals.end());
                auto at = [](double p) { return s_intervals[std::min(s_intervals.size() - 1, static_cast<size_t>(p * s_intervals.size()))]; };
                unsigned over16 = 0;
                for (auto interval : s_intervals) {
                    if (interval > 15.0)
                        over16++;
                }
                if (FILE* file = diagnosticTraceFile("tick-intervals")) {
                    fprintf(file, "tick presents intervals p50=%.2f p90=%.2f min=%.2f max=%.2f over16=%u\n", at(0.50), at(0.90), s_intervals.first(), s_intervals.last(), over16);
                    fclose(file);
                }
                s_intervals.clear();
            }
        }
        s_lastPresent = frameStart;
    }
    // a paint that returns without painting is the whole stall: nothing consumes, the writer is refused, no
    // frame is announced and nothing asks again. the two early returns here are silent, so they get counted.
    static unsigned s_repaintCalls = 0;
    ++s_repaintCalls;
    if (!(s_repaintCalls % 30))
        sceneRepaintLog("repaint call %u hasFrameState=%d offscreen=%d\n", s_repaintCalls, m_hasFrameState ? 1 : 0, m_lastOffscreenFrame ? 1 : 0);
    if (!m_context->makeContextCurrent()) {
        if (!(s_repaintCalls % 30))
            sceneRepaintLog("makeContextCurrent failed on repaint call %u\n", s_repaintCalls);
        return;
    }
    glViewport(0, 0, m_lastViewport.width(), m_lastViewport.height());
    auto paintStart = MonotonicTime::now();
    m_textureMapper->beginPainting(WebCore::TextureMapper::FlipY::No, nullptr);
    if (!m_rootLayerID)
        return;
    auto root = m_layers.get(*m_rootLayerID);
    if (root)
        root->texmapLayer.paint(*m_textureMapper);
    m_textureMapper->endPainting();
    auto paintTime = (MonotonicTime::now() - paintStart).milliseconds();
    auto swapStart = MonotonicTime::now();
    m_context->swapBuffers();
    auto swapTime = (MonotonicTime::now() - swapStart).milliseconds();
    unsigned repaintCount = ++m_paintCompletionCount;
    if (!(repaintCount % 30))
        sceneRepaintLog("repaint %u paint=%.2f swap=%.2f ms\n", repaintCount, paintTime, swapTime);
    // a stall is exactly the case the every-30 sampling misses, so any repaint whose paint or swap exceeds
    // 20 ms - or whose frame-to-frame gap (the dispatch wait plus this repaint) exceeds 40 ms, above this
    // box's normal ~31 ms present pacing - is logged unconditionally with its timestamp: this is the line
    // that catches the up-switch present stalls (measured: swapBuffers itself blocks 47-55 ms there).
    {
        static MonotonicTime s_lastFrameStart;
        const double gapMs = s_lastFrameStart ? (frameStart - s_lastFrameStart).milliseconds() : 0.0;
        s_lastFrameStart = frameStart;
        if (paintTime > 20 || swapTime > 20 || gapMs > 40)
            sceneRepaintLog("SLOW repaint %u paint=%.2f swap=%.2f gap=%.2f ms calls=%u\n",
                repaintCount, paintTime, swapTime, gapMs, s_repaintCalls);
    }
    if (m_presentTickEvent)
        SetEvent(static_cast<HANDLE>(m_presentTickEvent));
    if (m_frameHistogramTest || presentLogEnabled) {
        static Vector<double> samples, paints, swaps;
        static MonotonicTime s_lastPresentReport;
        static unsigned s_lastPresentCount;
        samples.append((MonotonicTime::now() - frameStart).milliseconds());
        paints.append(paintTime);
        swaps.append(swapTime);
        if (samples.size() >= 60) {
            std::sort(samples.begin(), samples.end());
            std::sort(paints.begin(), paints.end());
            std::sort(swaps.begin(), swaps.end());
            auto at = [](Vector<double>& values, double p) {
                return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
            };
            auto nowForReport = MonotonicTime::now();
            double presentsPerSecond = 0;
            if (s_lastPresentReport) {
                auto seconds = (nowForReport - s_lastPresentReport).seconds();
                if (seconds > 0)
                    presentsPerSecond = (repaintCount - s_lastPresentCount) / seconds;
            }
            s_lastPresentReport = nowForReport;
            s_lastPresentCount = repaintCount;
            // the panel and its refresh rate come from the desktop because the scene has no window handle, and
            // the label comes from the harness that placed the window: a presented rate without the panel that
            // produced it is the number that made three weeks of gates wrong.
            WebCore::IntSize panelSize;
            double panelHz = 0;
            primaryDisplayInfo(panelSize, panelHz);
            static const char* panelLabel = getenv("WEBKIT_PRESENT_PANEL");
            if (FILE* file = diagnosticTraceFile("scene-repaints")) {
                fprintf(file, "present n=%u rate=%.1f/s interval=%d panel=%s(box) %dx%d @%.0f hz | req=%u dropped=%u ran=%u | updates=%u %.1f/%.1f/%.1f ms total/max/last | dispatch=%u %.1f/%.1f ms avg/max | ctx=%.1f/%.1f rest=%.1f/%.1f ms avg/max | split rel=%.1f lyr=%.1f pnt=%.1f swp=%.1f tail=%.1f ms avg | splitmax rel=%.1f lyr=%.1f pnt=%.1f swp=%.1f tail=%.1f ms | total p50=%.2f p90=%.2f | paint p50=%.2f | swap p50=%.2f p90=%.2f max=%.2f\n",
                    static_cast<unsigned>(s_repaintCount), presentsPerSecond, m_context->swapInterval(),
                    panelLabel ? panelLabel : "primary", panelSize.width(), panelSize.height(), panelHz,
                    s_repaintRequests, s_repaintDropped, s_repaintsRan,
                    s_updateCount, s_updateTotalMs, s_updateMaxMs, s_updateLastMs,
                    s_dispatchCount, s_dispatchCount ? s_dispatchTotalMs / s_dispatchCount : 0.0, s_dispatchMaxMs,
                    s_updateCount ? s_updateContextTotalMs / s_updateCount : 0.0, s_updateContextMaxMs,
                    s_updateCount ? s_updateRestTotalMs / s_updateCount : 0.0, s_updateRestMaxMs,
                    s_updateCount ? s_updateReleaseTotalMs / s_updateCount : 0.0,
                    s_updateCount ? s_updateLayersTotalMs / s_updateCount : 0.0,
                    s_updateCount ? s_updatePaintTotalMs / s_updateCount : 0.0,
                    s_updateCount ? s_updateSwapTotalMs / s_updateCount : 0.0,
                    s_updateCount ? s_updateTailTotalMs / s_updateCount : 0.0,
                    s_updateReleaseMaxMs, s_updateLayersMaxMs, s_updatePaintMaxMs, s_updateSwapMaxMs, s_updateTailMaxMs,
                    at(samples, 0.50), at(samples, 0.90),
                    at(paints, 0.50), at(swaps, 0.50), at(swaps, 0.90), swaps.last());
                fclose(file);
            }
            samples.clear();
            paints.clear();
            swaps.clear();
        }
    }
}

std::optional<UpdateInfo> WCScene::update(WCUpdateInfo&& update)
{
    auto updateStarted = MonotonicTime::now();
    static double s_lastContextMs = 0;
    struct UpdateTimer {
        MonotonicTime started;
        ~UpdateTimer()
        {
            auto elapsed = (MonotonicTime::now() - started).milliseconds();
            auto rest = elapsed - s_lastContextMs;
            // the rest is not one thing: an update releases dead textures, walks the layer changes and their
            // animations, paints, then swaps, and 40 ms in a body that does a millisecond of work means one
            // of the stages is waiting. every stage is timed here so the wait has a name.
            auto release = s_lastReleaseMs;
            auto layers = s_lastLayersMs;
            auto paint = s_lastPaintMs;
            auto swap = s_lastSwapMs;
            auto tail = rest - release - layers - paint - swap;
            ++s_updateCount;
            s_updateLastMs = elapsed;
            s_updateTotalMs += elapsed;
            s_updateMaxMs = std::max(s_updateMaxMs, elapsed);
            s_updateContextTotalMs += s_lastContextMs;
            s_updateContextMaxMs = std::max(s_updateContextMaxMs, s_lastContextMs);
            s_updateRestTotalMs += rest;
            s_updateRestMaxMs = std::max(s_updateRestMaxMs, rest);
            s_updateReleaseTotalMs += release;
            s_updateReleaseMaxMs = std::max(s_updateReleaseMaxMs, release);
            s_updateLayersTotalMs += layers;
            s_updateLayersMaxMs = std::max(s_updateLayersMaxMs, layers);
            s_updatePaintTotalMs += paint;
            s_updatePaintMaxMs = std::max(s_updatePaintMaxMs, paint);
            s_updateSwapTotalMs += swap;
            s_updateSwapMaxMs = std::max(s_updateSwapMaxMs, swap);
            s_updateTailTotalMs += tail;
            s_updateTailMaxMs = std::max(s_updateTailMaxMs, tail);
            s_lastReleaseMs = s_lastLayersMs = s_lastPaintMs = s_lastSwapMs = 0;
        }
    } updateTimer { updateStarted };
    auto contextStarted = MonotonicTime::now();
    auto contextOk = m_context->makeContextCurrent();
    s_lastContextMs = (MonotonicTime::now() - contextStarted).milliseconds();
    if (!contextOk)
        return std::nullopt;
#if USE(GSTREAMER)
    auto frameStart = MonotonicTime::now();
#endif
    // releasing unused textures on the queue that presents frames is the suspect for the 36 ms an update costs:
    // WEBKIT_NO_TEXTURE_RELEASE skips it so the cost can be attributed instead of assumed.
    static const bool skipTextureRelease = getenv("WEBKIT_NO_TEXTURE_RELEASE");
    auto releaseStarted = MonotonicTime::now();
    if (!skipTextureRelease)
        m_textureMapper->releaseUnusedTexturesNow();
    s_lastReleaseMs = (MonotonicTime::now() - releaseStarted).milliseconds();

    for (auto id : update.addedLayers) {
        auto layer = makeUnique<Layer>(*this);
        m_layers.add(id, WTF::move(layer));
    }

    for (auto& layerUpdate : update.changedLayers) {
        auto layer = m_layers.get(layerUpdate.id);
        if (!layer) {
            // issues.md row 59: a host recreated after an accelerated-compositing exit can receive
            // deltas against a layer-id space it does not have; skip unknown ids instead of crashing.
            continue;
        }
        if (layerUpdate.changes & WCLayerChange::Children) {
            Vector<WebCore::TextureMapperLayer*> children;
            for (auto id : layerUpdate.children) {
                if (auto* child = m_layers.get(id))
                    children.append(&child->texmapLayer);
            }
            layer->texmapLayer.setChildren(WTF::move(children));
        }
        if (layerUpdate.changes & WCLayerChange::MaskLayer) {
            WebCore::TextureMapperLayer* maskLayer = nullptr;
            if (layerUpdate.maskLayer) {
                if (auto* mask = m_layers.get(*layerUpdate.maskLayer))
                    maskLayer = &mask->texmapLayer;
            }
            layer->texmapLayer.setMaskLayer(maskLayer);
        }
        if (layerUpdate.changes & WCLayerChange::ReplicaLayer) {
            WebCore::TextureMapperLayer* replicaLayer = nullptr;
            if (layerUpdate.replicaLayer) {
                if (auto* replica = m_layers.get(*layerUpdate.replicaLayer))
                    replicaLayer = &replica->texmapLayer;
            }
            layer->texmapLayer.setReplicaLayer(replicaLayer);
        }
        if (layerUpdate.changes & WCLayerChange::Position)
            layer->texmapLayer.setPosition(layerUpdate.position);
        if (layerUpdate.changes & WCLayerChange::AnchorPoint)
            layer->texmapLayer.setAnchorPoint(layerUpdate.anchorPoint);
        if (layerUpdate.changes & WCLayerChange::Size) {
            layer->texmapLayer.setSize(layerUpdate.size);
            // a video node paints nothing at size zero, and a page that re-parents the video buffer to a node whose
            // size never arrives leaves a frozen picture with every counter healthy. whether the size arrives at all
            // is the difference between a page bug and our own lost update, so the arrival is logged for exactly the
            // layers that carry a buffer.
            if (layer->contentBuffer)
                sceneRepaintLog("video size %dx%d layer=%p id=%llu\n", layerUpdate.size.width(), layerUpdate.size.height(),
                    static_cast<void*>(layer), layerUpdate.id.object().toUInt64());
        }
        if (layerUpdate.changes & WCLayerChange::BoundsOrigin)
            layer->texmapLayer.setBoundsOrigin(layerUpdate.boundsOrigin);
        if (layerUpdate.changes & WCLayerChange::Preserves3D)
            layer->texmapLayer.setPreserves3D(layerUpdate.preserves3D);
        if (layerUpdate.changes & WCLayerChange::ContentsRect)
            layer->texmapLayer.setContentsRect(layerUpdate.contentsRect);
        if (layerUpdate.changes & WCLayerChange::ContentsClippingRect)
            layer->texmapLayer.setContentsClippingRect(layerUpdate.contentsClippingRect);
        if (layerUpdate.changes & WCLayerChange::ContentsRectClipsDescendants)
            layer->texmapLayer.setContentsRectClipsDescendants(layerUpdate.contentsRectClipsDescendants);
        if (layerUpdate.changes & WCLayerChange::ContentsVisible)
            layer->texmapLayer.setContentsVisible(layerUpdate.contentsVisible);
        if (layerUpdate.changes & WCLayerChange::BackfaceVisibility)
            layer->texmapLayer.setBackfaceVisibility(layerUpdate.backfaceVisibility);
        if (layerUpdate.changes & WCLayerChange::MasksToBounds)
            layer->texmapLayer.setMasksToBounds(layerUpdate.masksToBounds);
        if (layerUpdate.changes & WCLayerChange::Background) {
            if (layerUpdate.background.hasBackingStore) {
                if (!layer->backingStore) {
                    layer->backingStore = makeUnique<WebCore::TextureMapperSparseBackingStore>();
                    auto& backingStore = *layer->backingStore;
                    layer->texmapLayer.setBackgroundColor({ });
                    layer->texmapLayer.setBackingStore(&backingStore);
                }
                auto& backingStore = *layer->backingStore;
                backingStore.setSize(layerUpdate.background.backingStoreSize);
                for (auto& tileUpdate : layerUpdate.background.tileUpdates) {
                    if (tileUpdate.willRemove)
                        backingStore.removeTile(tileUpdate.index);
                    else {
                        auto bitmap = tileUpdate.backingStore.bitmap();
                        if (bitmap) {
                            if (RefPtr image = WebCore::NativeImage::create(bitmap->createPlatformImage(WebCore::BackingStoreCopy::DontCopyBackingStore)))
                                backingStore.updateContents(tileUpdate.index, *image, tileUpdate.dirtyRect);
                        }
                    }
                }
            } else {
                layer->texmapLayer.setBackgroundColor(layerUpdate.background.color);
                layer->texmapLayer.setBackingStore(nullptr);
                layer->backingStore = nullptr;
            }
        }
        if (layerUpdate.changes & WCLayerChange::SolidColor)
            layer->texmapLayer.setSolidColor(layerUpdate.solidColor);
        if (layerUpdate.changes & WCLayerChange::ShowDebugBorder)
            layer->texmapLayer.setShowDebugBorder(layerUpdate.showDebugBorder);
        if (layerUpdate.changes & WCLayerChange::DebugBorderColor)
            layer->texmapLayer.setDebugBorderColor(layerUpdate.debugBorderColor);
        if (layerUpdate.changes & WCLayerChange::DebugBorderWidth)
            layer->texmapLayer.setDebugBorderWidth(layerUpdate.debugBorderWidth);
        if (layerUpdate.changes & WCLayerChange::ShowRepaintCounter)
            layer->texmapLayer.setShowRepaintCounter(layerUpdate.showRepaintCounter);
        if (layerUpdate.changes & WCLayerChange::RepaintCount)
            layer->texmapLayer.setRepaintCount(layerUpdate.repaintCount);
        if (layerUpdate.changes & WCLayerChange::Opacity)
            layer->texmapLayer.setOpacity(layerUpdate.opacity);
        if (layerUpdate.changes & WCLayerChange::Transform)
            layer->texmapLayer.setTransform(layerUpdate.transform);
        if (layerUpdate.changes & WCLayerChange::ChildrenTransform)
            layer->texmapLayer.setChildrenTransform(layerUpdate.childrenTransform);
        if (layerUpdate.changes & WCLayerChange::Filters)
            layer->texmapLayer.setFilters(layerUpdate.filters);
        if (layerUpdate.changes & WCLayerChange::BackdropFilters || layerUpdate.changes & WCLayerChange::BackdropFiltersRect) {
            if (!layer->backdropLayer) {
                layer->backdropLayer = makeUnique<WebCore::TextureMapperLayer>();
                layer->backdropLayer->setAnchorPoint({ });
                layer->backdropLayer->setContentsVisible(true);
                layer->backdropLayer->setMasksToBounds(true);
            }
        }
        if (layerUpdate.changes & WCLayerChange::BackdropFilters) {
            if (layerUpdate.backdropFilters.isEmpty())
                layer->texmapLayer.setBackdropLayer(nullptr);
            else {
                layer->backdropLayer->setFilters(layerUpdate.backdropFilters);
                layer->texmapLayer.setBackdropLayer(layer->backdropLayer.get());
            }
        }
        if (layerUpdate.changes & WCLayerChange::BackdropFiltersRect) {
            layer->backdropLayer->setSize(layerUpdate.backdropFiltersRect.rect().size());
            layer->backdropLayer->setPosition(layerUpdate.backdropFiltersRect.rect().location());
            layer->texmapLayer.setBackdropFiltersRect(layerUpdate.backdropFiltersRect);
        }
        if (layerUpdate.changes & WCLayerChange::PlatformLayer) {
            if (!layerUpdate.platformLayer.hasLayer) {
                if (layer->contentBuffer) {
                    if (FILE* file = diagnosticTraceFile("scene-repaints")) {
                        fprintf(file, "scene detach layer=%p\n", static_cast<void*>(layer));
                        fclose(file);
                    }
                    layer->contentBuffer->setClient(nullptr);
                    layer->contentBuffer = nullptr;
                }
                layer->debugContentsLayer = nullptr;
                layer->texmapLayer.setContentsLayer(nullptr);
            } else {
                WCContentBuffer* contentBuffer = nullptr;
                for (auto identifier : layerUpdate.platformLayer.identifiers)
                    contentBuffer = WCContentBufferManager::singleton().releaseContentBufferIdentifier(m_webProcessIdentifier, identifier);
                if (contentBuffer) {
                    if (FILE* file = diagnosticTraceFile("scene-repaints")) {
                        fprintf(file, "scene attach layer=%p id=%llu size=%dx%d\n", static_cast<void*>(layer),
                            contentBuffer->identifier().toUInt64(),
                            static_cast<int>(layer->texmapLayer.size().width()), static_cast<int>(layer->texmapLayer.size().height()));
                        fclose(file);
                    }
                    if (layer->contentBuffer)
                        layer->contentBuffer->setClient(nullptr);
                    contentBuffer->setClient(layer);
                    layer->contentBuffer = contentBuffer;
                    layer->debugContentsLayer = contentBuffer->platformLayer();
                    layer->texmapLayer.setContentsLayer(layer->debugContentsLayer);
                }
            }
        }
        if (layerUpdate.changes & WCLayerChange::RemoteFrame) {
            if (layerUpdate.hostIdentifier) {
                auto platformLayer = WCRemoteFrameHostLayerManager::singleton().acquireRemoteFrameHostLayer(*layerUpdate.hostIdentifier, m_webProcessIdentifier);
                layer->texmapLayer.setContentsLayer(platformLayer);
            } else {
                ASSERT(layer->hostIdentifier);
                WCRemoteFrameHostLayerManager::singleton().releaseRemoteFrameHostLayer(*layer->hostIdentifier);
            }
            layer->hostIdentifier = layerUpdate.hostIdentifier;
        }
    }

    for (auto id : update.removedLayers)
        m_layers.remove(id);

    auto* rootLayerEntry = m_layers.get(*update.rootLayer);
    if (!rootLayerEntry) {
        // issues.md row 59: unknown root layer id (recreated host receiving a stale delta); drop the
        // update instead of dereferencing null. the web process answers displayDidRefresh either way.
        return std::nullopt;
    }
    auto rootLayer = &rootLayerEntry->texmapLayer;
    rootLayer->applyAnimationsRecursively(MonotonicTime::now());
    s_lastLayersMs = (MonotonicTime::now() - updateStarted).milliseconds() - s_lastContextMs - s_lastReleaseMs;

    m_hasFrameState = true;
    m_lastViewport = update.viewport;
    m_lastOffscreenFrame = m_usesOffscreenRendering || static_cast<bool>(update.remoteContextHostedIdentifier);
    m_rootLayerID = update.rootLayer;

    // a4: the freeze is a video node that keeps being announced and never painted, and the two ways that happens
    // look identical from the layer's own log. this line separates them once a second: a node with contents=0 was
    // detached by the page, a node with reachable=0 is in the map but out of the tree, and both at once means the
    // page's commit dropped the picture without saying so.
    static MonotonicTime s_lastAttachmentLog;
    auto attachmentNow = MonotonicTime::now();
    if (s_lastAttachmentLog.isNaN() || attachmentNow - s_lastAttachmentLog >= 1_s) {
        s_lastAttachmentLog = attachmentNow;
        auto* rootTexmap = m_layers.contains(*m_rootLayerID) ? &m_layers.get(*m_rootLayerID)->texmapLayer : nullptr;
        for (auto& entry : m_layers) {
            auto& layer = entry.value;
            if (!layer->contentBuffer && !layer->debugContentsLayer)
                continue;
            unsigned budget = 20000;
            bool reachable = rootTexmap && reachableFromRoot(rootTexmap, &layer->texmapLayer, budget);
            sceneRepaintLog("video node layer=%p id=%llu reachable=%d size=%.0fx%.0f visible=%d draws=%d opacity=%.2f contents=%p\n",
                static_cast<void*>(layer.get()), entry.key.object().toUInt64(), reachable ? 1 : 0,
                layer->texmapLayer.size().width(), layer->texmapLayer.size().height(),
                layer->texmapLayer.contentsAreVisible() ? 1 : 0, layer->texmapLayer.drawsContent() ? 1 : 0,
                layer->texmapLayer.opacity(), static_cast<void*>(layer->debugContentsLayer));
        }
    }

#if USE(GSTREAMER)
    if (m_stage2OverlayTest) {
        if (!m_videoOverlayLayer) {
            m_videoOverlayLayer = makeUnique<WebCore::TextureMapperLayer>();
            m_videoOverlayLayer->setAnchorPoint({ });
            m_videoOverlayLayer->setContentsVisible(true);
            m_videoOverlayLayer->setMasksToBounds(true);
        }
        if (!m_videoLayer) {
            m_videoLayer = makeUnique<WCVideoLayer>();
            m_videoOverlayLayer->setContentsLayer(m_videoLayer.get());
        }
        m_videoOverlayLayer->setSize(update.viewport);
        m_videoOverlayLayer->setPosition({ });
    }
#endif

    WebCore::BitmapTexture* surface = nullptr;
    RefPtr<WebCore::BitmapTexture> texture;
    bool showFPS = true;
    bool readPixel = false;
    RefPtr<WebCore::ShareableBitmap> bitmap;

    if (update.remoteContextHostedIdentifier) {
        showFPS = false;
        texture = WebCore::BitmapTexturePool::singleton().acquireTexture(update.viewport, { WebCore::BitmapTexture::Flags::SupportsAlpha });
        surface = texture.get();
    } else if (m_usesOffscreenRendering) {
        readPixel = true;
        texture = WebCore::BitmapTexturePool::singleton().acquireTexture(update.viewport, { WebCore::BitmapTexture::Flags::SupportsAlpha });
        surface = texture.get();
    } else
        glViewport(0, 0, update.viewport.width(), update.viewport.height());

#if USE(GSTREAMER)
    double paintMilliseconds = 0;
    double gpuMilliseconds = 0;
    double swapMilliseconds = 0;
    auto paintStart = MonotonicTime::now();
#endif
    m_textureMapper->beginPainting(WebCore::TextureMapper::FlipY::No, surface);
    rootLayer->paint(*m_textureMapper);
#if USE(GSTREAMER)
    if (m_stage2OverlayTest && m_videoOverlayLayer)
        m_videoOverlayLayer->paint(*m_textureMapper);
#endif
    if (showFPS)
        m_fpsCounter.updateFPSAndDisplay(*m_textureMapper);
    if (readPixel) {
        bitmap = WebCore::ShareableBitmap::create({ update.viewport });
        glReadPixels(0, 0, update.viewport.width(), update.viewport.height(), GL_BGRA, GL_UNSIGNED_BYTE, bitmap->mutableSpan().data());
    }
    m_textureMapper->endPainting();
#if USE(GSTREAMER)
    paintMilliseconds = (MonotonicTime::now() - paintStart).milliseconds();
    s_lastPaintMs = paintMilliseconds;
    if (m_gpuFinishTest) {
        // a present that waits on the desktop compositor is not the compositor's own cost, this
        // measures how long the driver actually needs for the frame, the number the gate wants.
        auto gpuStart = MonotonicTime::now();
        glFinish();
        gpuMilliseconds = (MonotonicTime::now() - gpuStart).milliseconds();
    }
#endif

    std::optional<UpdateInfo> result;
    if (update.remoteContextHostedIdentifier)
        WCRemoteFrameHostLayerManager::singleton().updateTexture(*update.remoteContextHostedIdentifier, m_webProcessIdentifier, WTF::move(texture));
    else if (m_usesOffscreenRendering) {
        if (auto handle = bitmap->createHandle()) {
            result.emplace();
            result->viewSize = update.viewport;
            result->deviceScaleFactor = 1;
            result->updateScaleFactor = 1;
            WebCore::IntRect viewport = { { }, update.viewport };
            result->updateRectBounds = viewport;
            result->updateRects.append(viewport);
            result->bitmapHandle = WTF::move(*handle);
        }
    } else {
#if USE(GSTREAMER)
        auto swapStart = MonotonicTime::now();
#endif
        m_context->swapBuffers();
#if USE(GSTREAMER)
        swapMilliseconds = (MonotonicTime::now() - swapStart).milliseconds();
        s_lastSwapMs = swapMilliseconds;
#endif
    }
#if USE(GSTREAMER)
    if (m_stage2TextureTest || m_frameHistogramTest) {
        int acceleratedLayers = 0;
        for (auto& layer : m_layers.values()) {
            if (layer->contentBuffer)
                acceleratedLayers++;
        }
        frameHistogram().add((MonotonicTime::now() - frameStart).milliseconds(), paintMilliseconds, gpuMilliseconds, swapMilliseconds, acceleratedLayers);
    }
#endif
    return result;
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC)
