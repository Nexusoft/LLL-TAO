#include <LLP/include/peer_tls.h>

#include <LLP/include/mining_tls.h>
#include <LLP/include/peer_tls_pins.h>
#include <LLP/include/port.h>
#include <LLP/types/tritium.h>
#include <Util/include/config.h>
#include <Util/include/debug.h>

#include <charconv>
#include <string_view>

namespace LLP
{
    namespace
    {
        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(nullptr, SSL_CTX_free);
        std::unique_ptr<PeerTLSPins> pins;
        std::string protocol;
        std::string alpn;
        uint16_t listenPort = 0;
        uint16_t dialPort = 0;
        bool required = false;

        bool ParsePort(std::string_view text, uint16_t& port)
        {
            if(text.empty())
                return false;
            unsigned number = 0;
            const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
            if(result.ec != std::errc{} || result.ptr != text.data() + text.size()
                || number == 0 || number > UINT16_MAX)
                return false;
            port = static_cast<uint16_t>(number);
            return true;
        }

        int VerifyCertificate(int verified, X509_STORE_CTX* store)
        {
            return verified || (X509_STORE_CTX_get_error_depth(store) == 0
                && X509_STORE_CTX_get_error(store) == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT);
        }

        int SelectProtocol(SSL*, const unsigned char** out, unsigned char* length,
                           const unsigned char* in, unsigned int size, void*)
        {
            unsigned char* selected = nullptr;
            if(SSL_select_next_proto(&selected, length,
                reinterpret_cast<const unsigned char*>(alpn.data()), alpn.size(), in, size)
                    != OPENSSL_NPN_NEGOTIATED)
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            *out = selected;
            return SSL_TLSEXT_ERR_OK;
        }

        bool HasProtocol(SSL* ssl)
        {
            if(!ssl || SSL_is_init_finished(ssl) != 1)
                return false;
            const unsigned char* selected = nullptr;
            unsigned int length = 0;
            SSL_get0_alpn_selected(ssl, &selected, &length);
            return length == protocol.size() && selected
                && std::memcmp(selected, protocol.data(), length) == 0;
        }
    }

