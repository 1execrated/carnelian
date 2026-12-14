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

#pragma once

#if USE(GRAPHICS_LAYER_WC)

#include "IntSize.h"
#include "WCPlatformLayer.h"

namespace WebCore {

// the media side of the wc platform layer, the player pushes a shared d3d11 texture handle here and
// the compositor process samples it. the handle is produced by the sink in the web process after a
// gpu copy from the decoder texture into a keyed mutex protected texture.
// how a frame's samples have to be turned into rgb, carried beside the frame because the compositor process cannot ask
// the decoder and the page cannot tell it. measured on this port: the layer drew every frame through a hardcoded bt709
// matrix and a bt709 transfer, which is right for everything sdr and wrong for anything wide gamut or pq.
//
// packed into one word so it crosses the ipc without a new serialised type: bits 0..1 matrix, bits 2..3 transfer,
// bit 4 full range. the values are the ones the paint path switches on, not the gstreamer enums.
struct VideoColorimetry {
    enum class Matrix : uint8_t { Bt709 = 0, Bt2020NonConstantLuminance = 1, Smpte170m = 2 };
    enum class Transfer : uint8_t { Bt709 = 0, Pq = 1, Hlg = 2 };

    uint32_t bits { 0 };

    static constexpr uint32_t from(Matrix matrix, Transfer transfer, bool fullRange)
    {
        return (static_cast<uint32_t>(matrix) & 0x3) | ((static_cast<uint32_t>(transfer) & 0x3) << 2) | (fullRange ? 0x10 : 0);
    }
    constexpr Matrix matrix() const { return static_cast<Matrix>(bits & 0x3); }
    constexpr Transfer transfer() const { return static_cast<Transfer>((bits >> 2) & 0x3); }
    constexpr bool fullRange() const { return bits & 0x10; }
    constexpr const char* matrixName() const
    {
        switch (matrix()) {
        case Matrix::Bt709: return "bt709";
        case Matrix::Bt2020NonConstantLuminance: return "bt2020ncl";
        case Matrix::Smpte170m: return "smpte170m";
        }
        return "?";
    }
    constexpr const char* transferName() const
    {
        switch (transfer()) {
        case Transfer::Bt709: return "bt709";
        case Transfer::Pq: return "pq";
        case Transfer::Hlg: return "hlg";
        }
        return "?";
    }
};

class WCMediaPlatformLayer : public WCPlatformLayer {
public:
    virtual void updateVideoFrame(uint64_t sharedHandle, const IntSize&, uint32_t sequence, uint32_t colorimetry) = 0;

    // tier 2 seam, when the gpu process owns the shared texture it creates it and the web process only
    // opens the handle, which is the direction that survives an integrity boundary (see integrityprobe).
    virtual uint64_t ensureSharedTextureHandle(const IntSize&) { return 0; }
    virtual uint64_t sharedTextureHandle() const { return 0; }

    // the last frame sequence the compositor says it has copied for this layer. a writer that reads it can
    // pick a slot that is provably free instead of guessing from frame age, and zero means the compositor has
    // not copied anything yet, so the writer falls back to the age rule for the bootstrapping frames.
    virtual uint32_t paintedCredit() const { return 0; }
};

} // namespace WebCore

#endif // USE(GRAPHICS_LAYER_WC)
