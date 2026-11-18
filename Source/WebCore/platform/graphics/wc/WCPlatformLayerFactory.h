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

#include <wtf/ExportMacros.h>

namespace WebCore {

class WCPlatformLayer;

// the accelerated media layer lives in webkit, where the gpu process connection is, while the media
// player lives in webcore. the web process installs this factory once at startup, and the player asks
// for a platform layer only when the stage 2 texture path is enabled.
using WCPlatformLayerFactory = WCPlatformLayer* (*)();

WEBCORE_EXPORT void setWCPlatformLayerFactory(WCPlatformLayerFactory);
WEBCORE_EXPORT WCPlatformLayer* createWCPlatformLayer();

} // namespace WebCore

#endif // USE(GRAPHICS_LAYER_WC)
