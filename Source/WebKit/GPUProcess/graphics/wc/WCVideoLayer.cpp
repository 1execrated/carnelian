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
#include "WCVideoLayer.h"

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)

// the d3d11 device helpers and the context injection are still behind gstreamer's unstable api flag
#define GST_USE_UNSTABLE_API 1

#include <WebCore/TextureMapper.h>
#include <WebCore/TextureMapperGLHeaders.h>
#include <d3d11.h>
#include <gst/app/gstappsink.h>
#include <gst/d3d11/gstd3d11.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <wtf/MonotonicTime.h>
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

// bt709 limited range, matching the 1.164 / 1.7927 / 2.1124 coefficients the spike used. the
// texture mapper shader does vec4(y, u, v, 1) * matrix, so the rows below are the y, u, v and
// offset contributions to r, g and b in that order.
static const std::array<GLfloat, 16> bt709YUVToRGBMatrix {
    1.164383f, 1.164383f, 1.164383f, 0.0f,
    0.0f, -0.213249f, 2.112402f, 0.0f,
    1.792741f, -0.532909f, 0.0f, 0.0f,
    -0.9694358f, 0.3000137f, -1.1292663f, 1.0f,
};

struct WCVideoLayer::Impl {
    EGLDisplay display { EGL_NO_DISPLAY };
    EGLConfig config { nullptr };
    EGLSurface surfaces[2] { EGL_NO_SURFACE, EGL_NO_SURFACE };
    GLuint textures[2] { 0, 0 };
    bool planesBound { false };
    bool bindOnce { false };

    ID3D11Device* device { nullptr };
    ID3D11DeviceContext* context { nullptr };
    ID3D11Texture2D* source { nullptr };
    ID3D11Texture2D* twin { nullptr };
    uint32_t sourceSubresource { 0 };
    uint32_t width { 0 };
    uint32_t height { 0 };

    GstD3D11Device* gstDevice { nullptr };
    GstElement* pipeline { nullptr };
    GstElement* sink { nullptr };
    Vector<GstSample*> heldSamples;

    PFNEGLCREATEPBUFFERFROMCLIENTBUFFERPROC_LOCAL createPbuffer { nullptr };
    Vector<double> copyTimes;
    Vector<double> bindTimes;
    Vector<double> copyGpuTimes;
    Vector<double> drawGpuTimes;
    bool finishInstrumentation { false };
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
    if (impl.twin)
        impl.twin->Release();
    if (impl.context)
        impl.context->Release();
}

bool WCVideoLayer::ensureInitialized()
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

    impl.bindOnce = getenv("WEBKIT_STAGE2_BIND_ONCE");
    impl.finishInstrumentation = getenv("WEBKIT_STAGE2_LAYER_FINISH");

    if (!gst_is_initialized())
        gst_init(nullptr, nullptr);

    impl.gstDevice = gst_d3d11_device_new_wrapped(impl.device);
    if (!impl.gstDevice) {
        WTFLogAlways("WCVideoLayer: gstreamer refused angle's d3d11 device");
        return false;
    }

    const char* clip = getenv("WEBKIT_STAGE2_TEXTURE_CLIP");
    if (!clip)
        clip = "M:/logs/test4k60.mp4";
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
    if (!resource)
        return false;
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

    ID3D11Device* sourceDevice = nullptr;
    impl.source->GetDevice(&sourceDevice);
    bool sameDevice = sourceDevice == impl.device;
    if (sourceDevice)
        sourceDevice->Release();
    if (!sameDevice)
        WTFLogAlways("WCVideoLayer: warning, the decoder texture is not on angle's device, this is a copy path");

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

    impl.device->GetImmediateContext(&impl.context);
    if (!impl.context)
        return false;

    WTFLogAlways("WCVideoLayer: %ux%u nv12, decoder on angle's device %s, twin and %zu held frames ready",
        impl.width, impl.height, sameDevice ? "yes" : "no", impl.heldSamples.size());
    return true;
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

bool WCVideoLayer::bindPlanes()
{
    auto& impl = *m_impl;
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
    return true;
}

void WCVideoLayer::paintToTextureMapper(WebCore::TextureMapper& textureMapper, const WebCore::FloatRect& targetRect, const WebCore::TransformationMatrix& modelViewMatrix, float opacity)
{
    if (m_failed)
        return;

    if (!m_initialized) {
        if (!ensureInitialized()) {
            m_failed = true;
            return;
        }
        m_initialized = true;
    }

    auto& impl = *m_impl;
    auto copyStart = MonotonicTime::now();
    bool bindOnce = impl.bindOnce;

    if (bindOnce && impl.planesBound) {
        // the twin is already bound as two gl textures, the copy below goes to the same d3d11
        // resource and both the copy and the draw are queued on angle's device, so ordering holds
        impl.context->CopySubresourceRegion(impl.twin, 0, 0, 0, 0, impl.source, impl.sourceSubresource, nullptr);
        impl.context->Flush();
    } else {
        releasePlanes();
        impl.context->CopySubresourceRegion(impl.twin, 0, 0, 0, 0, impl.source, impl.sourceSubresource, nullptr);
        impl.context->Flush();
    }
    auto copyTime = (MonotonicTime::now() - copyStart).milliseconds();
    m_copyCount++;

    if (!bindOnce || !impl.planesBound) {
        if (!bindPlanes()) {
            m_failed = true;
            m_impl->copyTimes.clear();
            m_impl->bindTimes.clear();
            return;
        }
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
            if (FILE* file = fopen("M:/logs/wc-video-layer-gpu.txt", "a")) {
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
        if (FILE* file = fopen("M:/logs/wc-video-layer.txt", "a")) {
            fprintf(file, "frames=%u copy p50=%.2f p99=%.2f | bind p50=%.2f p99=%.2f | reads-to-cpu=0\n",
                m_copyCount,
                at(copyTimes, 0.50), at(copyTimes, 0.99),
                at(bindTimes, 0.50), at(bindTimes, 0.99));
            fclose(file);
        }
    }

    std::array<GLuint, 2> textures { impl.textures[0], impl.textures[1] };
    if (impl.finishInstrumentation) {
        auto drawStart = MonotonicTime::now();
        textureMapper.drawTextureSemiPlanarYUV(textures, false, bt709YUVToRGBMatrix, { }, targetRect, modelViewMatrix, opacity, WebCore::TextureMapper::TransferFunction::Bt709);
        glFinish();
        impl.drawGpuTimes.append((MonotonicTime::now() - drawStart).milliseconds());
    } else
        textureMapper.drawTextureSemiPlanarYUV(textures, false, bt709YUVToRGBMatrix, { }, targetRect, modelViewMatrix, opacity, WebCore::TextureMapper::TransferFunction::Bt709);
}

} // namespace WebKit

#endif // USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
