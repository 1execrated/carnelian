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

#include "WCVideoLayer.h"

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)

// the d3d11 device helpers and the context injection are still behind gstreamer's unstable api flag
#define GST_USE_UNSTABLE_API 1

#include <WebCore/TextureMapper.h>
#include <WebCore/TextureMapperGLHeaders.h>
#include <d3d11.h>
#include <dxgi.h>
#include <gst/app/gstappsink.h>
#include <gst/d3d11/gstd3d11.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <algorithm>
#include <wtf/MonotonicTime.h>
#include <wtf/Scope.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/Vector.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/eglext_angle.h>

typedef EGLBoolean (EGLAPIENTRY* PFNEGLQUERYDISPLAYATTRIBEXTPROC_LOCAL)(EGLDisplay, EGLint, EGLAttrib*);
typedef EGLBoolean (EGLAPIENTRY* PFNEGLQUERYDEVICEATTRIBEXTPROC_LOCAL)(EGLDeviceEXT, EGLint, EGLAttrib*);
typedef EGLSurface (EGLAPIENTRY* PFNEGLCREATEPBUFFERFROMCLIENTBUFFERPROC_LOCAL)(EGLDisplay, EGLenum, EGLClientBuffer, EGLConfig, const EGLint*);

namespace WebKit {

WTF_MAKE_TZONE_ALLOCATED_IMPL(WCVideoLayer);

static void externalSourceLog(const char* format, ...)
{
    // every line carries the seconds since the first one: a run that holds sixty a second for twenty
    // seconds and then collapses must say when it collapsed, counters alone cannot.
    static const auto start = MonotonicTime::now();
    va_list args;
    va_start(args, format);
    if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
        fprintf(file, "t=%.3f ", (MonotonicTime::now() - start).seconds());
        vfprintf(file, format, args);
        fclose(file);
    }
    va_end(args);
}

// the synthetic clip is only for measuring the compositor on its own now. it must never stand in for a
// page frame again, that is what hid a dead last hop for three weeks.
static bool syntheticSourceEnabled()
{
    static bool enabled = getenv("WEBKIT_STAGE2_SYNTHETIC");
    return enabled;
}

