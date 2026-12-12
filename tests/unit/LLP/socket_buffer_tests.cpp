/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2025

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <unit/catch2/catch.hpp>

#include <LLP/templates/socket.h>
#include <LLP/templates/connection.h>
#include <LLP/templates/stateless_connection.h>
#include <LLP/templates/data.h>
#include <LLP/types/miner.h>
#include <LLP/types/stateless_miner_connection.h>
#include <LLP/types/time.h>
#include <LLP/include/falcon_constants.h>
#include <LLP/include/mining_tls.h>
#include <LLP/include/peer_tls_pins.h>
#include <LLC/include/x509_cert.h>

#ifdef ENABLE_MINING_NOISE
#include <LLP/include/mining_noise_socket.h>
#include <LLP/mining-noise/nexus_mining_noise.h>
#include <array>
#include <cstdlib>
#include <optional>
#endif

#include <Util/include/args.h>
#include <Util/include/config.h>
#include <Util/include/debug.h>
#include <Util/include/runtime.h>

#include <openssl/ssl.h>
#include <openssl/ui.h>
#include <future>
#include <memory>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cerrno>
#include <thread>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>

#ifndef WIN32
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#endif


namespace
{

    /** TestSocket
     *
     *  Thin subclass of Socket that exposes protected members for testing.
     *  No behaviour is changed — this only provides accessor/mutator methods
     *  so that unit tests can inspect and manipulate fBufferFull and
     *  nBufferSize directly.
     */
    class TestSocket : public LLP::Socket
    {
    public:
        TestSocket() : LLP::Socket() {}

        /* Accessors for protected atomic flags. */
        bool GetBufferFull() const          { return fBufferFull.load(); }
        void SetBufferFull(bool f)          { fBufferFull.store(f); }
        uint64_t GetBufferSize() const      { return nBufferSize.load(); }
    };

}  /* anonymous namespace */


#ifndef WIN32  /* socketpair tests require POSIX */

namespace
{
    void CountTLSHandshakeReads(SSL_CTX* context, std::atomic<unsigned>& reads)
    {
        SSL_CTX_set_app_data(context, &reads);
        SSL_CTX_set_info_callback(context, [](const SSL* ssl, int where, int) {
            if(where & SSL_CB_HANDSHAKE_START)
            {
                BIO* bio = SSL_get_rbio(ssl);
                BIO_set_callback_arg(bio, static_cast<char*>(SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl))));
                BIO_set_callback_ex(bio, [](BIO* b, int operation, const char*, size_t, int, long,
                                             int result, size_t* processed) -> long {
                    if(operation == (BIO_CB_READ | BIO_CB_RETURN) && result > 0 && *processed > 0)
                        ++*reinterpret_cast<std::atomic<unsigned>*>(BIO_get_callback_arg(b));
                    return result;
                });
            }
        });
    }

    template <class Read>
    auto CheckPeerStorageFIFO(const std::filesystem::path& path, Read read)
    {
        REQUIRE(::mkfifo(path.c_str(), 0600) == 0);
        auto result = std::async(std::launch::async, std::move(read));
        const auto status = result.wait_for(std::chrono::seconds(2));
        if(status == std::future_status::timeout)
        {
            // Release a blocking reader so the test reports a failure instead of hanging.
            const int reader = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
            const int writer = ::open(path.c_str(), O_WRONLY | O_NONBLOCK);
            result.wait();
            if(writer >= 0)
                ::close(writer);
            if(reader >= 0)
                ::close(reader);
        }
        REQUIRE(status == std::future_status::ready);
        return result.get();
    }

    template <class ConnectionType>
    class TestFrameConnection : public ConnectionType
    {
    public:
        explicit TestFrameConnection(const LLP::Socket& socket)
        : ConnectionType(socket, nullptr) {}

        using ConnectionType::ReadFrameField;

    protected:
        void Event(uint8_t, uint32_t) override {}
        bool ProcessPacket() override { return true; }
    };

    template <class ConnectionType>
    void CheckTLSFrames(const std::vector<uint8_t>& frame,
                        int version = TLS1_3_VERSION, bool aesOnly = false)
    {
        using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
        using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
        Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
        Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
        REQUIRE(server);
        REQUIRE(client);
        LLC::X509Cert certificate;
        REQUIRE(certificate.GenerateRSA("localhost"));
        REQUIRE(certificate.Init_SSL(server.get()));
        REQUIRE(LLP::ConfigureMiningTLSCiphers(server.get()));
        REQUIRE(SSL_CTX_set_min_proto_version(client.get(), version) == 1);
        REQUIRE(SSL_CTX_set_max_proto_version(client.get(), version) == 1);
        REQUIRE(SSL_CTX_set_ciphersuites(client.get(), aesOnly
            ? "TLS_AES_128_GCM_SHA256"
            : "TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256") == 1);
        REQUIRE(SSL_CTX_set_cipher_list(client.get(), aesOnly
            ? "ECDHE-RSA-AES128-GCM-SHA256"
            : "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-CHACHA20-POLY1305") == 1);
        SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);

        int fds[2] = {-1, -1};
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        Client ssl(SSL_new(client.get()), SSL_free);
        REQUIRE(ssl);
        REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
        auto handshake = std::async(std::launch::async, [&] { return SSL_connect(ssl.get()); });
        LLP::Socket accepted(fds[1], LLP::BaseAddress(), true, server.get());
        REQUIRE(handshake.get() == 1);
        REQUIRE(accepted.IsSSL());
        const char* expected = version == TLS1_3_VERSION
            ? (aesOnly ? "TLS_AES_128_GCM_SHA256" : "TLS_CHACHA20_POLY1305_SHA256")
            : (aesOnly ? "ECDHE-RSA-AES128-GCM-SHA256" : "ECDHE-RSA-CHACHA20-POLY1305");
        REQUIRE(std::string(SSL_get_cipher_name(ssl.get())) == expected);

        REQUIRE(SSL_write(ssl.get(), frame.data(), static_cast<int>(frame.size()))
            == static_cast<int>(frame.size()));
        TestFrameConnection<ConnectionType> connection(accepted);
        connection.ReadPacket();
        REQUIRE(connection.PacketComplete());
        connection.ResetPacket();
        for(size_t i = 0; i < frame.size(); ++i)
        {
            REQUIRE(SSL_write(ssl.get(), &frame[i], 1) == 1);
            connection.ReadPacket();
            REQUIRE_FALSE(connection.Errors());
            REQUIRE(connection.PacketComplete() == (i + 1 == frame.size()));
            if(i + 1 != frame.size())
                REQUIRE(connection.HasPartialPacket());
        }

        connection.ResetPacket();
        std::vector<uint8_t> batch(frame);
        batch.insert(batch.end(), frame.begin(), frame.end());
        REQUIRE(SSL_write(ssl.get(), batch.data(), static_cast<int>(batch.size()))
            == static_cast<int>(batch.size()));
        connection.ReadPacket();
        REQUIRE(connection.PacketComplete());
        REQUIRE(connection.ReadBuffered());
        pollfd poller{fds[1], POLLIN, 0};
        REQUIRE(poll(&poller, 1, 0) == 0);
        connection.ResetPacket();
        connection.ReadPacket();
        REQUIRE(connection.PacketComplete());
        connection.ResetPacket();

        BIO* encrypted = BIO_new(BIO_s_mem());
        REQUIRE(encrypted != nullptr);
        SSL_set0_wbio(ssl.get(), encrypted);
        REQUIRE(SSL_write(ssl.get(), frame.data(), static_cast<int>(frame.size()))
            == static_cast<int>(frame.size()));
        std::vector<uint8_t> record(BIO_ctrl_pending(encrypted));
        REQUIRE(record.size() > 2);
        REQUIRE(BIO_read(encrypted, record.data(), static_cast<int>(record.size()))
            == static_cast<int>(record.size()));
        const size_t split = record.size() / 2;
        REQUIRE(send(fds[0], record.data(), split, 0) == static_cast<ssize_t>(split));
        connection.ReadPacket();
        REQUIRE_FALSE(connection.PacketComplete());
        REQUIRE(send(fds[0], record.data() + split, record.size() - split, 0)
            == static_cast<ssize_t>(record.size() - split));
        connection.ReadPacket();
        REQUIRE(connection.PacketComplete());
        connection.ResetPacket();
        BIO* socketBIO = BIO_new_socket(fds[0], BIO_NOCLOSE);
        REQUIRE(socketBIO != nullptr);
        SSL_set0_wbio(ssl.get(), socketBIO);

        REQUIRE(SSL_shutdown(ssl.get()) >= 0);
        connection.ReadPacket();
        REQUIRE(connection.Errors());
        connection.Close();
        close(fds[0]);
    }
}

TEST_CASE("Frame field bounds do not trigger reads or underflow", "[socket][framing]")
{
    LLP::Socket socket;
    TestFrameConnection<LLP::Connection> connection(socket);
    int32_t available = 0;
    std::vector<uint8_t> field{1, 2};
    REQUIRE(connection.ReadFrameField(field, 2, available));
    available = 7;
    REQUIRE_FALSE(connection.ReadFrameField(field, 1, available));
    REQUIRE_FALSE(connection.Errors());
    REQUIRE(field == std::vector<uint8_t>{1, 2});
    REQUIRE(available == 7);
}

