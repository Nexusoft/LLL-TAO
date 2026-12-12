#include <LLP/include/mining_noise_socket.h>
#include <LLP/mining-noise/nexus_mining_noise.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
    using LLP::MiningNoiseSocket;
    using Client = std::unique_ptr<NexusMiningNoise, decltype(&nexus_mining_noise_free)>;
    using Hello = std::array<uint8_t, NEXUS_NOISE_CLIENT_HELLO_BYTES>;

    void Check(bool success, const char* expression)
    {
        if(!success)
        {
            std::cerr << "Mining Noise socket check failed: " << expression << '\n';
            std::exit(EXIT_FAILURE);
        }
    }

#define CHECK(expression) Check(static_cast<bool>(expression), #expression)

    struct Pair
    {
        int fds[2];
        Pair() { CHECK(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0); }
        ~Pair()
        {
            for(const int fd : fds)
                if(fd >= 0)
                    ::close(fd);
        }
        void Write(const uint8_t* data, size_t size) const
        {
            while(size != 0)
            {
                const auto sent = ::send(fds[0], data, size, MSG_NOSIGNAL);
                CHECK(sent > 0);
                data += sent;
                size -= static_cast<size_t>(sent);
            }
        }
    };

    Client Handshake(const Pair& pair, MiningNoiseSocket& socket, bool stateless,
                     const std::string& pinFile, int expectedPinStatus)
    {
        NexusMiningNoise* raw = nullptr;
        CHECK(nexus_mining_noise_client(stateless ? NEXUS_NOISE_STATELESS : NEXUS_NOISE_LEGACY, &raw) == 0);
        Client client(raw, nexus_mining_noise_free);
        Hello hello;
        CHECK(nexus_mining_noise_client_hello(raw, hello.data()) == static_cast<int>(hello.size()));

        std::vector<uint8_t> reply;
        CHECK(socket.ReceiveHello(pair.fds[1], reply) == 0);
        CHECK(socket.Pending());
        CHECK(socket.PartialRecordBytes() == 0);
        for(size_t i = 0; i < hello.size(); ++i)
        {
            pair.Write(&hello[i], 1);
            CHECK(socket.ReceiveHello(pair.fds[1], reply) == (i + 1 == hello.size() ? 1 : 0));
            CHECK(socket.PartialRecordBytes() == 0);
        }

        CHECK(!socket.Pending());
        CHECK(reply.size() == NEXUS_NOISE_SERVER_HELLO_BYTES);
        std::array<uint8_t, NEXUS_NOISE_KEY_BYTES> key;
        CHECK(nexus_mining_noise_client_finish(raw, reply.data(), key.data()) == static_cast<int>(key.size()));
        CHECK(nexus_mining_noise_client_pin(raw, pinFile.c_str(), key.data()) == expectedPinStatus);
        return client;
    }

    std::vector<uint8_t> Seal(const Client& client, const std::vector<uint8_t>& plaintext)
    {
        std::vector<uint8_t> wire(plaintext.size() + NEXUS_NOISE_PREFIX_BYTES + NEXUS_NOISE_TAG_BYTES);
        CHECK(nexus_mining_noise_seal(client.get(), plaintext.data(), plaintext.size(), wire.data(),
                                     wire.size()) == static_cast<int>(wire.size()));
        return wire;
    }

    void RunLane(bool stateless, const std::string& pinFile, int expectedPinStatus)
    {
        Pair pair;
        auto socket = MiningNoiseSocket::Create(stateless);
        CHECK(socket);
        const auto client = Handshake(pair, *socket, stateless, pinFile, expectedPinStatus);

        const std::vector<uint8_t> packet{0xaa, 0xbb, 0xcc, 0xdd};
        const auto first = Seal(client, packet);
        const auto second = Seal(client, {0xee, 0xff});
        std::array<uint8_t, 4> plaintext{};
        for(size_t i = 0; i < first.size() - 1; ++i)
        {
            pair.Write(&first[i], 1);
            CHECK(socket->Read(pair.fds[1], plaintext.data(), plaintext.size()) == 0);
            CHECK(socket->BufferedPlaintext() == 0);
            CHECK(socket->PartialRecordBytes() == i + 1);
        }
        CHECK(socket->Read(pair.fds[1], plaintext.data(), plaintext.size()) == 0);
        CHECK(socket->PartialRecordBytes() == first.size() - 1);
        auto coalesced = second;
        coalesced.insert(coalesced.begin(), first.back());
        pair.Write(coalesced.data(), coalesced.size());

        CHECK(socket->Read(pair.fds[1], plaintext.data(), 1) == 1);
        CHECK(socket->PartialRecordBytes() == 0);
        CHECK(socket->BufferedPlaintext() == 3);
        CHECK(socket->Read(pair.fds[1], plaintext.data() + 1, 3) == 3);
        CHECK(std::equal(plaintext.begin(), plaintext.end(), packet.begin()));
        CHECK(socket->Read(pair.fds[1], plaintext.data(), plaintext.size()) == 2);
        CHECK(plaintext[0] == 0xee && plaintext[1] == 0xff);
        CHECK(socket->Read(pair.fds[1], plaintext.data(), plaintext.size()) == 0);

        const std::vector<uint8_t> reply(NEXUS_NOISE_MAX_PLAINTEXT + 3, 0xf1);
        std::vector<uint8_t> records;
        CHECK(socket->Seal(reply.data(), reply.size(), records));
        CHECK(records.size() == socket->WireSize(reply.size()));
        std::vector<uint8_t> decoded(reply.size());
        const auto firstSize = nexus_mining_noise_record_size(records.data());
        CHECK(firstSize > 0);
        CHECK(nexus_mining_noise_open(client.get(), records.data(), firstSize, decoded.data(),
                                     decoded.size()) == NEXUS_NOISE_MAX_PLAINTEXT);
        CHECK(nexus_mining_noise_open(client.get(), records.data() + firstSize,
                                     records.size() - firstSize, decoded.data() + NEXUS_NOISE_MAX_PLAINTEXT, 3) == 3);
        CHECK(decoded == reply);

        auto tampered = Seal(client, packet);
        tampered.back() ^= 1;
        pair.Write(tampered.data(), tampered.size());
        CHECK(socket->Read(pair.fds[1], plaintext.data(), plaintext.size()) == -EPROTO);
        CHECK(socket->BufferedPlaintext() == 0);
    }
}

