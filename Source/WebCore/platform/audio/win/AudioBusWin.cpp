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

#if ENABLE(WEB_AUDIO)

#include "AudioBus.h"

namespace WebCore {

RefPtr<AudioBus> AudioBus::loadPlatformResource(StringView, float)
{
    // gtk and wpe carry the hrtf impulse responses in a gresource bundle, the win port has no
    // resource bundle yet. a null bus makes the hrtf panner fall back, everything else in web
    // audio (graphs, fft, analysis, media element audio) does not touch this.
    return nullptr;
}

} // namespace WebCore

#endif // ENABLE(WEB_AUDIO)