// bt709 limited range, the texture mapper shader does vec4(y, u, v, 1) * matrix and glUniformMatrix4fv
// reads this column major, so it is laid out as the transpose of the r g b row formulas. the first
// version had it the other way round and every frame came out yellow, which only a solid red clip
// showed up for what it was.
static const std::array<GLfloat, 16> bt709YUVToRGBMatrix {
    1.164383f, 0.0f, 1.792741f, -0.9694358f,
    1.164383f, -0.213249f, -0.532909f, 0.3000137f,
    1.164383f, 2.112402f, 0.0f, -1.1292663f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

// the other two matrices the port can meet: wide gamut bt2020 non constant luminance and the sd bt601 one. values are
// the published limited range coefficients for an 8 or 10 bit yuv frame, in the same row layout as above (y, cb, cr,
// offset per output channel).
static const std::array<GLfloat, 16> bt2020YUVToRGBMatrix {
    1.164384f, 0.0f, 1.678674f, -0.972945f,
    1.164384f, -0.187326f, -0.650424f, 0.301483f,
    1.164384f, 2.141772f, 0.0f, -1.133402f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

static const std::array<GLfloat, 16> bt601YUVToRGBMatrix {
    1.164384f, 0.0f, 1.596027f, -0.874202f,
    1.164384f, -0.391762f, -0.812968f, 0.531668f,
    1.164384f, 2.017232f, 0.0f, -1.085631f,
    0.0f, 0.0f, 0.0f, 1.0f,
};

// the matrix the frame asks for. a full range frame keeps the same chroma coefficients but no luma scaling and no
// offsets, which is the same arithmetic with the limited range factors divided out.
static std::array<GLfloat, 16> yuvToRGBMatrixFor(WebCore::VideoColorimetry described)
{
    std::array<GLfloat, 16> matrix;
    switch (described.matrix()) {
    case WebCore::VideoColorimetry::Matrix::Bt2020NonConstantLuminance:
        matrix = bt2020YUVToRGBMatrix;
        break;
    case WebCore::VideoColorimetry::Matrix::Smpte170m:
        matrix = bt601YUVToRGBMatrix;
        break;
    case WebCore::VideoColorimetry::Matrix::Bt709:
        matrix = bt709YUVToRGBMatrix;
        break;
    }
    if (described.fullRange()) {
        constexpr GLfloat inverseLumaScale = 1.0f / 1.164384f;
        for (unsigned row = 0; row < 3; ++row) {
            matrix[row * 4 + 0] *= inverseLumaScale;
            matrix[row * 4 + 1] *= inverseLumaScale;
            matrix[row * 4 + 2] *= inverseLumaScale;
            matrix[row * 4 + 3] = 0.0f;
        }
    }
    return matrix;
}

struct WCVideoLayer::Impl {
    bool externalOwned { false };
    EGLDisplay display { EGL_NO_DISPLAY };
    EGLConfig config { nullptr };
    EGLSurface surfaces[2] { EGL_NO_SURFACE, EGL_NO_SURFACE };
    GLuint textures[2] { 0, 0 };
    bool planesBound { false };
    bool planesStale { false };
    bool bindOnce { false };

    ID3D11Device* device { nullptr };
    ID3D11DeviceContext* context { nullptr };
    // the credit used to be published the moment the copy was submitted, which is a claim about the queue and
    // not about the gpu: a writer that believed it could overwrite a slot the gpu was still reading. one event
    // query turns the claim into "this copy has finished", and it is polled with a zero timeout on a later
    // paint, so nothing here ever waits.
    ID3D11Query* copyQuery { nullptr };
    uint32_t pendingCreditSequence { 0 };
    bool creditPending { false };
    ID3D11Texture2D* twin { nullptr };
    uint32_t width { 0 };
    uint32_t height { 0 };
    // the packed colour description of the current frame (see WebCore::VideoColorimetry). zero means bt709 / bt709 /
    // limited range, which is what every frame on this port was drawn with before this existed.
    uint32_t colorimetry { 0 };

    // synthetic source, decoded here
    GstD3D11Device* gstDevice { nullptr };
    GstElement* pipeline { nullptr };
    GstElement* sink { nullptr };
    Vector<GstSample*> heldSamples;
    ID3D11Texture2D* source { nullptr };
    uint32_t sourceSubresource { 0 };

    // real source, a shared texture from the web process player
    bool externalMode { false };
    uint64_t pendingHandle { 0 };
    WebCore::IntSize pendingSize;
    uint32_t externalSequence { 0 };
    bool externalPaintWaitLogged { false };
    unsigned externalPaintCount { 0 };
    // paints since the twin was last recreated: the first touches of a fresh twin are where a size jump
    // would pay for zero-init and page faults, so the breakdown log stays on for a few paints after each one.
    unsigned paintsSinceTwinRecreate { 0 };
    unsigned externalMissCount { 0 };
    unsigned externalReopenCount { 0 };
    // an acquire with no release on this side leaves the key held by this device, which refuses the writer
    // forever while this side keeps working, so the counts decide who is holding a slot that a wedge froze.
    unsigned externalAcquireCount { 0 };
    unsigned externalReleaseCount { 0 };
    unsigned externalReleaseFails { 0 };
    bool haveFirstMiss { false };
    MonotonicTime firstMissTime;
    MonotonicTime lastReopenTime;
    uint32_t lastPaintedSequence { 0 };
    // the freezes that are felt are between copies, not inside one, so the interval is histogrammed at
    // 1 ms and every gap of 25 ms or more is printed with the sequence numbers it sits between. the
    // counters cost 300 bytes and one subtraction per copy.
    std::array<uint32_t, 66> copyGapBins { };
    uint32_t copyGapCount { 0 };
    uint32_t copyGapOver25 { 0 };
    double copyGapMax { 0 };
    MonotonicTime lastCopyTime;
    MonotonicTime lastAnnounceTime;
    unsigned lastCopyMissCount { 0 };
    ID3D11Texture2D* externalTexture { nullptr };
    IDXGIKeyedMutex* externalMutex { nullptr };
    uint64_t openHandle { 0 };
    // the writer alternates two textures, so the handle changes on almost every frame. opening a handle
    // costs an OpenSharedResource, which is nothing next to recreating the twin (a 4k allocation) and the
    // egl surfaces, so the slot that is not being read is kept open and swapped in.
    uint64_t spareHandle { 0 };
    ID3D11Texture2D* spareTexture { nullptr };
    IDXGIKeyedMutex* spareMutex { nullptr };

    PFNEGLCREATEPBUFFERFROMCLIENTBUFFERPROC_LOCAL createPbuffer { nullptr };

    Vector<double> copyTimes;
    Vector<double> bindTimes;
    Vector<double> copyGpuTimes;
    Vector<double> drawGpuTimes;
    bool finishInstrumentation { false };

    // a4: a rendition switch is a new frame size, and the claim to sign is that video rate holds inside one
    // second of it. the ordinary 120 copy line is two seconds wide and cannot answer that, so the first sixty
    // copies after a size change are timed on their own and printed when the window closes. a window that
    // never closes is itself the finding: it says the switch cost the stream.
    bool switchActive { false };
    MonotonicTime switchStart;
    WebCore::IntSize switchSize;
    uint32_t switchCopies { 0 };
    uint32_t switchAnnounceStart { 0 };
    double switchMaxGap { 0 };
    // every announce, so a switch window can compare copies against the frames the sender actually offered. the
    // stream's own frame rate is not sixty: youtube serves 480p at thirty, and thirty three copies a second after a
    // switch to 480p is the layer keeping up with the stream rather than the layer falling behind.
    uint32_t announceCount { 0 };
    unsigned openFailures { 0 };
    bool deadTexture { false };
    // the compositor's own device, the one angle and the whole scene are built on. when the driver drops it nothing
    // created here can be read or written again, and angle cannot rebuild it from inside this process, so the layer
    // says so once and paints the marker instead of a frozen frame. the counter is what keeps the question to one
    // driver call a second.
    bool compositorDeviceLost { false };
    unsigned deviceChecks { 0 };
};

WCVideoLayer::WCVideoLayer()
    : m_impl(makeUniqueWithoutFastMallocCheck<Impl>())
{
}

WCVideoLayer::~WCVideoLayer()
{
    if (auto* layerClient = client())
        layerClient->platformLayerWillBeDestroyed();

    auto& impl = *m_impl;
    if (impl.display != EGL_NO_DISPLAY && eglGetCurrentDisplay() == impl.display)
        releasePlanes();
    destroySyntheticSource();

    for (auto* sample : impl.heldSamples)
        gst_sample_unref(sample);
    impl.heldSamples.clear();

    if (impl.sink)
        gst_object_unref(impl.sink);
    if (impl.pipeline) {
        gst_element_set_state(impl.pipeline, GST_STATE_NULL);
        gst_object_unref(impl.pipeline);
    }
    if (impl.gstDevice)
        gst_object_unref(impl.gstDevice);
    if (impl.externalMutex)
        impl.externalMutex->Release();
    if (impl.externalTexture)
        impl.externalTexture->Release();
    if (impl.twin)
        impl.twin->Release();
    if (impl.context)
        impl.context->Release();
}

bool WCVideoLayer::ensureCompositorResources()
{
    auto& impl = *m_impl;

    impl.display = eglGetCurrentDisplay();
    if (impl.display == EGL_NO_DISPLAY) {
        WTFLogAlways("WCVideoLayer: no current egl display");
        return false;
    }

    auto queryDisplayAttrib = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC_LOCAL>(eglGetProcAddress("eglQueryDisplayAttribEXT"));
    auto queryDeviceAttrib = reinterpret_cast<PFNEGLQUERYDEVICEATTRIBEXTPROC_LOCAL>(eglGetProcAddress("eglQueryDeviceAttribEXT"));
    impl.createPbuffer = reinterpret_cast<PFNEGLCREATEPBUFFERFROMCLIENTBUFFERPROC_LOCAL>(eglGetProcAddress("eglCreatePbufferFromClientBuffer"));
    if (!queryDisplayAttrib || !queryDeviceAttrib || !impl.createPbuffer) {
        WTFLogAlways("WCVideoLayer: angle is missing the display or client buffer entry points");
        return false;
    }

    EGLAttrib deviceAttrib = 0;
    if (!queryDisplayAttrib(impl.display, EGL_DEVICE_EXT, &deviceAttrib)) {
        WTFLogAlways("WCVideoLayer: no egl device");
        return false;
    }
    EGLAttrib d3dAttrib = 0;
    if (!queryDeviceAttrib(reinterpret_cast<EGLDeviceEXT>(deviceAttrib), EGL_D3D11_DEVICE_ANGLE, &d3dAttrib)) {
        WTFLogAlways("WCVideoLayer: no d3d11 device out of angle");
        return false;
    }
    impl.device = reinterpret_cast<ID3D11Device*>(d3dAttrib);
    // the immediate context used to be created by the synthetic source, which left the whole external
    // path unable to copy once the synthetic stopped running. it belongs to the compositor resources.
    if (impl.device && !impl.context)
        impl.device->GetImmediateContext(&impl.context);

    EGLint configId = 0;
    if (!eglQueryContext(impl.display, eglGetCurrentContext(), EGL_CONFIG_ID, &configId)) {
        WTFLogAlways("WCVideoLayer: could not query the compositor config");
        return false;
    }
    EGLint configCount = 0;
    eglGetConfigs(impl.display, nullptr, 0, &configCount);
    Vector<EGLConfig> configs(configCount);
    eglGetConfigs(impl.display, configs.mutableSpan().data(), configCount, &configCount);
    for (auto config : configs) {
        EGLint id = 0;
        if (eglGetConfigAttrib(impl.display, config, EGL_CONFIG_ID, &id) && id == configId) {
            impl.config = config;
            break;
        }
    }
    if (!impl.config) {
        WTFLogAlways("WCVideoLayer: could not find the compositor egl config");
        return false;
    }
    return true;
}

bool WCVideoLayer::ensureSyntheticSource()
{
    auto& impl = *m_impl;

    if (!gst_is_initialized())
        gst_init(nullptr, nullptr);

    impl.bindOnce = getenv("WEBKIT_STAGE2_BIND_ONCE");
    impl.finishInstrumentation = getenv("WEBKIT_STAGE2_LAYER_FINISH");

    impl.gstDevice = gst_d3d11_device_new_wrapped(impl.device);
    if (!impl.gstDevice) {
        WTFLogAlways("WCVideoLayer: gstreamer refused angle's d3d11 device");
        return false;
    }

    const char* clip = getenv("WEBKIT_STAGE2_TEXTURE_CLIP");
    if (!clip || !*clip) {
        WTFLogAlways("WCVideoLayer: WEBKIT_STAGE2_SYNTHETIC needs WEBKIT_STAGE2_TEXTURE_CLIP to name a clip");
        return false;
    }
    gchar* description = g_strdup_printf(
        "filesrc location=\"%s\" ! qtdemux ! h264parse ! d3d11h264dec ! "
        "video/x-raw(memory:D3D11Memory),format=NV12 ! "
        "appsink name=stage2sink max-buffers=8 drop=false sync=false", clip);
    GError* error = nullptr;
    impl.pipeline = gst_parse_launch(description, &error);
    g_free(description);
    if (!impl.pipeline) {
        WTFLogAlways("WCVideoLayer: decode pipeline failed: %s", error ? error->message : "unknown");
        if (error)
            g_error_free(error);
        return false;
    }

    GstContext* deviceContext = gst_d3d11_context_new(impl.gstDevice);
    GstIterator* iterator = gst_bin_iterate_recurse(GST_BIN(impl.pipeline));
    GValue item = G_VALUE_INIT;
    bool done = false;
    while (!done) {
        switch (gst_iterator_next(iterator, &item)) {
        case GST_ITERATOR_OK: {
            GstElement* element = GST_ELEMENT(g_value_get_object(&item));
            gst_element_set_context(element, deviceContext);
            g_value_reset(&item);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(iterator);
            break;
        default:
            done = true;
            break;
        }
    }
    gst_iterator_free(iterator);
    gst_context_unref(deviceContext);

    impl.sink = gst_bin_get_by_name(GST_BIN(impl.pipeline), "stage2sink");
    if (!impl.sink || gst_element_set_state(impl.pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        WTFLogAlways("WCVideoLayer: decode pipeline refused to play");
        return false;
    }

    for (int i = 0; i < 6; i++) {
        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(impl.sink), GST_SECOND);
        if (!sample)
            break;
        GstBuffer* buffer = gst_sample_get_buffer(sample);
        GstMemory* memory = buffer ? gst_buffer_peek_memory(buffer, 0) : nullptr;
        if (!memory || !gst_is_d3d11_memory(memory)) {
            WTFLogAlways("WCVideoLayer: decoded frame %d is not d3d11 memory", i);
            gst_sample_unref(sample);
            break;
        }
        impl.heldSamples.append(sample);
    }
    gst_element_set_state(impl.pipeline, GST_STATE_NULL);
    if (impl.heldSamples.isEmpty()) {
        WTFLogAlways("WCVideoLayer: no usable decoded frames");
        return false;
    }

    GstSample* sample = impl.heldSamples[0];
    GstBuffer* buffer = gst_sample_get_buffer(sample);
    GstMemory* memory = gst_buffer_peek_memory(buffer, 0);
    ID3D11Resource* resource = gst_d3d11_memory_get_resource_handle(GST_D3D11_MEMORY_CAST(memory));
    resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&impl.source));
    if (!impl.source) {
        WTFLogAlways("WCVideoLayer: decoded frame has no texture");
        return false;
    }
    impl.sourceSubresource = gst_d3d11_memory_get_subresource_index(GST_D3D11_MEMORY_CAST(memory));

    D3D11_TEXTURE2D_DESC sourceDesc { };
    impl.source->GetDesc(&sourceDesc);
    impl.width = sourceDesc.Width;
    impl.height = sourceDesc.Height;

    D3D11_TEXTURE2D_DESC twinDesc = sourceDesc;
    twinDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    twinDesc.MiscFlags = 0;
    twinDesc.Usage = D3D11_USAGE_DEFAULT;
    twinDesc.CPUAccessFlags = 0;
    twinDesc.ArraySize = 1;
    twinDesc.MipLevels = 1;
    HRESULT hr = impl.device->CreateTexture2D(&twinDesc, nullptr, &impl.twin);
    if (FAILED(hr) || !impl.twin) {
        WTFLogAlways("WCVideoLayer: could not create the renderable twin, 0x%08lx", static_cast<unsigned long>(hr));
        return false;
    }
    impl.planesStale = true;

    if (!impl.context)
        impl.device->GetImmediateContext(&impl.context);
    if (!impl.context)
        return false;

    WTFLogAlways("WCVideoLayer: synthetic %ux%u nv12 ready, %zu held frames", impl.width, impl.height, impl.heldSamples.size());
    return true;
}

void WCVideoLayer::releaseExternalTexture()
{
    auto& impl = *m_impl;
    if (impl.externalTexture) {
        impl.externalTexture->Release();
        impl.externalTexture = nullptr;
    }
    if (impl.externalMutex) {
        impl.externalMutex->Release();
        impl.externalMutex = nullptr;
    }
    if (impl.spareTexture) {
        impl.spareTexture->Release();
        impl.spareTexture = nullptr;
    }
    if (impl.spareMutex) {
        impl.spareMutex->Release();
        impl.spareMutex = nullptr;
    }
    impl.spareHandle = 0;
    if (impl.copyQuery) {
        impl.copyQuery->Release();
        impl.copyQuery = nullptr;
    }
    impl.creditPending = false;
    if (impl.twin) {
        impl.twin->Release();
        impl.twin = nullptr;
    }
    impl.externalOwned = false;
    impl.openHandle = 0;
    impl.planesStale = true;
}

bool WCVideoLayer::openExternalTexture()
{
    auto& impl = *m_impl;
    // a size jump pays for the open and the fresh twin before any copy is timed, so the whole open is timed
    // and anything over 4 ms is printed: that is the part of a switch the paint breakdown cannot see.
    auto openStart = MonotonicTime::now();
    auto openTimer = makeScopeExit([&impl, openStart] {
        auto elapsed = (MonotonicTime::now() - openStart).milliseconds();
        if (elapsed > 4)
            externalSourceLog("openExternalTexture took %.1f ms handle=%llu size=%ux%u\n", elapsed,
                static_cast<unsigned long long>(impl.pendingHandle), impl.pendingSize.width(), impl.pendingSize.height());
    });
    // a5 needs a way to see the dead-texture face on demand: a broken handle is rare in the field and
    // impossible to schedule, so the test hook fails the open the same way a dead handle does.
    static const bool forceDeadTexture = getenv("WEBKIT_WC_FORCE_DEAD_TEXTURE");
    if (forceDeadTexture)
        return false;
    if (!impl.pendingHandle || !impl.device || !impl.context)
        return false;

    if (impl.pendingHandle == impl.openHandle && impl.externalTexture)
        return true;

    // the writer alternates two textures, so the handle changes on nearly every frame. the slot that is not
    // being read is kept open, and switching to it is a pointer swap instead of an open and a twin.
    if (impl.pendingHandle == impl.spareHandle && impl.spareTexture) {
        std::swap(impl.externalTexture, impl.spareTexture);
        std::swap(impl.externalMutex, impl.spareMutex);
        std::swap(impl.openHandle, impl.spareHandle);
        return true;
    }

    HANDLE handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(impl.pendingHandle));
    ID3D11Texture2D* texture = nullptr;
    HRESULT hr = impl.device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
    if (FAILED(hr) || !texture) {
        externalSourceLog("OpenSharedResource failed hr=0x%08lx handle=%llu\n", static_cast<unsigned long>(hr), static_cast<unsigned long long>(impl.pendingHandle));
        return false;
    }
    externalSourceLog("OpenSharedResource ok handle=%llu\n", static_cast<unsigned long long>(impl.pendingHandle));

    D3D11_TEXTURE2D_DESC sourceDesc { };
    texture->GetDesc(&sourceDesc);
    // read the freshly opened texture before anything copies from it: a non zero answer here and a zero twin after
    // the copy blames the copy, a zero answer blames the open, and the two need different fixes.
    static const bool probeOpen = getenv("WEBKIT_LAYER_PROBE");
    if (probeOpen) {
        D3D11_TEXTURE2D_DESC staging = sourceDesc;
        staging.Usage = D3D11_USAGE_STAGING;
        staging.BindFlags = 0;
        staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        staging.MiscFlags = 0;
        staging.Width = 8;
        staging.Height = 8;
        staging.ArraySize = 1;
        staging.MipLevels = 1;
        ID3D11Texture2D* copy = nullptr;
        int openedY = -2;
        if (SUCCEEDED(impl.device->CreateTexture2D(&staging, nullptr, &copy)) && copy) {
            D3D11_BOX box { };
            box.left = 1000;
            box.top = 1000;
            box.front = 0;
            box.right = 1008;
            box.bottom = 1008;
            box.back = 1;
            impl.context->CopySubresourceRegion(copy, 0, 0, 0, 0, texture, 0, &box);
            D3D11_MAPPED_SUBRESOURCE mapped { };
            if (SUCCEEDED(impl.context->Map(copy, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                openedY = static_cast<int>(static_cast<unsigned char*>(mapped.pData)[0]);
                impl.context->Unmap(copy, 0);
            }
            copy->Release();
        }
        externalSourceLog("open probe handle=%llu fmt=%u %ux%u misc=0x%08x bind=0x%08x openedY=%d\n",
            static_cast<unsigned long long>(impl.pendingHandle), static_cast<unsigned>(sourceDesc.Format),
            sourceDesc.Width, sourceDesc.Height, sourceDesc.MiscFlags, sourceDesc.BindFlags, openedY);
    }
    IDXGIKeyedMutex* mutex = nullptr;
    texture->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex));

    // the twin is the copy target the egl planes wrap, so it only has to be rebuilt when the frame size
    // changes, never when the handle does.
    if (!impl.twin || impl.width != sourceDesc.Width || impl.height != sourceDesc.Height) {
        D3D11_TEXTURE2D_DESC twinDesc = sourceDesc;
        twinDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        twinDesc.MiscFlags = 0;
        twinDesc.Usage = D3D11_USAGE_DEFAULT;
        twinDesc.CPUAccessFlags = 0;
        twinDesc.ArraySize = 1;
        twinDesc.MipLevels = 1;
        auto twinStart = MonotonicTime::now();
        ID3D11Texture2D* twin = nullptr;
        hr = impl.device->CreateTexture2D(&twinDesc, nullptr, &twin);
        if (FAILED(hr) || !twin) {
            WTFLogAlways("WCVideoLayer: could not create the external twin, 0x%08lx", static_cast<unsigned long>(hr));
            if (mutex)
                mutex->Release();
            texture->Release();
            return false;
        }
        if (impl.twin)
            impl.twin->Release();
        impl.twin = twin;
        impl.planesStale = true;
        impl.paintsSinceTwinRecreate = 0;
        // the size printed here used to be impl.width/height, which still held the old size at this point;
        // the new size is what the switch actually paid for.
        externalSourceLog("twin recreated %ux%u (was %ux%u) in %.1f ms\n", sourceDesc.Width, sourceDesc.Height,
            impl.width, impl.height, (MonotonicTime::now() - twinStart).milliseconds());
    }

    // the texture being read becomes the spare, so alternating handles costs two opens in total
    if (impl.spareTexture) {
        impl.spareTexture->Release();
        impl.spareTexture = nullptr;
    }
    if (impl.spareMutex) {
        impl.spareMutex->Release();
        impl.spareMutex = nullptr;
    }
    impl.spareTexture = impl.externalTexture;
    impl.spareMutex = impl.externalMutex;
    impl.spareHandle = impl.openHandle;

    impl.externalTexture = texture;
    impl.externalMutex = mutex;
    impl.openHandle = impl.pendingHandle;
    impl.width = sourceDesc.Width;
    impl.height = sourceDesc.Height;
    WTFLogAlways("WCVideoLayer: external %ux%u nv12 shared texture ready, keyed mutex %s", impl.width, impl.height, mutex ? "yes" : "no");
    return true;
}