int main()
{
    const auto temp = std::filesystem::temp_directory_path() / "mining-noise-socket.XXXXXX";
    auto path = temp.string();
    CHECK(::mkdtemp(path.data()) != nullptr);
    CHECK(MiningNoiseSocket::Initialize(path + '/') == 0);
    const auto pin = path + "/node.pin";
    Pair silentPeer;
    auto silentSession = MiningNoiseSocket::Create(false);
    CHECK(silentSession);
    std::vector<uint8_t> reply;
    CHECK(silentSession->ReceiveHello(silentPeer.fds[1], reply) == 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

    RunLane(false, pin, 1);
    RunLane(true, pin, 0);

    {
        Pair pair;
        auto socket = MiningNoiseSocket::Create(false);
        CHECK(socket);
        const auto client = Handshake(pair, *socket, false, pin, 0);
        auto record = Seal(client, {0x12, 0x34});
        pair.Write(record.data(), record.size() - 1);
        CHECK(socket->Read(pair.fds[1], record.data(), record.size()) == 0);
        CHECK(::close(pair.fds[0]) == 0);
        pair.fds[0] = -1;
        CHECK(socket->Read(pair.fds[1], record.data(), record.size()) == -ECONNRESET);
    }

    std::this_thread::sleep_until(deadline);
    CHECK(silentSession->Expired());
    CHECK(silentSession->ReceiveHello(silentPeer.fds[1], reply) == -ETIMEDOUT);

    CHECK(std::filesystem::remove(pin));
    CHECK(std::filesystem::remove(path + "/mining-noise/identity.key"));
    CHECK(std::filesystem::remove(path + "/mining-noise"));
    CHECK(std::filesystem::remove(path));
}