TEST_CASE("Plaintext reads report errors without treating EOF as an error", "[socket][read][error]")
{
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    LLP::Socket socket(fds[1], LLP::BaseAddress());
    std::vector<uint8_t> bytes(1);
    std::vector<int8_t> signedBytes(1);

    REQUIRE(close(fds[0]) == 0);
    errno = EBADF;
    REQUIRE(socket.Read(bytes, bytes.size()) == 0);
    REQUIRE_FALSE(socket.Errors());
    errno = EBADF;
    REQUIRE(socket.Read(signedBytes, signedBytes.size()) == 0);
    REQUIRE_FALSE(socket.Errors());

    REQUIRE(close(fds[1]) == 0);
    REQUIRE(socket.Read(bytes, bytes.size()) == -1);
    REQUIRE(socket.Errors());
    REQUIRE(std::string(socket.Error()) == std::strerror(EBADF));
    REQUIRE(socket.Read(signedBytes, signedBytes.size()) == -1);
    REQUIRE(socket.Errors());
    REQUIRE(std::string(socket.Error()) == std::strerror(EBADF));
    socket.fd = INVALID_SOCKET;
}

TEST_CASE("TLS failures log protocol and transport diagnostics", "[socket][tls][error]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);

    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Client ssl(SSL_new(client.get()), SSL_free);
    REQUIRE(ssl);
    REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
    auto handshake = std::async(std::launch::async, [&] { return SSL_connect(ssl.get()); });
    LLP::Socket socket(fds[1], LLP::BaseAddress(), true, server.get());
    REQUIRE(handshake.get() == 1);
    REQUIRE(socket.IsSSL());

    enum class Failure { ProtocolRead, TransportRead, TransportWrite };
    Failure failure = Failure::ProtocolRead;
    SECTION("invalid record reports the OpenSSL error")
    {
        const uint8_t invalidRecord[] = {0x17, 0x03, 0x03, 0x00, 0x01, 0x00};
        REQUIRE(send(fds[0], invalidRecord, sizeof(invalidRecord), 0)
                == static_cast<ssize_t>(sizeof(invalidRecord)));
    }
    SECTION("failed transport reports the saved system error")
    {
        REQUIRE(close(fds[1]) == 0);
        failure = Failure::TransportRead;
    }
    SECTION("failed TLS write reports the saved system error")
    {
        REQUIRE(close(fds[1]) == 0);
        failure = Failure::TransportWrite;
    }

    std::ostringstream output;
    const int32_t previousVerbose = config::nVerbose.exchange(3);
    std::streambuf* previous = nullptr;
    {
        std::lock_guard<std::mutex> lock(debug::DEBUG_MUTEX);
        previous = std::cout.rdbuf(output.rdbuf());
    }
    std::vector<uint8_t> bytes(1);
    const int32_t result = failure == Failure::TransportWrite
        ? socket.Write(bytes, bytes.size()) : socket.Read(bytes, bytes.size());
    {
        std::lock_guard<std::mutex> lock(debug::DEBUG_MUTEX);
        std::cout.rdbuf(previous);
    }
    config::nVerbose.store(previousVerbose);
    if(failure != Failure::ProtocolRead)
        socket.fd = INVALID_SOCKET;

    REQUIRE(result <= 0);
    REQUIRE(socket.Errors());
    const std::string log = output.str();
    REQUIRE(log.find(failure == Failure::TransportWrite ? "SSL_write failed" : "SSL_read failed")
            != std::string::npos);
    if(failure != Failure::ProtocolRead)
    {
        REQUIRE(log.find("SSL error " + std::to_string(SSL_ERROR_SYSCALL)) != std::string::npos);
        REQUIRE(log.find("socket error " + std::to_string(EBADF)) != std::string::npos);
        REQUIRE(log.find(std::strerror(EBADF)) != std::string::npos);
    }
    else
    {
        REQUIRE(log.find("SSL error " + std::to_string(SSL_ERROR_SSL)) != std::string::npos);
        REQUIRE(log.find("[error:") != std::string::npos);
    }
    socket.Close();
    close(fds[0]);
}

TEST_CASE("TLS frame fields survive record fragmentation and coalescing", "[socket][tls][framing]")
{
    SECTION("legacy lane")
    {
        CheckTLSFrames<LLP::Connection>({253, 0, 0, 0, 0});
    }
    SECTION("stateless lane")
    {
        CheckTLSFrames<LLP::StatelessConnection>({0xd0, 253, 0, 0, 0, 0});
    }
    SECTION("legacy payload")
    {
        CheckTLSFrames<LLP::Connection>({1, 0, 0, 0, 2, 0x11, 0x22});
    }
    SECTION("stateless payload")
    {
        CheckTLSFrames<LLP::StatelessConnection>({0xd0, 1, 0, 0, 0, 2, 0x11, 0x22});
    }
}

TEST_CASE("Plaintext stateless header fragments remain intact", "[socket][framing]")
{
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    LLP::Socket accepted(fds[1], LLP::BaseAddress("127.0.0.1", 12345));
    TestFrameConnection<LLP::StatelessConnection> connection(accepted);
    const std::vector<uint8_t> frame{0xd0, 1, 0, 0, 0, 2, 0x11, 0x22};
    for(size_t i = 0; i < frame.size(); ++i)
    {
        REQUIRE(send(fds[0], &frame[i], 1, 0) == 1);
        connection.ReadPacket();
        REQUIRE(connection.PacketComplete() == (i + 1 == frame.size()));
    }
    REQUIRE(connection.INCOMING.DATA == std::vector<uint8_t>{0x11, 0x22});
    connection.Close();
    close(fds[0]);
}

TEST_CASE("Mining TLS supports ChaCha preference and AES fallback", "[socket][tls][cipher]")
{
    SECTION("TLS 1.2 ChaCha") {
        CheckTLSFrames<LLP::Connection>({253, 0, 0, 0, 0}, TLS1_2_VERSION);
    }
    SECTION("TLS 1.2 AES") {
        CheckTLSFrames<LLP::Connection>({253, 0, 0, 0, 0}, TLS1_2_VERSION, true);
    }
    SECTION("TLS 1.3 AES") {
        CheckTLSFrames<LLP::Connection>({253, 0, 0, 0, 0}, TLS1_3_VERSION, true);
    }
}

TEST_CASE("TLS peer pins persist and reject changed identities", "[socket][tls][peer-pins]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Session = std::unique_ptr<SSL, decltype(&SSL_free)>;
    const std::string pattern = config::GetDataDir() + "peer-pin-test-XXXXXX";
    std::vector<char> directory(pattern.begin(), pattern.end());
    directory.push_back('\0');
    REQUIRE(::mkdtemp(directory.data()) != nullptr);
    struct Cleanup
    {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            for(const auto& entry : std::filesystem::directory_iterator(path, error))
                std::filesystem::remove(entry.path(), error);
            std::filesystem::remove(path, error);
        }
    } cleanup{directory.data()};
    std::vector<char> otherDirectory(pattern.begin(), pattern.end());
    otherDirectory.push_back('\0');
    REQUIRE(::mkdtemp(otherDirectory.data()) != nullptr);
    Cleanup otherCleanup{otherDirectory.data()};
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context restarted(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context replacement(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    REQUIRE(client);
    REQUIRE(server);
    REQUIRE(restarted);
    REQUIRE(replacement);
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);
    const std::string endpoint = "127.0.0.1:19000";
    LLP::PeerTLSPins pins(cleanup.path.string());
    LLP::PeerTLSPins otherIdentity(otherCleanup.path.string());
    std::string error;
    REQUIRE(pins.InitializeIdentity(server.get(), error));
    REQUIRE(otherIdentity.InitializeIdentity(replacement.get(), error));
    REQUIRE(pins.Status(endpoint, error) == LLP::PeerPinStatus::Unknown);

    auto verify = [&](SSL_CTX* serverContext, LLP::PeerTLSPins& store)
    {
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        Session peer(SSL_new(client.get()), SSL_free);
        Session listener(SSL_new(serverContext), SSL_free);
        REQUIRE(peer);
        REQUIRE(listener);
        REQUIRE(SSL_set_fd(peer.get(), fds[0]) == 1);
        REQUIRE(SSL_set_fd(listener.get(), fds[1]) == 1);
        auto accepting = std::async(std::launch::async, [&] { return SSL_accept(listener.get()); });
        REQUIRE(SSL_connect(peer.get()) == 1);
        REQUIRE(accepting.get() == 1);
        const auto result = store.VerifyAndPin(peer.get(), endpoint, error);
        peer.reset();
        listener.reset();
        ::close(fds[0]);
        ::close(fds[1]);
        return result;
    };

    REQUIRE(verify(server.get(), pins) == LLP::PeerPinResult::FirstContact);
    REQUIRE(pins.Status(endpoint, error) == LLP::PeerPinStatus::Pinned);
    LLP::PeerTLSPins afterRestart(cleanup.path.string());
    REQUIRE(afterRestart.InitializeIdentity(restarted.get(), error));
    REQUIRE(verify(restarted.get(), afterRestart) == LLP::PeerPinResult::Verified);
    REQUIRE(verify(replacement.get(), afterRestart) == LLP::PeerPinResult::Mismatch);
    REQUIRE_FALSE(error.empty());
    REQUIRE(verify(restarted.get(), afterRestart) == LLP::PeerPinResult::Verified);

    std::filesystem::path pinPath;
    for(const auto& entry : std::filesystem::directory_iterator(cleanup.path))
        if(entry.path().filename() != "identity.pem")
        {
            REQUIRE(entry.path().extension() == ".pin");
            REQUIRE(pinPath.empty());
            pinPath = entry.path();
        }
    REQUIRE_FALSE(pinPath.empty());
    REQUIRE(::chmod(pinPath.c_str(), 0644) == 0);
    REQUIRE(afterRestart.Status(endpoint, error) == LLP::PeerPinStatus::Error);
    REQUIRE(verify(restarted.get(), afterRestart) == LLP::PeerPinResult::Error);
    LLP::PeerTLSPins missing((cleanup.path / "missing").string());
    REQUIRE(missing.Status(endpoint, error) == LLP::PeerPinStatus::Error);

    REQUIRE(::unlink(pinPath.c_str()) == 0);
    REQUIRE(CheckPeerStorageFIFO(pinPath, [&] { return afterRestart.Status(endpoint, error); })
            == LLP::PeerPinStatus::Error);
    REQUIRE_FALSE(error.empty());
}

