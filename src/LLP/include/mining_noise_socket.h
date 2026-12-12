#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace LLP
{
    class MiningNoiseSocket
    {
    public:
        static bool Supported();
        static int Initialize(const std::string& dataDir);
        static std::shared_ptr<MiningNoiseSocket> Create(bool stateless);

        virtual ~MiningNoiseSocket() = default;
        MiningNoiseSocket(const MiningNoiseSocket&) = delete;
        MiningNoiseSocket& operator=(const MiningNoiseSocket&) = delete;

        bool Pending() const { return pending; }
        bool Expired() const { return pending && std::chrono::steady_clock::now() >= deadline; }
        bool Failed() const { return failed; }
        void Fail() { failed = true; }

        // I/O uses negative errno values for fatal errors and zero for incomplete input.
        virtual int ReceiveHello(int fd, std::vector<uint8_t>& reply) = 0;
        virtual size_t BufferedPlaintext() const = 0;
        virtual size_t PartialRecordBytes() const = 0;
        virtual int Read(int fd, void* data, size_t size) = 0;
        virtual size_t WireSize(size_t plaintext) const = 0;
        virtual bool Seal(const uint8_t* data, size_t size, std::vector<uint8_t>& wire) = 0;

    protected:
        MiningNoiseSocket() = default;
        bool pending{true};

    private:
        bool failed{false};
        const std::chrono::steady_clock::time_point deadline{
            std::chrono::steady_clock::now() + std::chrono::seconds(5)};
    };
}
