/*
 * Copyright (C) 2018 Sony Interactive Entertainment Inc.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "UserAgent.h"

#include "SystemInfo.h"
#include <wtf/text/MakeString.h>

namespace WebCore {

String standardUserAgent(const String& applicationName, const String& applicationVersion)
{
    // the ua used to end at "(KHTML, like Gecko)" with no Version and no Safari token, which is not a ua any
    // browser ships and which youtube answers with a sign in wall instead of a player: measured 2026.12.13, the
    // watch page loads, the player iframes accounts.google.com/ServiceLogin and the video never starts. the
    // tokens are added the way safari spells them, and an env override stays available for a/b testing what a
    // site does with a different one.
    static const String overrideUA = [] {
        auto* value = getenv("WEBKIT_USER_AGENT");
        return value ? String::fromUTF8(value) : emptyString();
    }();
    if (!overrideUA.isEmpty())
        return overrideUA;
    auto version = applicationName.isEmpty() ? emptyString() : applicationVersion;
    return makeString("Mozilla/5.0 ("_s, windowsVersionForUAString(), ") AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15"_s,
        applicationName.isEmpty() ? ""_s : " "_s, applicationName, version.isEmpty() ? ""_s : "/"_s, version);
}

} // namespace WebCore
