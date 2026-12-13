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
class WCMediaPlatformLayer : public WCPlatformLayer {
public:
    virtual void updateVideoFrame(uint64_t sharedHandle, const IntSize&, uint32_t sequence) = 0;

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
