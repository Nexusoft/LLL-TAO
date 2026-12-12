#include <LLP/include/mining_noise_socket.h>

#include <cerrno>

#ifdef ENABLE_MINING_NOISE
#include <LLP/mining-noise/nexus_mining_noise.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace LLP
{
#ifdef ENABLE_MINING_NOISE
    namespace
    {
        constexpr size_t PREFIX = NEXUS_NOISE_PREFIX_BYTES;
        constexpr size_t OVERHEAD = PREFIX + NEXUS_NOISE_TAG_BYTES;
        constexpr size_t MAX_PLAIN = NEXUS_NOISE_MAX_PLAINTEXT;

        std::unique_ptr<NexusMiningNoiseIdentity, decltype(&nexus_mining_noise_identity_free)>
            identity(nullptr, nexus_mining_noise_identity_free);

        int Fill(int fd, uint8_t* data, size_t end, size_t& offset)
        {
            if(offset == end)
                return 1;
            const auto received = ::recv(fd, data + offset, end - offset, MSG_DONTWAIT);
            if(received == 0)
                return -ECONNRESET;
            if(received < 0)
            {
                const int err = errno;
                return err == EAGAIN || err == EWOULDBLOCK || err == EINTR ? 0 : -err;
            }
            offset += static_cast<size_t>(received);
            return offset == end ? 1 : 0;
        }

        class Session final : public MiningNoiseSocket
        {
        public:
            explicit Session(NexusMiningNoise* noise) : noise(noise, nexus_mining_noise_free) {}

            int ReceiveHello(int fd, std::vector<uint8_t>& reply) override
            {
                if(Expired())
                    return -ETIMEDOUT;
                const int status = Fill(fd, hello.data(), hello.size(), wireOffset);
                if(status <= 0)
                    return status;
                reply.resize(NEXUS_NOISE_SERVER_HELLO_BYTES);
                if(nexus_mining_noise_server_hello(noise.get(), hello.data(), reply.data())
                    != static_cast<int>(reply.size()))
                    return -EPROTO;
                wireOffset = 0;
                pending = false;
                return 1;
            }

            size_t BufferedPlaintext() const override { return plain.size() - plainOffset; }
            size_t PartialRecordBytes() const override { return Pending() ? 0 : wireOffset; }

            int Read(int fd, void* data, size_t size) override
            {
                if(size == 0 || Pending())
                    return 0;
                if(BufferedPlaintext() == 0)
                {
                    if(wire.empty())
                        wire.resize(PREFIX);
                    if(wire.size() == PREFIX)
                    {
                        const int status = Fill(fd, wire.data(), PREFIX, wireOffset);
                        if(status <= 0)
                            return status;
                        const int wireSize = nexus_mining_noise_record_size(wire.data());
                        if(wireSize < 0)
                            return -EPROTO;
                        wire.resize(static_cast<size_t>(wireSize));
                    }

                    const int status = Fill(fd, wire.data(), wire.size(), wireOffset);
                    if(status <= 0)
                        return status;

                    plain.resize(wire.size() - OVERHEAD);
                    const int opened = nexus_mining_noise_open(noise.get(), wire.data(), wire.size(),
                                                              plain.data(), plain.size());
                    if(opened != static_cast<int>(plain.size()))
                    {
                        plain.clear();
                        plainOffset = 0;
                        return -EPROTO;
                    }
                    plainOffset = 0;
                    wire.resize(PREFIX);
                    wireOffset = 0;
                }

                const size_t count = std::min(size, BufferedPlaintext());
                std::memcpy(data, plain.data() + plainOffset, count);
                plainOffset += count;
                return static_cast<int>(count);
            }

            size_t WireSize(size_t size) const override
            {
                const size_t records = size / MAX_PLAIN + (size % MAX_PLAIN != 0);
                return size + records * OVERHEAD;
            }

            bool Seal(const uint8_t* data, size_t size, std::vector<uint8_t>& output) override
            {
                output.resize(WireSize(size));
                size_t offset = 0;
                while(size != 0)
                {
                    const size_t count = std::min(size, MAX_PLAIN);
                    const int sealed = nexus_mining_noise_seal(noise.get(), data, count,
                        output.data() + offset, count + OVERHEAD);
                    if(sealed != static_cast<int>(count + OVERHEAD))
                        return false;
                    offset += static_cast<size_t>(sealed);
                    data += count;
                    size -= count;
                }
                return true;
            }

        private:
            std::unique_ptr<NexusMiningNoise, decltype(&nexus_mining_noise_free)> noise;
            std::array<uint8_t, NEXUS_NOISE_CLIENT_HELLO_BYTES> hello{};
            std::vector<uint8_t> wire;
            std::vector<uint8_t> plain;
            size_t wireOffset{0};
            size_t plainOffset{0};
        };
    }

    bool MiningNoiseSocket::Supported() { return true; }

    int MiningNoiseSocket::Initialize(const std::string& dataDir)
    {
        const std::string dir = dataDir + "mining-noise";
        if(::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
            return -errno;
        struct stat info{};
        if(::lstat(dir.c_str(), &info) != 0)
            return -errno;
        if(!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 0077) != 0)
            return -EACCES;

        NexusMiningNoiseIdentity* loaded = nullptr;
        if(nexus_mining_noise_identity_load((dir + "/identity.key").c_str(), &loaded) != 0)
            return -EIO;
        identity.reset(loaded);
        return 0;
    }

    std::shared_ptr<MiningNoiseSocket> MiningNoiseSocket::Create(bool stateless)
    {
        if(!identity)
            return {};
        NexusMiningNoise* session = nullptr;
        if(nexus_mining_noise_server_from_identity(stateless ? NEXUS_NOISE_STATELESS : NEXUS_NOISE_LEGACY,
                                                   identity.get(), &session) != 0)
            return {};
        return std::make_shared<Session>(session);
    }
#else
    bool MiningNoiseSocket::Supported() { return false; }
    int MiningNoiseSocket::Initialize(const std::string&) { return -ENOSYS; }
    std::shared_ptr<MiningNoiseSocket> MiningNoiseSocket::Create(bool) { return {}; }
#endif
}