void* WCVideoLayer::createOwnedSharedTexture(const WebCore::IntSize& size)
{
    auto& impl = *m_impl;
    if (!m_initialized) {
        if (!ensureCompositorResources())
            return nullptr;
        m_initialized = true;
    }
    if (!impl.device)
        return nullptr;
    if (impl.externalTexture && impl.width == static_cast<uint32_t>(size.width()) && impl.height == static_cast<uint32_t>(size.height()))
        return reinterpret_cast<void*>(static_cast<uintptr_t>(impl.pendingHandle));

    D3D11_TEXTURE2D_DESC desc { };
    desc.Width = static_cast<UINT>(size.width());
    desc.Height = static_cast<UINT>(size.height());
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = 0;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ID3D11Texture2D* texture = nullptr;
    HRESULT hr = impl.device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr) || !texture) {
        externalSourceLog("gpu owned texture create failed hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return nullptr;
    }
    IDXGIResource* resource = nullptr;
    HANDLE sharedHandle = nullptr;
    hr = texture->QueryInterface(__uuidof(IDXGIResource), reinterpret_cast<void**>(&resource));
    if (SUCCEEDED(hr) && resource) {
        hr = resource->GetSharedHandle(&sharedHandle);
        resource->Release();
    }
    if (FAILED(hr) || !sharedHandle) {
        externalSourceLog("gpu owned texture GetSharedHandle failed hr=0x%08lx\n", static_cast<unsigned long>(hr));
        texture->Release();
        return nullptr;
    }
    IDXGIKeyedMutex* mutex = nullptr;
    texture->QueryInterface(__uuidof(IDXGIKeyedMutex), reinterpret_cast<void**>(&mutex));

    D3D11_TEXTURE2D_DESC twinDesc = desc;
    twinDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    twinDesc.MiscFlags = 0;
        auto twinStart = MonotonicTime::now();
    ID3D11Texture2D* twin = nullptr;
    hr = impl.device->CreateTexture2D(&twinDesc, nullptr, &twin);
    if (FAILED(hr) || !twin) {
        externalSourceLog("gpu owned twin create failed hr=0x%08lx\n", static_cast<unsigned long>(hr));
        if (mutex)
            mutex->Release();
        texture->Release();
        return nullptr;
    }
    if (impl.twin)
        impl.twin->Release();
    if (impl.externalTexture)
        impl.externalTexture->Release();
    if (impl.externalMutex)
        impl.externalMutex->Release();
    impl.twin = twin;
    impl.planesStale = true;
    impl.externalTexture = texture;
    impl.externalMutex = mutex;
    impl.externalOwned = true;
    impl.width = desc.Width;
    impl.height = desc.Height;
    impl.externalMode = true;
    impl.pendingHandle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sharedHandle));
    impl.openHandle = impl.pendingHandle;
    externalSourceLog("gpu owned shared texture %ux%u handle=%llu mutex=%d\n", impl.width, impl.height,
        static_cast<unsigned long long>(impl.pendingHandle), mutex ? 1 : 0);
    return sharedHandle;
}

