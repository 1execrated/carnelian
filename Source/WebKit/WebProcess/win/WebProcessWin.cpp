/*
 * Copyright (C) 2017 Sony Interactive Entertainment Inc.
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
#include "WebProcess.h"

#include "WebProcessProxyMessages.h"
#include <WebCore/SharedBuffer.h>
#include <wtf/win/Win32Handle.h>

#if OS(WINDOWS)
#include <windows.h>
#endif

#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
#include "WCVideoLayerProxy.h"
#include <WebCore/WCPlatformLayerFactory.h>
#endif

namespace WebKit {

void WebProcess::platformInitializeWebProcess(WebProcessCreationParameters&)
{
}

#if OS(WINDOWS)
// Is this process actually inside an appcontainer? The token says so, and only that case needs the broker: a
// normal web process creates its own connection pairs and must not pay a round trip for every one of them.
static bool processIsInAppContainer()
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD isAppContainer = 0;
    DWORD returned = 0;
    bool result = ::GetTokenInformation(token, TokenIsAppContainer, &isAppContainer, sizeof(isAppContainer), &returned) && isAppContainer;
    ::CloseHandle(token);
    return result;
}
#endif

void WebProcess::platformInitializeProcess(const AuxiliaryProcessInitializationParameters&)
{
#if OS(WINDOWS)
    // A container cannot create a named pipe (error 5, findings.md "the wall the sandbox actually hits"), so
    // every pair this process would have created itself is asked for over the connection to the ui process, which
    // creates it and pushes both ends back. Anything that goes wrong falls back to creating the pair locally,
    // which is what a normal web process does anyway.
    if (processIsInAppContainer()) {
        IPC::Connection::setConnectionPairProvider([this]() -> std::optional<IPC::Connection::ConnectionIdentifierPair> {
            RefPtr connection = parentProcessConnection();
            if (!connection)
                return std::nullopt;
            auto sendResult = connection->sendSync(Messages::WebProcessProxy::CreateConnectionPair(), 0);
            if (!sendResult.succeeded())
                return std::nullopt;
            auto [server, client] = sendResult.takeReply();
            if (!server || !client)
                return std::nullopt;
            return IPC::Connection::ConnectionIdentifierPair {
                IPC::Connection::Identifier { server->leak() },
                WTF::move(*client)
            };
        });
    }
#endif
#if USE(GRAPHICS_LAYER_WC) && USE(GSTREAMER)
    // the media player lives in webcore but the accelerated video layer needs webkit's gpu process
    // connection, so the player creates its platform layer through this factory.
    WebCore::setWCMediaPlatformLayerFactory([]() -> WebCore::WCMediaPlatformLayer* {
        return new WCVideoLayerProxy();
    });
#endif
}

void WebProcess::platformSetWebsiteDataStoreParameters(WebProcessDataStoreParameters&&)
{
}

void WebProcess::platformTerminate()
{
}

void WebProcess::platformSetCacheModel(CacheModel)
{
}

void WebProcess::grantAccessToAssetServices(Vector<WebKit::SandboxExtension::Handle>&&)
{
}

void WebProcess::revokeAccessToAssetServices()
{
}

void WebProcess::switchFromStaticFontRegistryToUserFontRegistry(Vector<WebKit::SandboxExtension::Handle>&&)
{
}

} // namespace WebKit
