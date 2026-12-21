/*
 *  Copyright (C) 2007 OpenedHand
 *  Copyright (C) 2007 Alp Toker <alp@atoker.com>
 *  Copyright (C) 2009, 2010, 2011, 2012, 2015, 2016 Igalia S.L
 *  Copyright (C) 2015, 2016 Metrological Group B.V.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

/*
 *
 * WebKitVideoSink is a GStreamer sink element that triggers
 * repaints in the WebKit GStreamer media player for the
 * current video buffer.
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

#include "VideoSinkGStreamer.h"

#if ENABLE(VIDEO) && USE(GSTREAMER)
#include "GStreamerCommon.h"
#include "IntSize.h"
#include <glib.h>
#include <gst/gst.h>
#include <gst/video/gstvideometa.h>
#include <atomic>
#include <mutex>
#include <wtf/Condition.h>
#include <wtf/RunLoop.h>
#include <wtf/Scope.h>
#include <wtf/Threading.h>
#include <wtf/glib/WTFGType.h>

using namespace WebCore;

// CAIRO_FORMAT_RGB24 used to render the video buffers is little/big endian dependant.
#if G_BYTE_ORDER == G_LITTLE_ENDIAN
#define GST_CAPS_FORMAT "{ BGRx, BGRA }"
#else
#define GST_CAPS_FORMAT "{ xRGB, ARGB }"
#endif

#define WEBKIT_VIDEO_SINK_PAD_CAPS GST_VIDEO_CAPS_MAKE_WITH_FEATURES(GST_CAPS_FEATURE_META_GST_VIDEO_GL_TEXTURE_UPLOAD_META, GST_CAPS_FORMAT) ";" GST_VIDEO_CAPS_MAKE(GST_CAPS_FORMAT)

static GstStaticPadTemplate s_videoSinkTemplate = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS, GST_STATIC_CAPS(WEBKIT_VIDEO_SINK_PAD_CAPS));


GST_DEBUG_CATEGORY_STATIC(webkitVideoSinkDebug);
#define GST_CAT_DEFAULT webkitVideoSinkDebug

// the failure this exists for: a page whose video stops and whose logs say nothing. a refused frame, a caps
// change the sink could not take and a negotiation failure all used to reach nothing but a gst debug line
// that is off in release, so "why is the picture gone" had no answer that did not need a debug build.
static void sinkErrorLog(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    if (FILE* file = diagnosticTraceFile("mp-errors")) {
        vfprintf(file, format, args);
        fclose(file);
    }
    va_end(args);
}


enum {
    REPAINT_REQUESTED,
    REPAINT_CANCELLED,
    LAST_SIGNAL
};

static std::array<unsigned, LAST_SIGNAL> webkitVideoSinkSignals;

static void webkitVideoSinkRepaintRequested(WebKitVideoSink*, GstSample*);
static GRefPtr<GstSample> webkitVideoSinkRequestRender(WebKitVideoSink*, GstBuffer*);

// the bridge push has stage numbers of its own (21 to 27) and a wedged run read stage 0, which says the
// streaming thread was somewhere *before* that, in this file or in the frame map this file asks for. those
// two are indistinguishable from outside and the state change that hangs waits on exactly this thread, so
// each step gets a number and a thread of its own writes the current one once a second.
//
// 10 render entered, 11 requestRender, 12 sample made, 13 in the player's repaint handler, 14 handler returned.
static std::atomic<int> s_sinkStage { 0 };
// the last pts the sink was handed. a frozen pts next to a stage of zero separates "no frame arrived" from
// "a frame arrived and was dropped", which is the first question a freeze asks.
static std::atomic<guint64> s_sinkLastPts { 0 };

static void startSinkWatchdog()
{
    static std::once_flag once;
    std::call_once(once, [] {
        if (!getenv("WEBKIT_LOOP_WATCHDOG"))
            return;
        Thread::create("SinkWatchdog"_s, [] {
            for (;;) {
                sleep(1_s);
                if (FILE* file = diagnosticTraceFile("loop-watchdog")) {
                    fprintf(file, "sink=%d pts=%llu\n", s_sinkStage.load(), static_cast<unsigned long long>(s_sinkLastPts.load()));
                    fclose(file);
                }
            }
        });
    });
}

class VideoRenderRequestScheduler {
public:
    // no lock at all, and that is the point: unlock() is called by the thread asking for a state change, and
    // render() runs on the streaming thread with the stream lock held. a lock here made the state change wait
    // for whatever render was inside, which is a d3d11 frame map on a device the decoder is rebuilding during
    // a rendition switch. measured on youtube 2160p: state change to PAUSED stuck at ASYNC for the rest of
    // the session, the thread that had to finish it blocked outside every stage we instrumented.
    //
    // the unlocked flag is the whole handshake, so it is atomic and stop() never waits. the sample never
    // needed to be a member: it is produced and consumed inside one call, and the member existed only to be
    // carried out of a lock scope that is now gone.
    void start() { m_unlocked.store(false, std::memory_order_release); }
    void stop() { m_unlocked.store(true, std::memory_order_release); }
    void drain() { }

    bool requestRender(WebKitVideoSink* sink, GstBuffer* buffer)
    {
        s_sinkStage = 11;
        if (m_unlocked.load(std::memory_order_acquire))
            return true;

        GRefPtr<GstSample> sample = webkitVideoSinkRequestRender(sink, buffer);
        if (!sample)
            return false;
        s_sinkStage = 12;

        if (GST_IS_SAMPLE(sample.get())) [[likely]] {
            // this walks into the player, which copies the frame into the shared slot. a state change that
            // hangs needs this call to return, so whether it is inside or outside that call is the answer.
            s_sinkStage = 13;
            webkitVideoSinkRepaintRequested(sink, sample.get());
            s_sinkStage = 14;
        }

        return true;
    }

private:
    // If this is true all processing should finish ASAP.
    // This is necessary because there could be a race between unlock() and render(), where unlock() wins,
    // then render() tries to render a frame although everything else isn't running anymore. render() holds
    // the stream lock, so anything the state change needs from it must not wait for render to return.
    std::atomic<bool> m_unlocked { false };
};

struct _WebKitVideoSinkPrivate {
    VideoRenderRequestScheduler scheduler;
    GstVideoInfo info;
    GRefPtr<GstCaps> currentCaps;
    bool d3d11Memory { false };
};

WEBKIT_DEFINE_TYPE_WITH_CODE(WebKitVideoSink, webkit_video_sink, GST_TYPE_VIDEO_SINK, GST_DEBUG_CATEGORY_INIT(webkitVideoSinkDebug, "webkitvideosink", 0, "webkit video sink"))

static void webkitVideoSinkConstructed(GObject* object)
{
    G_OBJECT_CLASS(webkit_video_sink_parent_class)->constructed(object);
    g_object_set(GST_BASE_SINK(object), "enable-last-sample", FALSE, nullptr);
}

static void webkitVideoSinkRepaintRequested(WebKitVideoSink* sink, GstSample* sample)
{
    g_signal_emit(sink, webkitVideoSinkSignals[REPAINT_REQUESTED], 0, sample);
}

static void webkitVideoSinkRepaintCancelled(WebKitVideoSink* sink)
{
    g_signal_emit(sink, webkitVideoSinkSignals[REPAINT_CANCELLED], 0);
}

static GRefPtr<GstSample> webkitVideoSinkRequestRender(WebKitVideoSink* sink, GstBuffer* buffer)
{
    WebKitVideoSinkPrivate* priv = sink->priv;
    GRefPtr<GstSample> sample = adoptGRef(gst_sample_new(buffer, priv->currentCaps.get(), nullptr, nullptr));

    // The video info structure is valid only if the sink handled an allocation query.
    GstVideoFormat format = GST_VIDEO_INFO_FORMAT(&priv->info);
    if (format == GST_VIDEO_FORMAT_UNKNOWN)
        return nullptr;

    return sample;
}

static GstFlowReturn webkitVideoSinkRender(GstBaseSink* baseSink, GstBuffer* buffer)
{
    WebKitVideoSink* sink = WEBKIT_VIDEO_SINK(baseSink);
    startSinkWatchdog();
    s_sinkStage = 10;
    if (GST_BUFFER_PTS_IS_VALID(buffer))
        s_sinkLastPts = GST_BUFFER_PTS(buffer);
    auto clearStage = makeScopeExit([] { s_sinkStage = 0; });
    if (sink->priv->scheduler.requestRender(sink, buffer))
        return GST_FLOW_OK;
    // returning error here ends the stream, so it has to be visible: the buffer that was refused, the caps
    // it was in and which sink refused it. the page then sees a play error and this says where it came from.
    static unsigned s_refusals = 0;
    ++s_refusals;
    if (!(s_refusals % 30) || s_refusals < 3)
        sinkErrorLog("sink refused frame %u: element=%s caps=%" GST_PTR_FORMAT "\n", s_refusals,
            GST_OBJECT_NAME(sink), sink->priv->currentCaps.get());
    return GST_FLOW_ERROR;
}

static gboolean webkitVideoSinkUnlock(GstBaseSink* baseSink)
{
    WebKitVideoSinkPrivate* priv = WEBKIT_VIDEO_SINK(baseSink)->priv;

    priv->scheduler.stop();
    webkitVideoSinkRepaintCancelled(WEBKIT_VIDEO_SINK(baseSink));

    // basesink doesn't have any default unlock vfunc. So no need to chain to parent class here.
    return TRUE;
}

static gboolean webkitVideoSinkUnlockStop(GstBaseSink* baseSink)
{
    WebKitVideoSinkPrivate* priv = WEBKIT_VIDEO_SINK(baseSink)->priv;

    priv->scheduler.start();

    // basesink doesn't have any default unlock_stop vfunc. So no need to chain to parent class here.
    return TRUE;
}

static gboolean webkitVideoSinkStop(GstBaseSink* baseSink)
{
    WebKitVideoSinkPrivate* priv = WEBKIT_VIDEO_SINK(baseSink)->priv;

    priv->scheduler.stop();
    webkitVideoSinkRepaintCancelled(WEBKIT_VIDEO_SINK(baseSink));
    priv->currentCaps.clear();

    return TRUE;
}

static gboolean webkitVideoSinkStart(GstBaseSink* baseSink)
{
    WebKitVideoSinkPrivate* priv = WEBKIT_VIDEO_SINK(baseSink)->priv;

    priv->scheduler.start();

    return TRUE;
}

static gboolean webkitVideoSinkSetCaps(GstBaseSink* baseSink, GstCaps* caps)
{
    WebKitVideoSink* sink = WEBKIT_VIDEO_SINK(baseSink);
    WebKitVideoSinkPrivate* priv = sink->priv;

    GST_DEBUG_OBJECT(sink, "Current caps %" GST_PTR_FORMAT ", setting caps %" GST_PTR_FORMAT, priv->currentCaps.get(), caps);

    // a rendition switch is a caps change, so this line is where a 4k to 720p drop, a format change the
    // bridge cannot copy, or a renegotiation the sink never sees all become readable without a debug build.
    // the clock is wall time because the thing this line is read against is a capture loop outside the browser,
    // and a counter since start cannot be lined up with a screenshot.
    gchar* capsString = gst_caps_to_string(caps);
    GDateTime* now = g_date_time_new_now_local();
    gchar* stamp = now ? g_date_time_format(now, "%H:%M:%S.%f") : nullptr;
    sinkErrorLog("sink caps: element=%s %s at=%s\n", GST_OBJECT_NAME(sink), capsString ? capsString : "(null)", stamp ? stamp : "(no clock)");
    g_free(stamp);
    if (now)
        g_date_time_unref(now);
    g_free(capsString);

    GstVideoInfo videoInfo;
    if (!gst_video_info_from_caps(&videoInfo, caps)) {
        GST_ERROR_OBJECT(sink, "Invalid caps %" GST_PTR_FORMAT, caps);
        sinkErrorLog("sink caps refused as invalid: element=%s\n", GST_OBJECT_NAME(sink));
        return FALSE;
    }

    priv->info = videoInfo;
    priv->currentCaps = caps;
    auto result = GST_BASE_SINK_CLASS(webkit_video_sink_parent_class)->set_caps(baseSink, caps);
    return result;
}

static gboolean webkitVideoSinkProposeAllocation(GstBaseSink* baseSink, GstQuery* query)
{
    GstCaps* caps;
    gst_query_parse_allocation(query, &caps, nullptr);
    if (!caps)
        return FALSE;

    WebKitVideoSink* sink = WEBKIT_VIDEO_SINK(baseSink);
    if (!gst_video_info_from_caps(&sink->priv->info, caps))
        return FALSE;

    gst_query_add_allocation_meta(query, GST_VIDEO_META_API_TYPE, nullptr);
    gst_query_add_allocation_meta(query, GST_VIDEO_CROP_META_API_TYPE, nullptr);
    gst_query_add_allocation_meta(query, GST_VIDEO_GL_TEXTURE_UPLOAD_META_API_TYPE, nullptr);
    return TRUE;
}

static gboolean webkitVideoSinkEvent(GstBaseSink* baseSink, GstEvent* event)
{
    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_FLUSH_START: {
        // a flush has nothing to release here: the sample this sink renders never outlives the call that
        // made it, so a frame in flight is already being drawn by the thread that is flushing. the call
        // stays so the intent is visible where the decision was made.
        WebKitVideoSink* sink = WEBKIT_VIDEO_SINK(baseSink);
        sink->priv->scheduler.drain();

        GST_DEBUG_OBJECT(sink, "Flush-start, nothing buffered");
    }
        [[fallthrough]];
    default:
        return GST_BASE_SINK_CLASS(webkit_video_sink_parent_class)->event(baseSink, event);
    }
}

static GstCaps* webkitVideoSinkGetCaps(GstBaseSink* baseSink, GstCaps* filter)
{
    WebKitVideoSink* sink = WEBKIT_VIDEO_SINK(baseSink);
    if (!sink->priv->d3d11Memory)
        return GST_BASE_SINK_CLASS(webkit_video_sink_parent_class)->get_caps(baseSink, filter);

    // two formats, because a 10 bit stream decodes to p010 and an 8 bit one to nv12. the sink used to name only nv12,
    // so a main10 file failed to negotiate at all: measured, "streaming stopped, reason not-negotiated (-4)" with
    // d3d12h265dec sitting there perfectly willing to decode it. the planes are wrapped by angle from whatever twin the
    // frame copied into, so the sink does not need to know which of the two it is.
    GRefPtr<GstCaps> caps = adoptGRef(gst_caps_from_string("video/x-raw(memory:D3D11Memory),format={ NV12, P010_10LE }"));
    if (filter) {
        GRefPtr<GstCaps> intersection = adoptGRef(gst_caps_intersect_full(filter, caps.get(), GST_CAPS_INTERSECT_FIRST));
        return intersection.leakRef();
    }
    return caps.leakRef();
}

void webKitVideoSinkSetD3D11Memory(WebKitVideoSink* sink, bool d3d11)
{
    sink->priv->d3d11Memory = d3d11;
}

static void webkit_video_sink_class_init(WebKitVideoSinkClass* klass)
{
    GObjectClass* gobjectClass = G_OBJECT_CLASS(klass);
    GstBaseSinkClass* baseSinkClass = GST_BASE_SINK_CLASS(klass);
    GstElementClass* elementClass = GST_ELEMENT_CLASS(klass);

    gst_element_class_add_pad_template(elementClass, gst_static_pad_template_get(&s_videoSinkTemplate));
    gst_element_class_set_metadata(elementClass, "WebKit video sink", "Sink/Video", "Sends video data from a GStreamer pipeline to WebKit", "Igalia, Alp Toker <alp@atoker.com>");

    gobjectClass->constructed = webkitVideoSinkConstructed;

    baseSinkClass->unlock = webkitVideoSinkUnlock;
    baseSinkClass->unlock_stop = webkitVideoSinkUnlockStop;
    baseSinkClass->render = webkitVideoSinkRender;
    baseSinkClass->preroll = webkitVideoSinkRender;
    baseSinkClass->stop = webkitVideoSinkStop;
    baseSinkClass->start = webkitVideoSinkStart;
    baseSinkClass->set_caps = webkitVideoSinkSetCaps;
    baseSinkClass->propose_allocation = webkitVideoSinkProposeAllocation;
    baseSinkClass->get_caps = webkitVideoSinkGetCaps;
    baseSinkClass->event = webkitVideoSinkEvent;

    webkitVideoSinkSignals[REPAINT_REQUESTED] = g_signal_new("repaint-requested",
            G_TYPE_FROM_CLASS(klass),
            static_cast<GSignalFlags>(G_SIGNAL_RUN_LAST | G_SIGNAL_ACTION),
            0, // Class offset
            0, // Accumulator
            0, // Accumulator data
            g_cclosure_marshal_generic,
            G_TYPE_NONE, // Return type
            1, // Only one parameter
            GST_TYPE_SAMPLE);
    webkitVideoSinkSignals[REPAINT_CANCELLED] = g_signal_new("repaint-cancelled",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, // Class offset
        nullptr, // Accumulator
        nullptr, // Accumulator data
        g_cclosure_marshal_generic,
        G_TYPE_NONE, // Return type
        0, // No parameters
        G_TYPE_NONE);
}


GstElement* webkitVideoSinkNew()
{
    return GST_ELEMENT(g_object_new(WEBKIT_TYPE_VIDEO_SINK, nullptr));
}

#undef GST_CAT_DEFAULT

#endif // ENABLE(VIDEO) && USE(GSTREAMER)