void WCVideoLayer::destroySyntheticSource()
{
    auto& impl = *m_impl;
    for (auto* sample : impl.heldSamples)
        gst_sample_unref(sample);
    impl.heldSamples.clear();
    if (impl.sink) {
        gst_object_unref(impl.sink);
        impl.sink = nullptr;
    }
    if (impl.pipeline) {
        gst_element_set_state(impl.pipeline, GST_STATE_NULL);
        gst_object_unref(impl.pipeline);
        impl.pipeline = nullptr;
    }
    if (impl.gstDevice) {
        gst_object_unref(impl.gstDevice);
        impl.gstDevice = nullptr;
    }
    if (impl.source) {
        impl.source->Release();
        impl.source = nullptr;
    }
}

void WCVideoLayer::setExternalTexture(uint64_t sharedHandle, const WebCore::IntSize& size, uint32_t sequence, uint32_t colorimetry)
{
    auto& impl = *m_impl;
    // the colour word rides with every frame, so a stream that changes its description mid flight is followed. it is
    // logged when it changes, because a frame that is drawn with the wrong matrix is a colour bug nobody can see in a
    // counter and everybody can see on screen.
    if (impl.colorimetry != colorimetry) {
        impl.colorimetry = colorimetry;
        WebCore::VideoColorimetry described { colorimetry };
        externalSourceLog("colorimetry now %s / %s full-range=%d\n", described.matrixName(), described.transferName(), described.fullRange() ? 1 : 0);
    }
    // a frame arriving here is what damages the scene, so the count on this line and the repaint count in the ui
    // process say whether the damage is being produced or being thrown away.
    static unsigned s_externalArrivals = 0;
    if (!(++s_externalArrivals % 60)) {
        externalSourceLog("setExternal n=%u seq=%u handle=%llu client=%p\n", s_externalArrivals, sequence,
            static_cast<unsigned long long>(sharedHandle), static_cast<void*>(client()));
    }
    if (auto* layerClient = client())
        layerClient->setPlatformLayerNeedsDisplay();
    if (!impl.externalMode) {
        if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
            fprintf(file, "external source arrives handle=%llu size=%dx%d seq=%u\n", static_cast<unsigned long long>(sharedHandle), size.width(), size.height(), sequence);
            fclose(file);
        }
    }
    impl.externalMode = true;
    ++impl.announceCount;
    impl.lastAnnounceTime = MonotonicTime::now();
    // a size change is a rendition switch. it is recorded here, at the announce, because the copy that follows
    // is the thing that has to arrive at video rate, and the gap before it is the switch's cost.
    if (!impl.pendingSize.isEmpty() && impl.pendingSize != size) {
        impl.switchActive = true;
        impl.switchCopies = 0;
        impl.switchMaxGap = 0;
        impl.switchStart = MonotonicTime::now();
        impl.switchSize = size;
        impl.switchAnnounceStart = impl.announceCount;
        externalSourceLog("rendition switch to %dx%d (was %dx%d) at seq=%u copies=%u\n",
            size.width(), size.height(), impl.pendingSize.width(), impl.pendingSize.height(), sequence, m_copyCount);
    }
    impl.pendingHandle = sharedHandle;
    impl.pendingSize = size;
    impl.externalSequence = sequence;
}