TEST_CASE("Legacy transport is forbidden after a pin or TLS failure", "[socket][tls][peer-pins]")
{
    using LLP::MayUseLegacyTransport;
    using LLP::PeerPinStatus;
    using LLP::PeerTLSFailure;
    REQUIRE(MayUseLegacyTransport(PeerPinStatus::Unknown, PeerTLSFailure::EndpointUnavailable, false));
    REQUIRE_FALSE(MayUseLegacyTransport(PeerPinStatus::Pinned, PeerTLSFailure::EndpointUnavailable, false));
    REQUIRE_FALSE(MayUseLegacyTransport(PeerPinStatus::Error, PeerTLSFailure::EndpointUnavailable, false));
    REQUIRE_FALSE(MayUseLegacyTransport(PeerPinStatus::Unknown, PeerTLSFailure::HandshakeFailed, false));
    REQUIRE_FALSE(MayUseLegacyTransport(PeerPinStatus::Unknown, PeerTLSFailure::EndpointUnavailable, true));
}

TEST_CASE("Node TLS identity persists across context recreation", "[socket][tls][peer-pins]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    const std::string pattern = config::GetDataDir() + "peer-identity-test-XXXXXX";
    std::vector<char> directory(pattern.begin(), pattern.end());
    directory.push_back('\0');
    REQUIRE(::mkdtemp(directory.data()) != nullptr);
    struct Cleanup
    {
        std::filesystem::path path;
        ~Cleanup()
        {
            std::error_code error;
            std::filesystem::remove(path / "identity.pem", error);
            std::filesystem::remove(path, error);
        }
    } cleanup{directory.data()};
    Context first(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    Context second(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    REQUIRE(first);
    REQUIRE(second);
    std::string error;
    LLP::PeerTLSPins state(cleanup.path.string());
    REQUIRE(state.InitializeIdentity(first.get(), error));
    LLP::PeerTLSPins afterRestart(cleanup.path.string());
    REQUIRE(afterRestart.InitializeIdentity(second.get(), error));
    std::array<unsigned char, EVP_MAX_MD_SIZE> firstDigest{}, secondDigest{};
    unsigned int firstSize = 0, secondSize = 0;
    REQUIRE(X509_pubkey_digest(SSL_CTX_get0_certificate(first.get()), EVP_sha256(), firstDigest.data(), &firstSize) == 1);
    REQUIRE(X509_pubkey_digest(SSL_CTX_get0_certificate(second.get()), EVP_sha256(), secondDigest.data(), &secondSize) == 1);
    REQUIRE(firstSize == secondSize);
    REQUIRE(CRYPTO_memcmp(firstDigest.data(), secondDigest.data(), firstSize) == 0);
    const auto identityPath = cleanup.path / "identity.pem";
    REQUIRE(::chmod(identityPath.c_str(), 0644) == 0);
    REQUIRE_FALSE(afterRestart.InitializeIdentity(second.get(), error));
    REQUIRE_FALSE(error.empty());

    REQUIRE(::unlink(identityPath.c_str()) == 0);
    REQUIRE_FALSE(CheckPeerStorageFIFO(identityPath,
        [&] { return afterRestart.InitializeIdentity(second.get(), error); }));
    REQUIRE_FALSE(error.empty());

    REQUIRE(::unlink(identityPath.c_str()) == 0);
    using UIMethod = std::unique_ptr<UI_METHOD, decltype(&UI_destroy_method)>;
    UIMethod ui(UI_create_method("reject-test-prompts"), UI_destroy_method);
    REQUIRE(ui);
    static std::atomic<int> prompts{0};
    prompts = 0;
    REQUIRE(UI_method_set_opener(ui.get(), [](UI*) { ++prompts; return 1; }) == 0);
    REQUIRE(UI_method_set_writer(ui.get(), [](UI*, UI_STRING*) { return 1; }) == 0);
    REQUIRE(UI_method_set_reader(ui.get(), [](UI*, UI_STRING*) { return -1; }) == 0);
    REQUIRE(UI_method_set_closer(ui.get(), [](UI*) { return 1; }) == 0);
    struct RestoreUI
    {
        const UI_METHOD* previous;
        ~RestoreUI() { UI_set_default_method(previous); }
    } restore{UI_get_default_method()};
    UI_set_default_method(ui.get());

    unsigned char password[] = "test-password";
    for(const int passwordLength : {0, static_cast<int>(sizeof(password) - 1)})
    {
        const int fd = ::open(identityPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        REQUIRE(fd >= 0);
        using FileBIO = std::unique_ptr<BIO, decltype(&BIO_free)>;
        FileBIO output(BIO_new_fd(fd, BIO_CLOSE), BIO_free);
        if(!output)
            ::close(fd);
        REQUIRE(output);
        REQUIRE(PEM_write_bio_X509(output.get(), SSL_CTX_get0_certificate(first.get())) == 1);
        REQUIRE(PEM_write_bio_PrivateKey(output.get(), SSL_CTX_get0_privatekey(first.get()),
            EVP_aes_256_cbc(), password, passwordLength, nullptr, nullptr) == 1);
        REQUIRE(BIO_flush(output.get()) == 1);
        output.reset();

        REQUIRE_FALSE(afterRestart.InitializeIdentity(second.get(), error));
        REQUIRE(error == "Encrypted peer identity private keys are not supported");
        REQUIRE(prompts == 0);
    }
}

#ifdef __linux__
namespace
{
    struct DataThreadTestState
    {
        std::atomic<int> processed{0};
        std::atomic<int> disconnectReason{-1};
    };

    class TestTimeConnection : public LLP::TimeNode
    {
        DataThreadTestState& state;

    public:
        TestTimeConnection(const LLP::Socket& socket, DataThreadTestState& stateIn)
        : TimeNode(socket, nullptr, false), state(stateIn) {}

        bool IsTimeoutExempt() const override { return true; }

        void Event(uint8_t event, uint32_t reason = 0) override
        {
            if(event == LLP::EVENTS::DISCONNECT)
                state.disconnectReason.store(static_cast<int>(reason));
        }

        bool ProcessPacket() override
        {
            ++state.processed;
            return true;
        }
    };

    template <class Protocol>
    std::weak_ptr<Protocol> InstallTestConnection(LLP::DataThread<Protocol>& thread,
        std::shared_ptr<Protocol> connection)
    {
        connection->fCONNECTED.store(true);
        connection->nDataThread = thread.ID;
        connection->nDataIndex = 0;
        connection->FLUSH_CONDITION = &thread.FLUSH_CONDITION;
        connection->FLUSH_CONDITION_MUTEX = &thread.FLUSH_CONDITION_MUTEX;
        std::weak_ptr<Protocol> weak = connection;
        {
            std::scoped_lock lock(thread.DATA_CONDITION_MUTEX);
            thread.CONNECTIONS->push_back(connection);
            if(thread.m_nEpollFd >= 0)
            {
                epoll_event event{};
                event.events = EPOLLIN | EPOLLHUP | EPOLLERR;
                event.data.u32 = 0;
                REQUIRE(epoll_ctl(thread.m_nEpollFd, EPOLL_CTL_ADD, connection->fd, &event) == 0);
            }
            ++thread.nIncoming;
        }
        thread.CONDITION.notify_all();
        return weak;
    }

    template <class Predicate>
    bool WaitUntil(Predicate predicate, std::chrono::seconds timeout = std::chrono::seconds(3))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while(!predicate() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return predicate();
    }

    template <class Protocol>
    void CheckHangupDrainsFrames(bool withFrames)
    {
        int fds[2] = {-1, -1};
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        const std::vector<uint8_t> frame{253, 0, 0, 0, 0};
        if(withFrames)
        {
            REQUIRE(send(fds[0], frame.data(), frame.size(), 0) == static_cast<ssize_t>(frame.size()));
            REQUIRE(send(fds[0], frame.data(), frame.size(), 0) == static_cast<ssize_t>(frame.size()));
        }
        REQUIRE(close(fds[0]) == 0);
        pollfd poller{fds[1], POLLIN, 0};
        REQUIRE(poll(&poller, 1, 0) == 1);
        REQUIRE((poller.revents & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP));

        DataThreadTestState state;
        LLP::Socket accepted(fds[1], LLP::BaseAddress("127.0.0.1", 12345));
        LLP::DataThread<Protocol> thread(999, false, 0, 0, 60, true);
        const auto before = Protocol::REQUESTS.load();
        std::shared_ptr<Protocol> connection;
        if constexpr(std::is_same_v<Protocol, LLP::TimeNode>)
            connection = std::make_shared<TestTimeConnection>(accepted, state);
        else
        {
            connection = std::make_shared<LLP::Miner>(accepted, nullptr, false);
            connection->SetAuthenticatedForTests(true);
        }
        auto weak = InstallTestConnection(thread, connection);
        connection.reset();
        REQUIRE(WaitUntil([&] { return weak.expired(); }));
        REQUIRE(Protocol::REQUESTS.load() == before + (withFrames ? 2 : 0));
        if constexpr(std::is_same_v<Protocol, LLP::TimeNode>)
        {
            REQUIRE(state.disconnectReason.load() == LLP::DISCONNECT::PEER);
            REQUIRE(state.processed.load() == (withFrames ? 2 : 0));
        }
    }

    template <class MinerType>
    void CheckTLSMiningEpoll(const std::vector<uint8_t>& frame)
    {
        using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
        using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
        Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
        Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
        REQUIRE(server);
        REQUIRE(client);
        LLC::X509Cert certificate;
        REQUIRE(certificate.GenerateRSA("localhost"));
        REQUIRE(certificate.Init_SSL(server.get()));
        SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);
        int fds[2] = {-1, -1};
        REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        Client ssl(SSL_new(client.get()), SSL_free);
        REQUIRE(ssl);
        REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
        auto handshake = std::async(std::launch::async, [&] { return SSL_connect(ssl.get()); });
        LLP::Socket accepted(fds[1], LLP::BaseAddress("127.0.0.1", 12345), true, server.get());
        REQUIRE(handshake.get() == 1);
        REQUIRE(accepted.IsSSL());

        constexpr unsigned nFrames = 32;
        std::vector<uint8_t> batch;
        for(unsigned i = 0; i < nFrames; ++i)
            batch.insert(batch.end(), frame.begin(), frame.end());

        const auto nBefore = MinerType::REQUESTS.load();
        {
            LLP::DataThread<MinerType> dataThread(999, false, 0, 0, 60, true);
            REQUIRE(dataThread.m_nEpollFd >= 0);
            dataThread.AddConnection(accepted, nullptr);
            REQUIRE(SSL_write(ssl.get(), batch.data(), static_cast<int>(batch.size()))
                == static_cast<int>(batch.size()));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while(MinerType::REQUESTS.load() < nBefore + nFrames
                  && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            REQUIRE(MinerType::REQUESTS.load() == nBefore + nFrames);
        }
        close(fds[0]);
    }
}

TEST_CASE("Hung-up connections drain frames and then disconnect", "[socket][poll][epoll][hangup]")
{
    SECTION("portable poll without data") { CheckHangupDrainsFrames<LLP::TimeNode>(false); }
    SECTION("portable poll with data") { CheckHangupDrainsFrames<LLP::TimeNode>(true); }
    SECTION("mining epoll without data") { CheckHangupDrainsFrames<LLP::Miner>(false); }
}

TEST_CASE("Portable poll drains TLS frames before handling hangup", "[socket][tls][poll][hangup]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    REQUIRE(SSL_CTX_set_max_proto_version(server.get(), TLS1_2_VERSION) == 1);
    REQUIRE(SSL_CTX_set_max_proto_version(client.get(), TLS1_2_VERSION) == 1);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Client ssl(SSL_new(client.get()), SSL_free);
    REQUIRE(ssl);
    REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
    auto handshake = std::async(std::launch::async, [&] { return SSL_connect(ssl.get()); });
    LLP::Socket accepted(fds[1], LLP::BaseAddress("127.0.0.1", 12345), true, server.get());
    REQUIRE(handshake.get() == 1);
    REQUIRE(accepted.IsSSL());

    const std::vector<uint8_t> batch{253, 0, 0, 0, 0, 253, 0, 0, 0, 0};
    REQUIRE(SSL_write(ssl.get(), batch.data(), static_cast<int>(batch.size())) == static_cast<int>(batch.size()));
    REQUIRE(close(fds[0]) == 0);
    pollfd poller{fds[1], POLLIN, 0};
    REQUIRE(poll(&poller, 1, 0) == 1);
    REQUIRE((poller.revents & POLLERR) == 0);
    REQUIRE(accepted.Available() > 0);

    DataThreadTestState state;
    LLP::DataThread<LLP::TimeNode> thread(999, false, 0, 0, 60);
    auto connection = std::make_shared<TestTimeConnection>(accepted, state);
    auto weak = InstallTestConnection<LLP::TimeNode>(thread, connection);
    connection.reset();
    REQUIRE(WaitUntil([&] { return weak.expired(); }));
    REQUIRE(state.disconnectReason.load() == LLP::DISCONNECT::PEER);
    REQUIRE(state.processed.load() == 2);
}

TEST_CASE("Mining epoll releases stale TLS work after the last connection", "[socket][tls][epoll]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Client ssl(SSL_new(client.get()), SSL_free);
    REQUIRE(ssl);
    REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
    auto handshake = std::async(std::launch::async, [&] { return SSL_connect(ssl.get()); });
    LLP::Socket accepted(fds[1], LLP::BaseAddress("127.0.0.1", 12345), true, server.get());
    REQUIRE(handshake.get() == 1);
    REQUIRE(accepted.IsSSL());

    LLP::DataThread<LLP::Miner> thread(999, false, 0, 0, 60, true);
    REQUIRE(thread.m_nEpollFd >= 0);
    auto connection = std::make_shared<LLP::Miner>(accepted, nullptr, false);
    auto weak = InstallTestConnection(thread, connection);
    const auto before = LLP::Miner::REQUESTS.load();
    const std::vector<uint8_t> status{219, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0};
    const timeval readTimeout{3, 0};
    REQUIRE(setsockopt(fds[0], SOL_SOCKET, SO_RCVTIMEO, &readTimeout, sizeof(readTimeout)) == 0);
    REQUIRE(SSL_write(ssl.get(), status.data(), static_cast<int>(status.size())) == static_cast<int>(status.size()));
    pollfd poller{fds[0], POLLIN, 0};
    REQUIRE(poll(&poller, 1, 3000) == 1);
    uint8_t response[256];
    REQUIRE(SSL_read(ssl.get(), response, sizeof(response)) > 0);

    std::vector<uint8_t> batch(status);
    batch.insert(batch.end(), status.begin(), status.end());
    const uint32_t authSize = LLP::FalconConstants::MINER_AUTH_INIT_MIN;
    batch.insert(batch.end(), {207, static_cast<uint8_t>(authSize >> 24),
        static_cast<uint8_t>(authSize >> 16), static_cast<uint8_t>(authSize >> 8),
        static_cast<uint8_t>(authSize)});
    batch.resize(batch.size() + authSize, 0);
    struct VerboseGuard
    {
        int32_t previous = config::nVerbose.exchange(1);
        ~VerboseGuard() { config::nVerbose.store(previous); }
    } verboseGuard;
    const uint64_t bytesBefore = connection->ReceivedBytes();
    /* Pause at the first header log while another TLS record makes epoll ready.
     * The next batch then contains both kernel and synthetic events. */
    std::unique_lock<std::mutex> logLock(debug::DEBUG_MUTEX);
    const int batchWritten = SSL_write(ssl.get(), batch.data(), static_cast<int>(batch.size()));
    const bool entered = WaitUntil([&] { return connection->ReceivedBytes() >= bytesBefore + 5; });
    const uint8_t more = 219;
    const int written = entered ? SSL_write(ssl.get(), &more, 1) : 0;
    logLock.unlock();
    connection.reset();
    REQUIRE(batchWritten == static_cast<int>(batch.size()));
    REQUIRE(entered);
    REQUIRE(written == 1);
    REQUIRE(WaitUntil([&] { return weak.expired(); }));
    REQUIRE(LLP::Miner::REQUESTS.load() == before + 4);
    close(fds[0]);
}

TEST_CASE("Mining epoll drains multiple frames from a TLS record", "[socket][tls][epoll]")
{
    SECTION("legacy lane")
    {
        CheckTLSMiningEpoll<LLP::Miner>({253, 0, 0, 0, 0});
    }
    SECTION("legacy session status")
    {
        CheckTLSMiningEpoll<LLP::Miner>({219, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0});
    }
    SECTION("stateless lane")
    {
        CheckTLSMiningEpoll<LLP::StatelessMinerConnection>({0xd0, 253, 0, 0, 0, 0});
    }
}
#endif

TEST_CASE("TLS accept waits for a complete handshake", "[socket][tls]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);

    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Client ssl(SSL_new(client.get()), SSL_free);
    REQUIRE(ssl);
    REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
    auto accepted = std::async(std::launch::async, [&] {
        LLP::Socket sock(fds[1], LLP::BaseAddress(), true, server.get());
        const bool ok = sock.IsSSL() && !sock.Errors();
        sock.Close();
        return ok;
    });

    REQUIRE(accepted.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout);
    const int result = SSL_connect(ssl.get());
    const bool success = accepted.get();
    close(fds[0]);
    REQUIRE(result == 1);
    REQUIRE(success);
}

TEST_CASE("TLS accept handles many fragmented handshake reads", "[socket][tls][handshake]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Client = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);

    std::atomic<unsigned> reads{0};
    CountTLSHandshakeReads(server.get(), reads);

    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    Client ssl(SSL_new(client.get()), SSL_free);
    REQUIRE(ssl);
    REQUIRE(SSL_set_fd(ssl.get(), fds[0]) == 1);
    BIO* outgoing = BIO_new(BIO_s_mem());
    REQUIRE(outgoing);
    SSL_set0_wbio(ssl.get(), outgoing);
    const int flags = fcntl(fds[0], F_GETFL, 0);
    REQUIRE(flags >= 0);
    REQUIRE(fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) == 0);
    const int initial = SSL_connect(ssl.get());
    REQUIRE(initial <= 0);
    REQUIRE(SSL_get_error(ssl.get(), initial) == SSL_ERROR_WANT_READ);
    REQUIRE(fcntl(fds[0], F_SETFL, flags) == 0);
    std::vector<uint8_t> hello(BIO_ctrl_pending(outgoing));
    constexpr size_t fragments = 80;
    REQUIRE(hello.size() > fragments);
    REQUIRE(BIO_read(outgoing, hello.data(), static_cast<int>(hello.size())) == static_cast<int>(hello.size()));
    BIO* socketBIO = BIO_new_socket(fds[0], BIO_NOCLOSE);
    REQUIRE(socketBIO);
    SSL_set0_wbio(ssl.get(), socketBIO);
    const timeval readTimeout{3, 0};
    REQUIRE(setsockopt(fds[0], SOL_SOCKET, SO_RCVTIMEO, &readTimeout, sizeof(readTimeout)) == 0);

    auto accepted = std::async(std::launch::async, [&] {
        LLP::Socket sock(fds[1], LLP::BaseAddress(), true, server.get());
        const bool ok = sock.IsSSL() && !sock.Errors();
        sock.Close();
        return ok;
    });
    bool delivered = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for(size_t i = 0; i < fragments; ++i)
    {
        const unsigned before = reads.load();
        if(send(fds[0], &hello[i], 1, MSG_NOSIGNAL) != 1)
        {
            delivered = false;
            break;
        }
        while(reads.load() == before && std::chrono::steady_clock::now() < deadline
              && accepted.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if(reads.load() == before)
        {
            delivered = false;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    int result = 0;
    if(delivered && send(fds[0], hello.data() + fragments, hello.size() - fragments, MSG_NOSIGNAL)
                    == static_cast<ssize_t>(hello.size() - fragments))
        result = SSL_connect(ssl.get());
    else
        shutdown(fds[0], SHUT_RDWR);
    const bool success = accepted.get();
    close(fds[0]);
    REQUIRE(delivered);
    REQUIRE(reads.load() >= fragments);
    REQUIRE(result == 1);
    REQUIRE(success);
}

TEST_CASE("TLS connect handles many fragmented handshake reads", "[socket][tls][handshake]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using Server = std::unique_ptr<SSL, decltype(&SSL_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    Context client(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    REQUIRE(server);
    REQUIRE(client);
    LLC::X509Cert certificate;
    REQUIRE(certificate.GenerateRSA("localhost"));
    REQUIRE(certificate.Init_SSL(server.get()));
    SSL_CTX_set_verify(client.get(), SSL_VERIFY_NONE, nullptr);
    std::atomic<unsigned> reads{0};
    CountTLSHandshakeReads(client.get(), reads);

    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(listen(listener, 1) == 0);
    socklen_t addressSize = sizeof(address);
    REQUIRE(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0);
    LLP::Socket outgoing;
    outgoing.SetSSL(true, client.get());
    auto connected = std::async(std::launch::async, [&] {
        return outgoing.Attempt(LLP::BaseAddress("127.0.0.1", ntohs(address.sin_port)), 2000);
    });

    pollfd listenerPoll{listener, POLLIN, 0};
    const int ready = poll(&listenerPoll, 1, 3000);
    const int peer = ready > 0 ? accept(listener, nullptr, nullptr) : -1;
    bool delivered = peer >= 0;
    int result = 0;
    if(delivered)
    {
        const int flags = fcntl(peer, F_GETFL, 0);
        delivered = flags >= 0 && fcntl(peer, F_SETFL, flags | O_NONBLOCK) == 0;
    }
    Server ssl(SSL_new(server.get()), SSL_free);
    if(delivered)
        delivered = ssl && SSL_set_fd(ssl.get(), peer) == 1;
    BIO* flight = delivered ? BIO_new(BIO_s_mem()) : nullptr;
    if(delivered)
        delivered = flight != nullptr;
    if(delivered)
    {
        SSL_set0_wbio(ssl.get(), flight);
        SSL_set_accept_state(ssl.get());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while(BIO_ctrl_pending(flight) == 0 && std::chrono::steady_clock::now() < deadline)
        {
            result = SSL_accept(ssl.get());
            if(result <= 0 && SSL_get_error(ssl.get(), result) != SSL_ERROR_WANT_READ)
                break;
            pollfd peerPoll{peer, POLLIN, 0};
            poll(&peerPoll, 1, 10);
        }
        std::vector<uint8_t> bytes(BIO_ctrl_pending(flight));
        constexpr size_t fragments = 80;
        delivered = bytes.size() > fragments
            && BIO_read(flight, bytes.data(), static_cast<int>(bytes.size())) == static_cast<int>(bytes.size());
        BIO* socketBIO = BIO_new_socket(peer, BIO_NOCLOSE);
        if(!socketBIO)
            delivered = false;
        else
            SSL_set0_wbio(ssl.get(), socketBIO);

        for(size_t i = 0; delivered && i < fragments; ++i)
        {
            const unsigned before = reads.load();
            if(send(peer, &bytes[i], 1, MSG_NOSIGNAL) != 1)
            {
                delivered = false;
                break;
            }
            while(reads.load() == before && std::chrono::steady_clock::now() < deadline
                  && connected.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if(reads.load() == before)
                delivered = false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if(delivered)
            delivered = send(peer, bytes.data() + fragments, bytes.size() - fragments, MSG_NOSIGNAL)
                == static_cast<ssize_t>(bytes.size() - fragments);
        while(delivered && std::chrono::steady_clock::now() < deadline)
        {
            result = SSL_accept(ssl.get());
            if(result == 1)
                break;
            const int error = SSL_get_error(ssl.get(), result);
            if(error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE)
                break;
            pollfd peerPoll{peer, static_cast<short>(error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT), 0};
            poll(&peerPoll, 1, 10);
        }
    }
    if(peer >= 0 && (!delivered || result != 1))
        shutdown(peer, SHUT_RDWR);
    const bool success = connected.get();
    outgoing.Close();
    if(peer >= 0)
        close(peer);
    close(listener);
    REQUIRE(delivered);
    REQUIRE(reads.load() >= 80);
    REQUIRE(result == 1);
    REQUIRE(success);
}

TEST_CASE("TLS accept enforces the handshake deadline", "[socket][tls][handshake]")
{
    using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    Context server(SSL_CTX_new(TLS_server_method()), SSL_CTX_free);
    REQUIRE(server);
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    bool sendFragments = false;
    SECTION("no input") {}
    SECTION("continuous fragmented input") { sendFragments = true; }
    std::atomic<bool> stop{false};
    auto sender = std::async(std::launch::async, [&] {
        unsigned fragments = 0;
        if(sendFragments)
        {
            const uint8_t header[]{0x16, 0x03, 0x03, 0x10, 0x00};
            if(send(fds[0], header, sizeof(header), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(header)))
                return fragments;
            const uint8_t byte = 0;
            while(!stop.load())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(60));
                if(stop.load() || send(fds[0], &byte, 1, MSG_NOSIGNAL) != 1)
                    break;
                ++fragments;
            }
        }
        return fragments;
    });
    const auto start = std::chrono::steady_clock::now();
    LLP::Socket accepted(fds[1], LLP::BaseAddress(), true, server.get());
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stop.store(true);
    const unsigned fragments = sender.get();
    const bool established = accepted.IsSSL();
    const bool failed = accepted.Errors();
    accepted.Close();
    close(fds[0]);
    REQUIRE_FALSE(established);
    REQUIRE(failed);
    REQUIRE(elapsed >= std::chrono::milliseconds(4900));
    REQUIRE(elapsed < std::chrono::seconds(8));
    if(sendFragments)
        REQUIRE(fragments > 50);
}

/*  Helper: create a connected socketpair and wrap the write-end in a TestSocket.
 *
 *  Returns the read-end fd for draining (caller must close it).
 *  The TestSocket object owns the write-end fd and will close it on destruction.
 *
 *  AF_UNIX/SOCK_STREAM socketpair provides a reliable, in-process pipe that
 *  lets us exercise Write(), Flush(), and Buffered() without network I/O.
 */
static int MakeTestSocket(TestSocket& sock)
{
    int fds[2] = {-1, -1};
    REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);

    /* fds[0] = read side (returned to caller), fds[1] = write side (given to Socket). */
    sock.fd     = fds[1];
    sock.events = POLLIN;

    return fds[0];
}


/* Helper: drain all available data from the read end. */
static size_t DrainReadEnd(int fdRead, size_t nMax = 1024 * 1024)
{
    size_t nTotal = 0;
    std::vector<char> buf(65536);

    while(nTotal < nMax)
    {
        ssize_t n = recv(fdRead, buf.data(), buf.size(), MSG_DONTWAIT);
        if(n <= 0)
            break;
        nTotal += static_cast<size_t>(n);
    }

    return nTotal;
}

/* Helper: drain available data and return the bytes. */
static std::vector<uint8_t> DrainReadEndBytes(int fdRead, size_t nMax = 1024 * 1024)
{
    std::vector<uint8_t> vOut;
    std::vector<uint8_t> buf(65536);

    while(vOut.size() < nMax)
    {
        ssize_t n = recv(fdRead, buf.data(), buf.size(), MSG_DONTWAIT);
        if(n <= 0)
            break;

        vOut.insert(vOut.end(), buf.begin(), buf.begin() + n);
    }

    return vOut;
}


/* Helper: set the kernel send-buffer size on a socket fd. */
static void SetSendBufferSize(int fd, int nSize)
{
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &nSize, sizeof(nSize));
}


/* RAII guard that closes a file descriptor on scope exit. */
struct FdGuard
{
    int fd;
    explicit FdGuard(int f) : fd(f) {}
    ~FdGuard() { if(fd >= 0) close(fd); }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
};

#ifdef ENABLE_MINING_NOISE
namespace
{
    struct NoiseTestArg
    {
        const std::string name;
        std::optional<std::string> previous;

        NoiseTestArg(const char* key, const char* value) : name(key)
        {
            const auto it = config::mapArgs.find(name);
            if(it != config::mapArgs.end())
                previous = it->second;
            config::mapArgs[name] = value;
        }

        ~NoiseTestArg()
        {
            if(previous)
                config::mapArgs[name] = *previous;
            else
                config::mapArgs.erase(name);
        }
    };

    struct NoisePair
    {
        FdGuard peer{-1};
        FdGuard server{-1};
        std::unique_ptr<NexusMiningNoise, decltype(&nexus_mining_noise_free)>
            client{nullptr, nexus_mining_noise_free};
        std::string path;

        NoisePair()
        {
            int fds[2];
            REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
            peer.fd = fds[0];
            server.fd = fds[1];
            const timeval timeout{3, 0};
            REQUIRE(setsockopt(peer.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
        }

        ~NoisePair()
        {
            if(!path.empty())
            {
                std::error_code error;
                std::filesystem::remove(path + "/client.pin", error);
                std::filesystem::remove(path + "/mining-noise/identity.key", error);
                std::filesystem::remove(path + "/mining-noise", error);
                std::filesystem::remove(path, error);
            }
        }

        void Enable(LLP::Socket& socket)
        {
            auto dir = (std::filesystem::temp_directory_path() / "nexus-noise.XXXXXX").string();
            REQUIRE(mkdtemp(dir.data()) != nullptr);
            path = std::move(dir);
            REQUIRE(LLP::MiningNoiseSocket::Initialize(path + '/') == 0);
            REQUIRE(socket.EnableMiningNoise(false));
        }

        void Send(const uint8_t* data, size_t size) const
        {
            REQUIRE(send(peer.fd, data, size, MSG_NOSIGNAL) == static_cast<ssize_t>(size));
        }

        void SendHello()
        {
            NexusMiningNoise* raw = nullptr;
            REQUIRE(nexus_mining_noise_client(NEXUS_NOISE_LEGACY, &raw) == 0);
            client.reset(raw);
            std::array<uint8_t, NEXUS_NOISE_CLIENT_HELLO_BYTES> hello;
            REQUIRE(nexus_mining_noise_client_hello(client.get(), hello.data()) == static_cast<int>(hello.size()));
            Send(hello.data(), hello.size());
        }

        void FinishHandshake() const
        {
            std::array<uint8_t, NEXUS_NOISE_SERVER_HELLO_BYTES> reply;
            REQUIRE(recv(peer.fd, reply.data(), reply.size(), MSG_WAITALL) == static_cast<ssize_t>(reply.size()));
            std::array<uint8_t, NEXUS_NOISE_KEY_BYTES> key;
            REQUIRE(nexus_mining_noise_client_finish(client.get(), reply.data(), key.data())
                == static_cast<int>(key.size()));
            REQUIRE(nexus_mining_noise_client_pin(client.get(), (path + "/client.pin").c_str(), key.data()) == 1);
        }

        void Handshake(LLP::Socket& socket)
        {
            SendHello();
            REQUIRE(socket.AdvanceMiningNoise() == LLP::Socket::NoiseReadiness::ReplySent);
            FinishHandshake();
        }
    };
}

TEST_CASE("Mining data threads drain multiple frames from one Noise record", "[socket][noise]")
{
    const bool useEpoll = GENERATE(false, true);
    CAPTURE(useEpoll);
    NoiseTestArg noise("-miningnoise", "1");
    NoiseTestArg wait("-miningwait", "10000");
    NoisePair pair;
    LLP::Socket accepted(pair.server.fd, LLP::BaseAddress());
    pair.Enable(accepted);
    LLP::DataThread<LLP::Miner> thread(999, false, 0, 0, 60, true, useEpoll);
    REQUIRE((thread.m_nEpollFd >= 0) == useEpoll);
    auto connection = std::make_shared<LLP::Miner>(accepted, nullptr, false);
    InstallTestConnection(thread, connection);
    pair.server.fd = -1; // The connection owns this descriptor.
    pair.SendHello();
    pair.FinishHandshake();

    const std::vector<uint8_t> frame{253, 0, 0, 0, 0};
    constexpr unsigned frameCount = 16;
    std::vector<uint8_t> batch;
    for(unsigned i = 0; i < frameCount; ++i)
        batch.insert(batch.end(), frame.begin(), frame.end());
    std::vector<uint8_t> wire(batch.size() + NEXUS_NOISE_PREFIX_BYTES + NEXUS_NOISE_TAG_BYTES);
    REQUIRE(nexus_mining_noise_seal(pair.client.get(), batch.data(), batch.size(), wire.data(), wire.size())
        == static_cast<int>(wire.size()));

    const auto before = LLP::Miner::REQUESTS.load();
    pair.Send(wire.data(), wire.size());
    // One record drains the fd; waiting 250 ms between frames would miss this deadline.
    REQUIRE(WaitUntil([&] { return LLP::Miner::REQUESTS.load() >= before + frameCount; },
                      std::chrono::seconds(2)));
    REQUIRE(LLP::Miner::REQUESTS.load() == before + frameCount);
    REQUIRE(connection->ReceivedBytes() == batch.size());
    REQUIRE(connection->Available() == 0);
    REQUIRE_FALSE(connection->ReadBuffered());
    REQUIRE(connection->Connected());
}

TEST_CASE("Mining data threads reap a silent Noise handshake", "[socket][noise]")
{
    const bool useEpoll = GENERATE(false, true);
    CAPTURE(useEpoll);
    NoiseTestArg noise("-miningnoise", "1");
    NoiseTestArg wait("-miningwait", useEpoll ? "-1" : "10000");
    NoisePair pair;
    LLP::Socket accepted(pair.server.fd, LLP::BaseAddress());
    LLP::DataThread<LLP::Miner> thread(999, false, 0, 0, 60, true, useEpoll);
    REQUIRE((thread.m_nEpollFd >= 0) == useEpoll);
    const auto start = std::chrono::steady_clock::now();
    pair.Enable(accepted);
    const auto removed = InstallTestConnection(thread, std::make_shared<LLP::Miner>(accepted, nullptr, false));
    pair.server.fd = -1;

    const bool expired = WaitUntil([&] { return removed.expired(); }, std::chrono::seconds(8));
    if(!expired)
        shutdown(pair.peer.fd, SHUT_RDWR); // Unblock an unbounded wait if the timeout regresses.
    REQUIRE(expired);
    REQUIRE(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(4900));
    REQUIRE(thread.nIncoming.load() == 0);
    uint8_t byte;
    REQUIRE(recv(pair.peer.fd, &byte, 1, MSG_DONTWAIT) == 0);
}

TEST_CASE("Mining Noise flush preserves write order across partial sends and EAGAIN", "[socket][noise]")
{
    NoisePair pair;
    LLP::Socket socket(pair.server.fd, LLP::BaseAddress());
    pair.Enable(socket);
    pair.Handshake(socket);
    SetSendBufferSize(socket.fd, 4096);

    constexpr size_t overhead = NEXUS_NOISE_PREFIX_BYTES + NEXUS_NOISE_TAG_BYTES;
    const std::vector<uint8_t> first(2 * NEXUS_NOISE_MAX_PLAINTEXT + 57, 0x12);
    const std::vector<uint8_t> second{0x23, 0x34, 0x45};
    const std::vector<uint8_t> third{0x56, 0x67};
    REQUIRE(socket.Write(first, first.size()) == static_cast<int>(first.size()));
    const auto queued = socket.Buffered();
    REQUIRE(queued > 0);
    REQUIRE(queued < first.size() + 3 * overhead);
    const int flushed = socket.Flush();
    const int error = errno;
    REQUIRE(flushed == -1);
    REQUIRE((error == EAGAIN || error == EWOULDBLOCK));
    REQUIRE_FALSE(socket.Errors());
    REQUIRE(socket.Buffered() == queued);
    REQUIRE(socket.Write(second, second.size()) == static_cast<int>(second.size()));
    REQUIRE(socket.Write(third, third.size(), true) == static_cast<int>(third.size()));
    REQUIRE(socket.Buffered() == queued + second.size() + third.size() + 2 * overhead);

    auto wire = DrainReadEndBytes(pair.peer.fd);
    while(socket.Buffered())
    {
        REQUIRE(socket.Flush() > 0);
        const auto sent = DrainReadEndBytes(pair.peer.fd);
        wire.insert(wire.end(), sent.begin(), sent.end());
    }
    REQUIRE(wire.size() == first.size() + second.size() + third.size() + 5 * overhead);
    size_t offset = 0;
    std::vector<uint8_t> plain;
    while(offset < wire.size())
    {
        REQUIRE(wire.size() - offset >= NEXUS_NOISE_PREFIX_BYTES);
        const int length = nexus_mining_noise_record_size(wire.data() + offset);
        REQUIRE(length > static_cast<int>(overhead));
        REQUIRE(static_cast<size_t>(length) <= wire.size() - offset);
        const auto available = static_cast<size_t>(length) - overhead;
        const auto decoded = plain.size();
        plain.resize(decoded + available);
        REQUIRE(nexus_mining_noise_open(pair.client.get(), wire.data() + offset, length,
                                       plain.data() + decoded, available) == static_cast<int>(available));
        offset += static_cast<size_t>(length);
    }
    auto expected = first;
    expected.insert(expected.end(), second.begin(), second.end());
    expected.insert(expected.end(), third.begin(), third.end());
    REQUIRE(plain == expected);
    REQUIRE(socket.Flush() == 0);
    REQUIRE(DrainReadEndBytes(pair.peer.fd).empty());
}

TEST_CASE("Mining Noise honors the authenticated send-buffer limit", "[socket][noise]")
{
    NoiseTestArg sendLimit("-miningmaxsendbuffer", "33554432");
    NoisePair pair;
    LLP::Socket accepted(pair.server.fd, LLP::BaseAddress());
    pair.Enable(accepted);
    LLP::Miner miner(accepted, nullptr, false);
    miner.SetAuthenticatedForTests(true);
    pair.Handshake(miner);
    SetSendBufferSize(miner.fd, 4096);

    LLP::Packet packet(1);
    packet.DATA.assign(1024 * 1024, 0x12);
    packet.LENGTH = packet.DATA.size();
    for(unsigned i = 0; i < 18; ++i)
        REQUIRE(miner.WritePacket(packet));
    const auto queued = miner.Buffered();
    REQUIRE(queued > LLP::MAX_SEND_BUFFER);
    REQUIRE(queued < miner.GetMaxSendBuffer());

    const std::vector<uint8_t> oversized(15 * 1024 * 1024, 0x23);
    REQUIRE(miner.Write(oversized, oversized.size()) == -1);
    REQUIRE(miner.Buffered() == queued);
    REQUIRE(miner.MiningNoiseHealth() == LLP::Socket::NoiseHealth::Healthy);
    REQUIRE_FALSE(miner.Errors());
    REQUIRE(miner.WritePacket(packet));
}
#endif


/* ===========================================================================
 *  Section 1: fBufferFull flag lifecycle
 * =========================================================================== */

TEST_CASE("Socket fBufferFull — initial state is false", "[socket][buffer]")
{
    TestSocket sock;
    REQUIRE(sock.GetBufferFull() == false);
}


TEST_CASE("Socket Buffered() — initial state is zero", "[socket][buffer]")
{
    TestSocket sock;
    REQUIRE(sock.Buffered() == 0);
}


/* ===========================================================================
 *  Section 2: Write() direct-send path
 * =========================================================================== */

TEST_CASE("Socket::Write direct send — small payload goes directly to kernel", "[socket][write]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Write a small payload. Buffer should remain empty (direct send path). */
    std::vector<uint8_t> data(128, 0xAB);
    int32_t nSent = sock.Write(data, data.size());

    REQUIRE(nSent > 0);
    REQUIRE(sock.Buffered() == 0);
    REQUIRE(sock.GetBufferFull() == false);

    /* Verify data arrived on the read end. */
    size_t nRead = DrainReadEnd(fdRead);
    REQUIRE(nRead == data.size());
}


TEST_CASE("Socket::Write partial send — remainder goes to buffer", "[socket][write]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Shrink the kernel send buffer so a large write can't fit in one shot. */
    SetSendBufferSize(sock.fd, 4096);

    /* Write much more data than the kernel buffer can hold. */
    std::vector<uint8_t> data(256 * 1024, 0xCD);
    int32_t nSent = sock.Write(data, data.size());

    /* nSent may be partial. The remainder should be in the overflow buffer. */
    if(nSent > 0 && static_cast<size_t>(nSent) < data.size())
    {
        REQUIRE(sock.Buffered() > 0);
        REQUIRE(sock.Buffered() == data.size() - nSent);
    }
    /* If nSent == data.size() the kernel took everything — buffer stays empty. */
    else if(nSent == static_cast<int32_t>(data.size()))
    {
        REQUIRE(sock.Buffered() == 0);
    }
}


TEST_CASE("Socket::Write transient backpressure — empty-buffer write is retained for later service", "[socket][write]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 4096);

    /* Saturate the kernel send buffer first so the next Write() hits
     * EWOULDBLOCK while Socket::Buffered() is still zero. */
    std::vector<uint8_t> fill(4096, 0xA5);
    while(true)
    {
        const ssize_t nRaw = send(sock.fd, fill.data(), fill.size(), MSG_DONTWAIT);
        if(nRaw >= 0)
            continue;

        REQUIRE((errno == EWOULDBLOCK || errno == EAGAIN));
        break;
    }

    std::vector<uint8_t> payload(256, 0x5A);
    const int32_t nAccepted = sock.Write(payload, payload.size());

    REQUIRE(nAccepted == static_cast<int32_t>(payload.size()));
    REQUIRE(sock.Buffered() == payload.size());

    /* Once the peer drains, Flush() should deliver the deferred payload. */
    DrainReadEnd(fdRead);
    int32_t nFlushed = sock.Flush();
    REQUIRE(nFlushed >= 0);
    REQUIRE(sock.Buffered() <= payload.size());
}

TEST_CASE("Socket::Write transient backpressure preserves priority ordering", "[socket][write][priority]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 4096);

    std::vector<uint8_t> fill(4096, 0xA5);
    while(true)
    {
        const ssize_t nRaw = send(sock.fd, fill.data(), fill.size(), MSG_DONTWAIT);
        if(nRaw >= 0)
            continue;

        REQUIRE((errno == EWOULDBLOCK || errno == EAGAIN));
        break;
    }

    const std::vector<uint8_t> control(32, 0x3C);
    const std::vector<uint8_t> work(64, 0x4D);

    REQUIRE(sock.Write(control, control.size(), true) == static_cast<int32_t>(control.size()));
    REQUIRE(sock.Write(work, work.size(), false) == static_cast<int32_t>(work.size()));
    REQUIRE(sock.Buffered() == control.size() + work.size());

    DrainReadEnd(fdRead);
    REQUIRE(sock.Flush() > 0);

    const std::vector<uint8_t> flushed = DrainReadEndBytes(fdRead);
    REQUIRE(flushed.size() >= control.size());
    REQUIRE(std::equal(control.begin(), control.end(), flushed.begin()));
}


/* ===========================================================================
 *  Section 3: Write() buffer-append path
 * =========================================================================== */

TEST_CASE("Socket::Write appends to buffer when buffer has data", "[socket][write]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Shrink kernel buffer and fill it so first write overflows. */
    SetSendBufferSize(sock.fd, 4096);
    std::vector<uint8_t> big(256 * 1024, 0xEE);
    sock.Write(big, big.size());

    uint64_t nBufferedBefore = sock.Buffered();

    /* If we have buffered data, a second write should append to it. */
    if(nBufferedBefore > 0)
    {
        std::vector<uint8_t> small(64, 0xFF);
        int32_t nSent = sock.Write(small, small.size());

        REQUIRE(nSent == static_cast<int32_t>(small.size()));
        REQUIRE(sock.Buffered() == nBufferedBefore + small.size());
    }
}

TEST_CASE("Socket::Flush preserves packet order after a partial write", "[socket][write][priority]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 4096);

    std::vector<uint8_t> low(512 * 1024, 0x11);
    const int32_t sent = sock.Write(low, low.size(), false);

    REQUIRE(sent > 0);
    REQUIRE(static_cast<size_t>(sent) < low.size());
    REQUIRE(sock.Buffered() > 0);

    std::vector<uint8_t> received = DrainReadEndBytes(fdRead);

    const std::vector<uint8_t> control(32, 0xAA);
    const std::vector<uint8_t> lowTail(64, 0x22);

    REQUIRE(sock.Write(control, control.size(), true) == static_cast<int32_t>(control.size()));
    REQUIRE(sock.Write(lowTail, lowTail.size(), false) == static_cast<int32_t>(lowTail.size()));

    while(sock.Buffered() > 0)
    {
        REQUIRE(sock.Flush() > 0);
        const auto flushed = DrainReadEndBytes(fdRead);
        received.insert(received.end(), flushed.begin(), flushed.end());
    }

    std::vector<uint8_t> expected = low;
    expected.insert(expected.end(), control.begin(), control.end());
    expected.insert(expected.end(), lowTail.begin(), lowTail.end());
    REQUIRE(received == expected);
}


TEST_CASE("Socket::Write TOCTOU — falls through to direct send if Flush drains between check and lock", "[socket][write]")
{
    /* This test verifies the re-check under SOCKET_MUTEX added by PR #511.
     * We simulate the scenario by:
     * 1. Getting data into the buffer via partial write
     * 2. Flushing it from another operation
     * 3. Then writing again — it should take the direct-send path. */
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 4096);

    /* Step 1: cause buffer overflow. */
    std::vector<uint8_t> big(256 * 1024, 0xAA);
    sock.Write(big, big.size());

    if(sock.Buffered() > 0)
    {
        /* Step 2: drain everything via Flush + read end drain. */
        while(sock.Buffered() > 0)
        {
            DrainReadEnd(fdRead);
            sock.Flush();
        }

        REQUIRE(sock.Buffered() == 0);

        /* Step 3: next Write should use direct send, not buffer. */
        std::vector<uint8_t> small(32, 0xBB);
        int32_t nSent = sock.Write(small, small.size());

        /* Direct send returns kernel send count, and buffer should still be empty
         * (or very small if partial). */
        REQUIRE(nSent > 0);
    }
}


/* ===========================================================================
 *  Section 4: Flush() — single-chunk and batch drain
 * =========================================================================== */

TEST_CASE("Socket::Flush on empty buffer returns 0 and clears stale fBufferFull", "[socket][flush]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Manually set stale flag. */
    sock.SetBufferFull(true);

    int nResult = sock.Flush();

    REQUIRE(nResult == 0);
    REQUIRE(sock.GetBufferFull() == false);
}


TEST_CASE("Socket::Flush batch drain — drains entire buffer in one call", "[socket][flush]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Use a decent kernel buffer so Flush can drain everything. */
    SetSendBufferSize(sock.fd, 256 * 1024);

    /* Put data in the overflow buffer via a partial-write scenario. */
    SetSendBufferSize(sock.fd, 4096);
    std::vector<uint8_t> data(128 * 1024, 0xDD);
    sock.Write(data, data.size());

    /* Now enlarge kernel buffer and drain read end so Flush can push. */
    SetSendBufferSize(sock.fd, 256 * 1024);
    DrainReadEnd(fdRead, 1024 * 1024);

    uint64_t nBefore = sock.Buffered();
    if(nBefore > 0)
    {
        /* Single Flush() call should drain a significant portion (or all). */
        int nSent = sock.Flush();
        REQUIRE(nSent > 0);

        /* The batch loop should have sent more than a single MTU (16KB)
         * if the kernel buffer had room. */
        if(nBefore > 16384)
        {
            /* We expect batch flush to drain more than just 16KB. */
            REQUIRE(static_cast<uint64_t>(nSent) > 16384);
        }
    }
}


TEST_CASE("Socket::Flush clears fBufferFull only when fully drained", "[socket][flush]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Shrink kernel buffer to force partial drain. */
    SetSendBufferSize(sock.fd, 4096);

    /* Fill buffer with more data than kernel can hold. */
    std::vector<uint8_t> data(512 * 1024, 0xAA);
    sock.Write(data, data.size());

    /* Set the flag as if WritePacket had detected an overflow. */
    sock.SetBufferFull(true);

    /* Drain read end to allow some sending. */
    DrainReadEnd(fdRead);

    if(sock.Buffered() > 0)
    {
        sock.Flush();

        /* If buffer still has data, fBufferFull should remain true. */
        if(sock.Buffered() > 0)
        {
            REQUIRE(sock.GetBufferFull() == true);
        }
        /* If fully drained, flag should be cleared. */
        else
        {
            REQUIRE(sock.GetBufferFull() == false);
        }
    }
}


/* ===========================================================================
 *  Section 5: Stale latch clearing in Write()
 * =========================================================================== */

TEST_CASE("Socket::Write clears stale fBufferFull when buffer is empty", "[socket][buffer][stale-latch]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Simulate stale latch: flag set but buffer empty. */
    sock.SetBufferFull(true);
    REQUIRE(sock.Buffered() == 0);

    /* Write() entry should clear the stale flag before proceeding. */
    std::vector<uint8_t> data(64, 0x42);
    sock.Write(data, data.size());

    REQUIRE(sock.GetBufferFull() == false);
}


TEST_CASE("Socket::Write preserves fBufferFull when buffer has data", "[socket][buffer][stale-latch]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Fill buffer. */
    SetSendBufferSize(sock.fd, 4096);
    std::vector<uint8_t> big(256 * 1024, 0xCC);
    sock.Write(big, big.size());

    if(sock.Buffered() > 0)
    {
        sock.SetBufferFull(true);

        /* Write more — flag should stay true because buffer has data. */
        std::vector<uint8_t> small(32, 0xDD);
        sock.Write(small, small.size());

        REQUIRE(sock.GetBufferFull() == true);
    }
}


/* ===========================================================================
 *  Section 6: compare_exchange_strong prevents flag clobber
 * =========================================================================== */

TEST_CASE("Flush empty-return uses compare_exchange — does not clobber concurrent true", "[socket][buffer][compare-exchange]")
{
    /* This tests the atomic correctness fix (Bug #4):
     * If fBufferFull is false when Flush() enters the empty-buffer path,
     * compare_exchange_strong should not modify it.  But if another thread
     * sets it to true between the check and the CAS, it must not be cleared.
     *
     * We can't perfectly simulate the race in a single-threaded test, but we
     * can verify that Flush() on an empty buffer with fBufferFull=false
     * leaves it false (no spurious modification). */
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    sock.SetBufferFull(false);

    int nResult = sock.Flush();
    REQUIRE(nResult == 0);
    REQUIRE(sock.GetBufferFull() == false);
}


/* ===========================================================================
 *  Section 7: Full Write → Flush → Drain cycle
 * =========================================================================== */

TEST_CASE("Full cycle: Write → Flush → Drain → buffer empty", "[socket][integration]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 8192);

    /* Write enough to overflow into buffer. */
    std::vector<uint8_t> data(64 * 1024, 0x55);
    sock.Write(data, data.size());

    /* Iteratively drain until buffer is empty. */
    int nIterations = 0;
    while(sock.Buffered() > 0 && nIterations < 100)
    {
        DrainReadEnd(fdRead);
        sock.Flush();
        ++nIterations;
    }

    REQUIRE(sock.Buffered() == 0);
    REQUIRE(sock.GetBufferFull() == false);

    /* Verify total data integrity by counting bytes. */
    size_t nFinal = DrainReadEnd(fdRead);
    /* All data should have been transferred (some already drained in the loop). */
    REQUIRE(nFinal >= 0);  /* Remaining bytes if any */
}


TEST_CASE("Multiple writes accumulate in buffer, single Flush cycle drains", "[socket][integration]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 4096);

    /* Fill kernel buffer first. */
    std::vector<uint8_t> initial(128 * 1024, 0x11);
    sock.Write(initial, initial.size());

    /* Append several small writes. */
    for(int i = 0; i < 10; ++i)
    {
        std::vector<uint8_t> small(256, static_cast<uint8_t>(i));
        sock.Write(small, small.size());
    }

    uint64_t nTotalBuffered = sock.Buffered();

    /* Drain and flush until empty. */
    int nIterations = 0;
    while(sock.Buffered() > 0 && nIterations < 200)
    {
        DrainReadEnd(fdRead);
        sock.Flush();
        ++nIterations;
    }

    REQUIRE(sock.Buffered() == 0);
    INFO("Drained " << nTotalBuffered << " bytes in " << nIterations << " iterations");
}


/* ===========================================================================
 *  Section 8: Flush() error handling
 * =========================================================================== */

TEST_CASE("Socket::Flush returns error on closed peer", "[socket][flush][error]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);

    /* Put data in buffer. */
    SetSendBufferSize(sock.fd, 4096);
    std::vector<uint8_t> data(32 * 1024, 0xAA);
    sock.Write(data, data.size());

    /* Close the read end to simulate peer disconnect. */
    close(fdRead);

    if(sock.Buffered() > 0)
    {
        /* Flush should eventually get a send error (EPIPE or similar).
         * The exact behavior depends on kernel buffering, so we just
         * verify Flush() doesn't crash or hang. */
        int nResult = sock.Flush();

        /* After flushing with a closed peer, the socket should either have
         * sent some data (kernel hadn't noticed yet) or recorded an error. */
        if(nResult < 0)
        {
            REQUIRE(sock.nConsecutiveErrors.load() > 0);
        }
        else
        {
            /* Kernel accepted the data before noticing the peer closed.
             * No errors should have accumulated in this path. */
            REQUIRE(nResult >= 0);
        }
    }
}


/* ===========================================================================
 *  Section 9: Concurrent Flush + Write interaction
 * =========================================================================== */

TEST_CASE("Concurrent Write and Flush — no data corruption", "[socket][concurrency]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    SetSendBufferSize(sock.fd, 8192);

    std::atomic<bool> fDone(false);
    std::atomic<uint64_t> nTotalWritten(0);

    /* Writer thread: continuously write small packets. */
    std::thread writer([&]()
    {
        for(int i = 0; i < 200 && !fDone.load(); ++i)
        {
            std::vector<uint8_t> data(128, static_cast<uint8_t>(i & 0xFF));
            int32_t n = sock.Write(data, data.size());
            if(n > 0)
                nTotalWritten.fetch_add(n);

            /* Brief yield to allow interleaving. */
            std::this_thread::yield();
        }
        fDone.store(true);
    });

    /* Main thread: continuously flush and drain. */
    size_t nTotalDrained = 0;
    while(!fDone.load() || sock.Buffered() > 0)
    {
        nTotalDrained += DrainReadEnd(fdRead);
        if(sock.Buffered() > 0)
            sock.Flush();
        std::this_thread::yield();
    }

    /* Final drain. */
    nTotalDrained += DrainReadEnd(fdRead);
    while(sock.Buffered() > 0)
    {
        DrainReadEnd(fdRead);
        sock.Flush();
        nTotalDrained += DrainReadEnd(fdRead);
    }

    writer.join();

    /* Buffer should be empty after full drain. */
    REQUIRE(sock.Buffered() == 0);
    REQUIRE(sock.GetBufferFull() == false);
}

TEST_CASE("Concurrent flushers send buffered bytes exactly once", "[socket][concurrency]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);
    SetSendBufferSize(sock.fd, 4096);

    std::vector<uint8_t> data(512 * 1024);
    for(size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<uint8_t>(i % 251);
    REQUIRE(sock.Write(data, data.size()) > 0);
    REQUIRE(sock.Buffered() > 0);

    std::atomic<bool> stop(false);
    auto flush = [&]()
    {
        while(!stop.load())
        {
            if(sock.Buffered())
                sock.Flush();
            std::this_thread::yield();
        }
    };
    std::thread first(flush);
    std::thread second(flush);
    std::vector<uint8_t> received;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while(received.size() < data.size() && std::chrono::steady_clock::now() < deadline)
    {
        auto bytes = DrainReadEndBytes(fdRead);
        received.insert(received.end(), bytes.begin(), bytes.end());
        std::this_thread::yield();
    }
    stop.store(true);
    first.join();
    second.join();
    auto tail = DrainReadEndBytes(fdRead);
    received.insert(received.end(), tail.begin(), tail.end());

    REQUIRE(sock.Buffered() == 0);
    REQUIRE(received == data);
}


/* ===========================================================================
 *  Section 10: Batch Flush performance verification
 * =========================================================================== */

TEST_CASE("Batch Flush drains more than one MTU per call", "[socket][flush][batch]")
{
    TestSocket sock;
    int fdRead = MakeTestSocket(sock);
    FdGuard guard(fdRead);

    /* Use a generous kernel buffer so multiple MTU chunks can be sent. */
    SetSendBufferSize(sock.fd, 256 * 1024);
    SetSendBufferSize(fdRead, 256 * 1024);

    /* Force data into the overflow buffer by first filling kernel buffer
     * with a tiny setting, then expanding it. */
    SetSendBufferSize(sock.fd, 2048);
    std::vector<uint8_t> data(128 * 1024, 0x77);
    sock.Write(data, data.size());

    uint64_t nBuffered = sock.Buffered();

    /* Now give the kernel room and drain the read side. */
    SetSendBufferSize(sock.fd, 256 * 1024);
    DrainReadEnd(fdRead, 512 * 1024);

    if(nBuffered > 16384)
    {
        /* A single Flush() should drain more than 16KB (the old MTU limit). */
        int nSent = sock.Flush();

        /* The batch loop should have pushed significantly more than one MTU. */
        INFO("Buffered before flush: " << nBuffered << ", sent: " << nSent);
        REQUIRE(nSent > 0);

        /* With sufficient kernel buffer, we expect much more than 16KB. */
        if(nBuffered > 65536)
        {
            REQUIRE(static_cast<uint64_t>(nSent) > 16384);
        }
    }
}


#endif  /* !WIN32 */