    bool PeerTLS::Initialize()
    {
        const bool enabled = config::GetBoolArg("-p2ptls");
        required = config::GetBoolArg("-p2ptlsrequired");
        if(!enabled)
        {
            if(required || config::HasArg("-p2ptlsport") || config::HasArg("-p2ptlspeerport")
                || config::GetBoolArg("-p2ptlslocal"))
                return debug::error(FUNCTION, "P2P TLS settings require -p2ptls=1");
            return true;
        }

#ifdef _WIN32
        return debug::error(FUNCTION, "P2P TLS pilot requires POSIX identity storage");
#else
        if(config::fHybrid.load() || config::GetBoolArg("-private"))
            return debug::error(FUNCTION, "P2P TLS pilot supports mainnet and numbered testnets only");
        if(!required && config::GetBoolArg("-sslrequired"))
            return debug::error(FUNCTION, "Use -p2ptlsrequired=1 instead of -sslrequired with P2P TLS");
        const bool testnet = config::fTestNet.load();
        const int64_t testNumber = config::GetArg("-testnet", 0);
        if(testnet && (testNumber < 1 || testNumber > UINT16_MAX - TRITIUM_TESTNET_SSL_PORT + 1
            || testNumber > UINT16_MAX - TRITIUM_TESTNET_PORT + 1))
            return debug::error(FUNCTION, "Invalid P2P TLS testnet number");
        const std::string defaultPort = std::to_string(testnet
            ? TRITIUM_TESTNET_SSL_PORT + testNumber - 1 : TRITIUM_MAINNET_SSL_PORT);
        if(!ParsePort(config::GetArg("-p2ptlsport", defaultPort), listenPort)
            || !ParsePort(config::GetArg("-p2ptlspeerport", defaultPort), dialPort)
            || listenPort == GetDefaultPort())
            return debug::error(FUNCTION, "Invalid P2P TLS ports (listener must differ from the legacy port)");

        protocol = testnet ? "nexus-tritium/1/testnet-" + std::to_string(testNumber)
                           : "nexus-tritium/1/mainnet";
        alpn = static_cast<char>(protocol.size()) + protocol;

        const auto directory = std::filesystem::path(config::GetDataDir()) / "p2p-tls";
        if(::mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST)
            return debug::error(FUNCTION, "Cannot create P2P TLS identity directory: ", std::strerror(errno));
        auto store = std::make_unique<PeerTLSPins>(directory);
        std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> candidate(SSL_CTX_new(TLS_method()), SSL_CTX_free);
        if(!candidate || SSL_CTX_set_min_proto_version(candidate.get(), TLS1_2_VERSION) != 1
            || !ConfigureMiningTLSCiphers(candidate.get()))
            return debug::error(FUNCTION, "Cannot configure the P2P TLS context");
        std::string error;
        if(!store->InitializeIdentity(candidate.get(), error))
            return debug::error(FUNCTION, error);
        SSL_CTX_set_verify(candidate.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, VerifyCertificate);
        SSL_CTX_set_session_cache_mode(candidate.get(), SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(candidate.get(), SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION);
        SSL_CTX_set_alpn_select_cb(candidate.get(), SelectProtocol, nullptr);
        context = std::move(candidate);
        pins = std::move(store);
        debug::log(0, "P2P TLS pilot: ", required ? "TLS required" : "legacy inbound permitted",
            "; TLS listener port ", listenPort, ", default TLS destination port ", dialPort);
        return true;
#endif
    }

    void PeerTLS::Shutdown()
    {
        pins.reset();
        context.reset();
    }

    SSL_CTX* PeerTLS::Context() { return context.get(); }
    bool PeerTLS::Required() { return required; }
    uint16_t PeerTLS::ListenPort() { return listenPort; }

    BaseAddress PeerTLS::Resolve(const std::string& endpoint, bool lookup, std::string& host)
    {
        uint16_t port = dialPort;
        host = endpoint;
        if(endpoint.find('\0') != std::string::npos)
            return BaseAddress();
        if(!endpoint.empty() && endpoint.front() == '[')
        {
            const auto end = endpoint.find(']');
            if(end == std::string::npos || (end + 1 < endpoint.size()
                && (endpoint[end + 1] != ':' || !ParsePort(std::string_view(endpoint).substr(end + 2), port))))
                return BaseAddress();
            host = endpoint.substr(1, end - 1);
        }
        else
        {
            const auto colon = endpoint.find(':');
            if(colon != std::string::npos && colon == endpoint.rfind(':'))
            {
                if(!ParsePort(std::string_view(endpoint).substr(colon + 1), port))
                    return BaseAddress();
                host = endpoint.substr(0, colon);
            }
        }

        BaseAddress address(host, port, lookup);
        if(!address.IsValid())
            return address;

        in_addr ipv4{};
        in6_addr ipv6{};
        if(inet_pton(AF_INET, host.c_str(), &ipv4) == 1 || inet_pton(AF_INET6, host.c_str(), &ipv6) == 1)
            host = address.ToStringIP();
        else
        {
            if(!host.empty() && host.back() == '.')
                host.pop_back();
            for(char& c : host)
                if(c >= 'A' && c <= 'Z')
                    c += 'a' - 'A';
        }
        return address;
    }

    bool PeerTLS::Connect(TritiumNode& node, const BaseAddress& destination, const std::string& host)
    {
        if(!context || host.empty())
            return debug::error(FUNCTION, "Missing P2P TLS context or logical endpoint");

        node.SetSSL(true, context.get());
        if(!node.pSSL || SSL_set_alpn_protos(node.pSSL,
            reinterpret_cast<const unsigned char*>(alpn.data()), alpn.size()) != 0)
            return debug::error(FUNCTION, "Cannot configure outgoing P2P TLS handshake");
        if(!node.Connect(destination))
            return false;
        if(!HasProtocol(node.pSSL))
        {
            node.Disconnect();
            return debug::error(FUNCTION, "Peer did not negotiate the Tritium TLS protocol: ", destination.ToString());
        }

        const std::string key = protocol + "|" + std::to_string(destination.GetPort()) + "|" + host;
        std::string error;
        const auto result = pins->VerifyAndPin(node.pSSL, key, error);
        if(result == PeerPinResult::FirstContact)
            debug::log(0, "P2P TLS pinned first contact: ", key);
        else if(result != PeerPinResult::Verified)
        {
            node.Disconnect();
            return debug::error(FUNCTION, "P2P TLS rejected ", key, ": ", error);
        }
        return true;
    }

    bool PeerTLS::Accept(const Socket& socket, bool tlsListener)
    {
        if(!Enabled())
            return true;
        // A remote source IP/port cannot identify a legacy service endpoint.
        if(!tlsListener)
            return !required;
        return HasProtocol(socket.pSSL);
    }
}