void WCVideoLayer::releasePlanes()
{
    auto& impl = *m_impl;
    if (!impl.planesBound || impl.display == EGL_NO_DISPLAY)
        return;
    for (int plane = 0; plane < 2; plane++) {
        if (impl.surfaces[plane] == EGL_NO_SURFACE || !impl.textures[plane])
            continue;
        glBindTexture(GL_TEXTURE_2D, impl.textures[plane]);
        eglReleaseTexImage(impl.display, impl.surfaces[plane], EGL_BACK_BUFFER);
    }
    impl.planesBound = false;
}

void WCVideoLayer::destroyPlanes()
{
    auto& impl = *m_impl;
    if (impl.display == EGL_NO_DISPLAY)
        return;
    for (int plane = 0; plane < 2; plane++) {
        if (impl.surfaces[plane] != EGL_NO_SURFACE) {
            if (impl.textures[plane]) {
                glBindTexture(GL_TEXTURE_2D, impl.textures[plane]);
                eglReleaseTexImage(impl.display, impl.surfaces[plane], EGL_BACK_BUFFER);
            }
            eglDestroySurface(impl.display, impl.surfaces[plane]);
            impl.surfaces[plane] = EGL_NO_SURFACE;
        }
        if (impl.textures[plane]) {
            glDeleteTextures(1, &impl.textures[plane]);
            impl.textures[plane] = 0;
        }
    }
    impl.planesBound = false;
    impl.planesStale = false;
}

