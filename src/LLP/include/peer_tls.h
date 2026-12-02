#pragma once

#include <LLP/include/network.h>
#include <cstdint>
#include <string>

namespace LLP
{
    class BaseAddress;
    class Socket;
    class TritiumNode;

    class PeerTLS
    {
    public:
        static bool Initialize();
        static void Shutdown();
        static SSL_CTX* Context();
        static bool Enabled() { return Context() != nullptr; }
        static bool Required();
        static uint16_t ListenPort();

        static BaseAddress Resolve(const std::string& endpoint, bool lookup, std::string& host);
        static bool Connect(TritiumNode& node, const BaseAddress& destination, const std::string& host);
        static bool Accept(const Socket& socket, bool tlsListener);
    };
}