bool WCVideoLayer::bindPlanes()
{
    auto& impl = *m_impl;
    // the pbuffer wrap and the two texture binds are what a rendition switch pays for, so they are timed where
    // they happen rather than inferred from the copy gap that follows them.
    auto bindStart = MonotonicTime::now();
    // the pbuffer is created against whichever twin existed first, so a twin swap has to tear the
    // planes down or the compositor keeps sampling the old texture
    if (impl.planesStale)
        destroyPlanes();
    for (int plane = 0; plane < 2; plane++) {
        if (impl.surfaces[plane] == EGL_NO_SURFACE) {
            EGLint attribs[] = {
                EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA,
                EGL_TEXTURE_TARGET, EGL_TEXTURE_2D,
                EGL_D3D11_TEXTURE_PLANE_ANGLE, plane,
                EGL_NONE
            };
            eglGetError();
            impl.surfaces[plane] = impl.createPbuffer(impl.display, EGL_D3D_TEXTURE_ANGLE,
                reinterpret_cast<EGLClientBuffer>(impl.twin), impl.config, attribs);
            if (impl.surfaces[plane] == EGL_NO_SURFACE) {
                WTFLogAlways("WCVideoLayer: plane %d pbuffer failed (0x%04x)", plane, eglGetError());
                return false;
            }
            glGenTextures(1, &impl.textures[plane]);
        }
        glBindTexture(GL_TEXTURE_2D, impl.textures[plane]);
        if (!eglBindTexImage(impl.display, impl.surfaces[plane], EGL_BACK_BUFFER)) {
            WTFLogAlways("WCVideoLayer: plane %d bindTexImage failed (0x%04x)", plane, eglGetError());
            return false;
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    impl.planesBound = true;
    externalSourceLog("planes bound in %.1f ms %ux%u\n", (MonotonicTime::now() - bindStart).milliseconds(), impl.width, impl.height);
    return true;
}

void WCVideoLayer::paintToTextureMapper(WebCore::TextureMapper& textureMapper, const WebCore::FloatRect& targetRect, const WebCore::TransformationMatrix& modelViewMatrix, float opacity)
{
    ++m_paintEntries;
    // the whole call, not just the copy: if this is a millisecond while the scene repaints five times a
    // second, the cost is outside the video layer and no amount of handoff tuning will move it.
    auto paintCallStart = MonotonicTime::now();
    auto paintCallTimer = makeScopeExit([this, paintCallStart] {
        auto elapsed = (MonotonicTime::now() - paintCallStart).milliseconds();
        if (!(m_paintEntries % 30))
            externalSourceLog("paint out %u took=%.2f ms\n", m_paintEntries, elapsed);
    });
    // entries and completions are logged separately: a paint that goes in and never comes out is a hung copy
    // in this process, which starves the writer exactly like a lost wakeup does and reads the same from outside.
    if (!(m_paintEntries % 30))
        externalSourceLog("paint in %u handle=%llu\n", m_paintEntries,
            static_cast<unsigned long long>(m_impl->openHandle));
    if (m_paintEntries <= 5 || !(m_paintEntries % 300))
        externalSourceLog("paint entry layer=%p %u failed=%d init=%d external=%d copies=%u binds=%u paintedSeq=%u pendingSeq=%u handle=%llu twin=%p\n",
            this, m_paintEntries, m_failed ? 1 : 0, m_initialized ? 1 : 0, m_impl->externalMode ? 1 : 0,
            m_copyCount, m_bindCount, m_impl->lastPaintedSequence, m_impl->externalSequence,
            static_cast<unsigned long long>(m_impl->pendingHandle), static_cast<void*>(m_impl->twin));

    // the face of a dead shared texture: a flat marker where the video should be, so a broken handoff is not
    // mistaken for a frozen picture or black content. it is drawn every paint until an open succeeds again,
    // and it is checked before m_failed because a layer can latch failed after the texture died.
    if (m_impl->deadTexture) {
        textureMapper.drawSolidColor(targetRect, modelViewMatrix, WebCore::Color { WebCore::SRGBA<uint8_t> { 158, 20, 20 } }, true);
        return;
    }

    // the same marker for the same reason one level down: a lost compositor device leaves this layer with a texture
    // it can no longer sample, and a frozen last frame is the lie the marker exists to break.
    if (m_impl->compositorDeviceLost) {
        textureMapper.drawSolidColor(targetRect, modelViewMatrix, WebCore::Color { WebCore::SRGBA<uint8_t> { 158, 20, 20 } }, true);
        return;
    }

    if (m_failed)
        return;

    if (!m_initialized) {
        if (!ensureCompositorResources()) {
            m_failed = true;
            externalSourceLog("LATCHED m_failed at ensureCompositorResources copies=%u binds=%u\n", m_copyCount, m_bindCount);
            return;
        }
        m_initialized = true;
    }

    auto& impl = *m_impl;

    if (impl.externalMode) {
        // the shared texture replaced the synthetic source, release the old pipeline with the context
        if (m_syntheticInitialized) {
            releasePlanes();
            destroySyntheticSource();
            m_syntheticInitialized = false;
        }
        if (!impl.pendingHandle) {
            if (!impl.externalPaintWaitLogged) {
                impl.externalPaintWaitLogged = true;
                externalSourceLog("external paint waiting for first handle\n");
            }
            return;
        }
        // the writer alternates two textures now, so a handle change is normal traffic rather than a
        // rendition switch: openExternalTexture swaps in the slot that is already open and only creates a
        // twin when the frame size really changes.
        if ((!impl.externalTexture || impl.pendingHandle != impl.openHandle) && !impl.externalOwned) {
            if (!openExternalTexture()) {
                ++impl.openFailures;
                // a dead shared texture used to look exactly like a frozen video: the last good frame stayed on
                // screen and nothing said why. an open that fails is not itself proof of death, because a handle
                // can go stale between the announce and the open, so a few attempts are allowed; after that the
                // texture is dead and the layer paints a marker rather than the last frame.
                if (impl.openFailures >= 3 && !impl.deadTexture) {
                    impl.deadTexture = true;
                    externalSourceLog("DEAD TEXTURE: %u consecutive open failures handle=%llu size=%dx%d, painting a marker\n",
                        impl.openFailures, static_cast<unsigned long long>(impl.pendingHandle), impl.pendingSize.width(), impl.pendingSize.height());
                }
                // opens are retried on the next paint, including before the first frame: latching m_failed here
                // was what made a broken handoff a black layer with no face at all.
                if (impl.openFailures == 1)
                    externalSourceLog("openExternalTexture failed, retrying on the next paint\n");
                return;
            }
            if (impl.openFailures || impl.deadTexture) {
                externalSourceLog("DEAD TEXTURE recovered after %u failures handle=%llu\n",
                    impl.openFailures, static_cast<unsigned long long>(impl.openHandle));
                impl.openFailures = 0;
                impl.deadTexture = false;
            }
        }

        if (m_credit && impl.creditPending && impl.copyQuery) {
            // D3D11_QUERY_EVENT answers a BOOL, not a UINT64: asking for eight bytes is E_INVALIDARG forever and
            // the credit sat at zero while the picture played perfectly, which is why this is spelled out.
            BOOL finished = FALSE;
            // same rule as the writer side: flags 0 blocks, and this runs on the paint thread, so a gpu that
            // stops answering would stop the compositor with no log line at all.
            if (impl.context->GetData(impl.copyQuery, &finished, sizeof(finished), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                m_credit->store(impl.pendingCreditSequence, std::memory_order_relaxed);
                impl.creditPending = false;
            }
        }
        impl.externalPaintCount++;
        ++impl.paintsSinceTwinRecreate;
        auto copyStart = MonotonicTime::now();
        HRESULT acquireResult = S_OK;
        bool handoff = true;
        double holdMs = 0;
        double releaseMs = 0;
        double uploadMs = 0;
        double unlockMs = 0;
        double bindMs = 0;
        // matches WEBKIT_BRIDGE_NO_MUTEX in the player, for measuring how much of the stall is the mutex.
        // the ring handoff in the sink takes no lock, so the compositor takes none either: no acquire and no
        // release means nothing here can wait for the gpu, which is what held the streaming thread before.
        static const bool mutexFree = !getenv("WEBKIT_BRIDGE_KEYED_MUTEX");
        if (impl.externalMutex && !mutexFree) {
            acquireResult = impl.externalMutex->AcquireSync(1, 0);
            handoff = acquireResult == S_OK;
            if (handoff)
                ++impl.externalAcquireCount;
            if (!handoff && (impl.externalMissCount < 4 || !(impl.externalMissCount % 240)))
                externalSourceLog("compositor acquire miss hr=0x%08lx count=%u\n", static_cast<unsigned long>(acquireResult), impl.externalMissCount);
        }
        if (!handoff) {
            impl.externalMissCount++;
            // a keyed mutex can be left held by this device when a release lands after the queue it was
            // ordered behind. taking key 1 and releasing key 0 hands it back without involving the writer,
            // and it costs at most one frame. if the writer holds it instead, the acquire fails and we learn
            // that too, which is the difference between a lost release and a lost wakeup.
            if (impl.externalMutex && !(impl.externalMissCount % 30)) {
                HRESULT drainResult = impl.externalMutex->AcquireSync(1, 0);
                if (drainResult == S_OK) {
                    impl.externalMutex->ReleaseSync(0);
                    externalSourceLog("drained the mutex after %u misses\n", impl.externalMissCount);
                } else if (!(impl.externalMissCount % 300)) {
                    externalSourceLog("drain refused hr=0x%08lx after %u misses mutex=%p handle=%llu open=%llu pending=%llu\n", static_cast<unsigned long>(drainResult), impl.externalMissCount, (void*)impl.externalMutex, static_cast<unsigned long long>(impl.openHandle), static_cast<unsigned long long>(impl.openHandle), static_cast<unsigned long long>(impl.pendingHandle));
                }
            }
            // a shared handle names a texture, it is not an identity: the runtime hands the same value to a
            // texture created after the one this process opened was released. the stale resource then sits at
            // key 0 while the writer sits at key 1, both time out forever, and the picture freezes with a
            // healthy device. one open by handle is the repair, so do it when misses persist while a frame is
            // waiting rather than waiting for an outside repaint that will never come.
            if (!impl.haveFirstMiss) {
                impl.haveFirstMiss = true;
                impl.firstMissTime = MonotonicTime::now();
            }
            // do not wait for a new sequence: the writer is stuck on its own acquire, so the sequence stops
            // moving at the moment the resource goes stale. one repair every two seconds while the layer has
            // already shown a frame, which is also what keeps a paused page from opening a texture repeatedly.
            static constexpr auto reopenCooldown = 2_s;
            // WEBKIT_LAYER_REOPEN_MS forces the repair on a healthy stream so the reopen itself can be
            // watched: playback has to survive it, otherwise the repair is worse than the wedge.
            // off by default: it has not been shown to fire in the observed wedges, so the default path stays
            // the one that was measured. setting it arms the repair for the next bisect.
            static const auto reopenThreshold = [] {
                auto* value = getenv("WEBKIT_LAYER_REOPEN_MS");
                return value ? Seconds::fromMilliseconds(atoi(value)) : 0_s;
            }();
            if (reopenThreshold > 0_s && MonotonicTime::now() - impl.firstMissTime > reopenThreshold && m_copyCount
                && (impl.lastReopenTime.isNaN() || MonotonicTime::now() - impl.lastReopenTime > reopenCooldown)) {
                impl.haveFirstMiss = false;
                impl.lastReopenTime = MonotonicTime::now();
                impl.externalReopenCount++;
                externalSourceLog("reopening external texture after misses=%u reopen=%u seq=%u painted=%u handle=%llu\n",
                    impl.externalMissCount, impl.externalReopenCount, impl.externalSequence, impl.lastPaintedSequence,
                    static_cast<unsigned long long>(impl.pendingHandle));
                releasePlanes();
                releaseExternalTexture();
            }
            // the web process cannot tell the compositor that a frame is waiting, it only asks for a
            // display on a successful push, so one miss used to stall the stream until something else
            // repainted the page. keep pulling while there is a frame we have not shown yet.
            if (impl.externalSequence != impl.lastPaintedSequence) {
                if (auto* layerClient = client())
                    layerClient->setPlatformLayerNeedsDisplay();
            }
        }
        if (handoff) {
            impl.haveFirstMiss = false;
            auto a = MonotonicTime::now();
            auto holdStart = a;
            releasePlanes();
            auto b = MonotonicTime::now();
            impl.context->CopySubresourceRegion(impl.twin, 0, 0, 0, 0, impl.externalTexture, 0, nullptr);
            impl.context->Flush();
            // the copy returns void, so a device that is gone has to be asked for its reason. one paint in sixty is a
            // driver call a second at video rate, and a lost device answers the same code forever, so asking rarely
            // costs nothing. the injected branch stands in for the detection alone, because a real removal is a
            // driver event that cannot be scheduled; the line says injected so no run mistakes it for one.
            static const bool forceLoss = getenv("WEBKIT_WC_FORCE_DEVICE_LOSS");
            if (impl.device && (forceLoss || !(++impl.deviceChecks % 60))) {
                HRESULT reason = forceLoss ? DXGI_ERROR_DEVICE_HUNG : impl.device->GetDeviceRemovedReason();
                if (FAILED(reason)) {
                    impl.compositorDeviceLost = true;
                    externalSourceLog("DEVICE LOST on the compositor device reason=0x%08lx copies=%u seq=%u%s, angle owns that device so this process paints the marker\n",
                        static_cast<unsigned long>(reason), m_copyCount, impl.externalSequence,
                        forceLoss ? " (injected by WEBKIT_WC_FORCE_DEVICE_LOSS, the detection itself is not exercised)" : "");
                    releasePlanes();
                    return;
                }
            }
            // a layer painted as flat green is a sampled texture of zeros, and the question that decides the fix is
            // which of the two textures is zero: if the source the compositor opened has the picture, the copy is
            // broken; if the source is zero too, the compositor opened the wrong texture or the writer wrote zeros.
            // one pixel from each, once a second, only when asked.
            static const bool probe = getenv("WEBKIT_LAYER_PROBE");
            if (probe && !(m_copyCount % 60)) {
                auto readPixel = [&](ID3D11Texture2D* texture) -> int {
                    if (!texture)
                        return -1;
                    D3D11_TEXTURE2D_DESC desc { };
                    texture->GetDesc(&desc);
                    D3D11_TEXTURE2D_DESC staging = desc;
                    staging.Usage = D3D11_USAGE_STAGING;
                    staging.BindFlags = 0;
                    staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    staging.MiscFlags = 0;
                    staging.Width = 8;
                    staging.Height = 8;
                    ID3D11Texture2D* copy = nullptr;
                    if (FAILED(impl.device->CreateTexture2D(&staging, nullptr, &copy)) || !copy)
                        return -2;
                    D3D11_BOX box { };
                    box.left = 1000;
                    box.top = 1000;
                    box.front = 0;
                    box.right = 1008;
                    box.bottom = 1008;
                    box.back = 1;
                    impl.context->CopySubresourceRegion(copy, 0, 0, 0, 0, texture, 0, &box);
                    D3D11_MAPPED_SUBRESOURCE mapped { };
                    int value = -3;
                    if (SUCCEEDED(impl.context->Map(copy, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                        value = static_cast<int>(static_cast<unsigned char*>(mapped.pData)[0]);
                        impl.context->Unmap(copy, 0);
                    }
                    copy->Release();
                    return value;
                };
                externalSourceLog("probe seq=%u sourceY=%d twinY=%d\n", impl.externalSequence, readPixel(impl.externalTexture), readPixel(impl.twin));
            }
            auto c = MonotonicTime::now();
            if (impl.externalMutex && !mutexFree) {
                HRESULT readerReleaseResult = impl.externalMutex->ReleaseSync(0);
                ++impl.externalReleaseCount;
                if (FAILED(readerReleaseResult)) {
                    ++impl.externalReleaseFails;
                    externalSourceLog("compositor release failed hr=0x%08lx\n", static_cast<unsigned long>(readerReleaseResult));
                }
            }
            auto d = MonotonicTime::now();
            holdMs = (d - holdStart).milliseconds();
            if (!bindPlanes()) {
                m_failed = true;
                externalSourceLog("LATCHED m_failed after bindPlanes paint=%u copies=%u binds=%u\n", impl.externalPaintCount, m_copyCount, m_bindCount);
                externalSourceLog("external bindPlanes failed after copy\n");
                return;
            }
            auto e = MonotonicTime::now();
            releaseMs = (b - a).milliseconds();
            uploadMs = (c - b).milliseconds();
            unlockMs = (d - c).milliseconds();
            bindMs = (e - d).milliseconds();
            if (impl.externalPaintCount <= 6 || impl.paintsSinceTwinRecreate <= 8)
                externalSourceLog("paint %u post=%u acquire=%.2f release=%.2f copy=%.2f unlock=%.2f bind=%.2f twin=%ux%u\n", impl.externalPaintCount,
                    impl.paintsSinceTwinRecreate, (a - copyStart).milliseconds(), (b - a).milliseconds(), (c - b).milliseconds(),
                    (d - c).milliseconds(), (e - d).milliseconds(), impl.width, impl.height);
            // the reader holds the mutex across this copy, so a slow copy here starves the writer exactly the
            // way a lost release would, and the sampled line only prints every thirtieth paint.
            if (uploadMs > 20 || unlockMs > 20 || bindMs > 20 || releaseMs > 20)
                externalSourceLog("slow hold upload=%.1f unlock=%.1f release=%.1f bind=%.1f ms seq=%u\n",
                    uploadMs, unlockMs, releaseMs, bindMs, impl.externalSequence);
            auto copyDone = MonotonicTime::now();
            impl.copyTimes.append((copyDone - copyStart).milliseconds());
            if (impl.lastCopyTime) {
                auto gap = (copyDone - impl.lastCopyTime).milliseconds();
                ++impl.copyGapCount;
                ++impl.copyGapBins[std::min<size_t>(impl.copyGapBins.size() - 1, static_cast<size_t>(gap))];
                impl.copyGapMax = std::max(impl.copyGapMax, gap);
                if (impl.switchActive && impl.switchCopies) {
                    impl.switchMaxGap = std::max(impl.switchMaxGap, gap);
                }
                if (gap >= 25) {
                    ++impl.copyGapOver25;
                    // a gap is either the producer being late or this paint being late. the announce age and
                    // the skipped paint count tell the two apart without a second instrument.
                    auto announceAge = impl.lastAnnounceTime ? (copyDone - impl.lastAnnounceTime).milliseconds() : -1.0;
                    externalSourceLog("copy gap %.1f ms between seq=%u and seq=%u skipped=%u announceAge=%.1f ms copycount=%u\n",
                        gap, impl.lastPaintedSequence, impl.externalSequence, impl.externalMissCount - impl.lastCopyMissCount,
                        announceAge, m_copyCount);
                }
            }
            impl.lastCopyTime = copyDone;
            impl.lastCopyMissCount = impl.externalMissCount;
            impl.lastPaintedSequence = impl.externalSequence;
            if (impl.switchActive && ++impl.switchCopies >= 60) {
                auto elapsed = (copyDone - impl.switchStart).milliseconds();
                auto announced = impl.announceCount - impl.switchAnnounceStart;
                externalSourceLog("rendition switch held %dx%d copies=60 announces=%u in %.0f ms maxgap=%.1f (%.1f copies a second, kept up=%d)\n",
                    impl.switchSize.width(), impl.switchSize.height(), announced, elapsed, impl.switchMaxGap,
                    elapsed > 0 ? 60000.0 / elapsed : 0.0, announced && announced <= 62 ? 1 : 0);
                impl.switchActive = false;
            }
            // mark this copy so a later paint can ask whether the gpu finished it, and only then publish the
            // credit. relaxed is enough: the writer uses it to pick a slot it may write and synchronises nothing
            // else with it. one query is ever in flight, so a paint that arrives while the last one is still
            // running simply publishes nothing and the next one does.
            if (m_credit && !impl.creditPending) {
                if (!impl.copyQuery) {
                    D3D11_QUERY_DESC queryDesc { D3D11_QUERY_EVENT, 0 };
                    if (FAILED(impl.device->CreateQuery(&queryDesc, &impl.copyQuery)))
                        impl.copyQuery = nullptr;
                }
                if (impl.copyQuery) {
                    impl.context->End(impl.copyQuery);
                    impl.pendingCreditSequence = impl.externalSequence;
                    impl.creditPending = true;
                }
            }
            m_copyCount++;
            m_bindCount++;
        } else if (!impl.planesBound) {
            if (!bindPlanes()) {
                m_failed = true;
                externalSourceLog("external bindPlanes failed on first frame\n");
                return;
            }
            m_bindCount++;
        }
        if (!impl.planesBound) {
            externalSourceLog("external paint has no planes bound, skipping\n");
            return;
        }
        if (impl.externalPaintCount <= 5 || !(impl.externalPaintCount % 30))
            externalSourceLog("paint %u handoff=%d misses=%u copycount=%u hold=%.2f ms release=%.2f upload=%.2f unlock=%.2f bind=%.2f planes=%d seq=%u acq=%u rel=%u relFail=%u device=%p\n", impl.externalPaintCount,
                handoff ? 1 : 0, impl.externalMissCount, m_copyCount, holdMs, releaseMs, uploadMs, unlockMs, bindMs, impl.planesBound ? 1 : 0, impl.externalSequence, impl.externalAcquireCount, impl.externalReleaseCount, impl.externalReleaseFails, (void*)impl.device);
        auto copyTime = impl.copyTimes.isEmpty() ? 0.0 : impl.copyTimes.last();
        if (impl.copyTimes.size() >= 120) {
            auto copyTimes = impl.copyTimes;
            impl.copyTimes.clear();
            std::sort(copyTimes.begin(), copyTimes.end());
            auto at = [](Vector<double>& values, double p) {
                return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
            };
            auto gapAt = [&](double p) -> unsigned {
                if (!impl.copyGapCount)
                    return 0;
                unsigned target = static_cast<unsigned>(p * impl.copyGapCount);
                unsigned running = 0;
                for (unsigned bin = 0; bin < impl.copyGapBins.size(); ++bin) {
                    running += impl.copyGapBins[bin];
                    if (running > target)
                        return bin;
                }
                return impl.copyGapBins.size() - 1;
            };
            if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
                fprintf(file, "external frames=%u seq=%u copy p50=%.2f p99=%.2f | gap p50=%u p99=%u max=%.1f over25=%u/%u | keyedmutex=%s | reads-to-cpu=0\n",
                    m_copyCount, impl.externalSequence, at(copyTimes, 0.50), at(copyTimes, 0.99),
                    gapAt(0.50), gapAt(0.99), impl.copyGapMax, impl.copyGapOver25, impl.copyGapCount,
                    impl.externalMutex ? "yes" : "no");
                fclose(file);
            }
        }

        if (impl.finishInstrumentation)
            glFinish();

        std::array<GLuint, 2> textures { impl.textures[0], impl.textures[1] };
        WebCore::VideoColorimetry described { impl.colorimetry };
        auto frameMatrix = yuvToRGBMatrixFor(described);
        auto frameTransfer = described.transfer() == WebCore::VideoColorimetry::Transfer::Pq
            ? WebCore::TextureMapper::TransferFunction::Pq : WebCore::TextureMapper::TransferFunction::Bt709;
        textureMapper.drawTextureSemiPlanarYUV(textures, false, frameMatrix, { }, targetRect, modelViewMatrix, opacity, frameTransfer);
        return;
    }

    if (!syntheticSourceEnabled()) {
        if (!impl.externalPaintWaitLogged) {
            impl.externalPaintWaitLogged = true;
            externalSourceLog("no external frame yet, synthetic source off, painting nothing\n");
        }
        return;
    }

    if (!m_syntheticInitialized) {
        if (!ensureSyntheticSource()) {
            m_failed = true;
            return;
        }
        m_syntheticInitialized = true;
    }

    releasePlanes();
    auto copyStart = MonotonicTime::now();
    impl.context->CopySubresourceRegion(impl.twin, 0, 0, 0, 0, impl.source, impl.sourceSubresource, nullptr);
    impl.context->Flush();
    auto copyTime = (MonotonicTime::now() - copyStart).milliseconds();
    m_copyCount++;

    if (!bindPlanes()) {
        m_failed = true;
        impl.copyTimes.clear();
        impl.bindTimes.clear();
        return;
    }
    m_bindCount++;
    auto bindTime = (MonotonicTime::now() - copyStart).milliseconds() - copyTime;

    impl.copyTimes.append(copyTime);
    impl.bindTimes.append(bindTime);
    if (impl.finishInstrumentation) {
        glFinish();
        impl.copyGpuTimes.append((MonotonicTime::now() - copyStart).milliseconds() - copyTime);
    }
    if (impl.copyTimes.size() >= 120) {
        if (impl.finishInstrumentation && !impl.copyGpuTimes.isEmpty()) {
            auto copyGpu = impl.copyGpuTimes;
            auto drawGpu = impl.drawGpuTimes;
            impl.copyGpuTimes.clear();
            impl.drawGpuTimes.clear();
            std::sort(copyGpu.begin(), copyGpu.end());
            std::sort(drawGpu.begin(), drawGpu.end());
            auto sampleAt = [](Vector<double>& values, double p) {
                return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
            };
            if (FILE* file = diagnosticTraceFile("wc-video-layer-gpu")) {
                fprintf(file, "frames=%u copygpu p50=%.2f p99=%.2f | drawgpu p50=%.2f p99=%.2f | reads-to-cpu=0\n",
                    m_copyCount, sampleAt(copyGpu, 0.50), sampleAt(copyGpu, 0.99),
                    sampleAt(drawGpu, 0.50), sampleAt(drawGpu, 0.99));
                fclose(file);
            }
        }
        auto copyTimes = impl.copyTimes;
        auto bindTimes = impl.bindTimes;
        impl.copyTimes.clear();
        impl.bindTimes.clear();
        std::sort(copyTimes.begin(), copyTimes.end());
        std::sort(bindTimes.begin(), bindTimes.end());
        auto at = [](Vector<double>& values, double p) {
            return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
        };
        if (FILE* file = diagnosticTraceFile("wc-video-layer")) {
            fprintf(file, "frames=%u copy p50=%.2f p99=%.2f | bind p50=%.2f p99=%.2f | reads-to-cpu=0\n",
                m_copyCount,
                at(copyTimes, 0.50), at(copyTimes, 0.99),
                at(bindTimes, 0.50), at(bindTimes, 0.99));
            fclose(file);
        }
    }

    std::array<GLuint, 2> textures { impl.textures[0], impl.textures[1] };
    WebCore::VideoColorimetry described { impl.colorimetry };
    auto frameMatrix = yuvToRGBMatrixFor(described);
    auto frameTransfer = described.transfer() == WebCore::VideoColorimetry::Transfer::Pq
        ? WebCore::TextureMapper::TransferFunction::Pq : WebCore::TextureMapper::TransferFunction::Bt709;
    if (impl.finishInstrumentation) {
        auto drawStart = MonotonicTime::now();
        textureMapper.drawTextureSemiPlanarYUV(textures, false, frameMatrix, { }, targetRect, modelViewMatrix, opacity, frameTransfer);
        glFinish();
        impl.drawGpuTimes.append((MonotonicTime::now() - drawStart).milliseconds());
    } else
        textureMapper.drawTextureSemiPlanarYUV(textures, false, frameMatrix, { }, targetRect, modelViewMatrix, opacity, frameTransfer);
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
