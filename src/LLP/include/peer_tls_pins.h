#pragma once

#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <memory>
#include <string>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace LLP
{
    enum class PeerPinResult { FirstContact, Verified, Mismatch, Error };
    enum class PeerPinStatus { Unknown, Pinned, Error };
    enum class PeerTLSFailure { EndpointUnavailable, HandshakeFailed };

    inline bool MayUseLegacyTransport(PeerPinStatus status, PeerTLSFailure failure, bool tlsRequired)
    {
        return !tlsRequired && status == PeerPinStatus::Unknown
            && failure == PeerTLSFailure::EndpointUnavailable;
    }

    class PeerTLSPins
    {
        std::filesystem::path directory;
        std::mutex mutex;

        static std::string Hex(const unsigned char* data, size_t size)
        {
            static constexpr char digits[] = "0123456789abcdef";
            std::string value;
            value.reserve(size * 2);
            for(size_t i = 0; i < size; ++i)
            {
                value.push_back(digits[data[i] >> 4]);
                value.push_back(digits[data[i] & 15]);
            }
            return value;
        }

        bool PathFor(const std::string& endpoint, std::filesystem::path& path, std::string& error) const
        {
            if(endpoint.empty())
            {
                error = "Empty peer endpoint";
                return false;
            }
            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int size = 0;
            if(EVP_Digest(endpoint.data(), endpoint.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1)
            {
                error = "Could not hash peer endpoint";
                return false;
            }
            path = Hex(digest.data(), size) + ".pin";
            return true;
        }

#ifndef _WIN32
        int OpenDirectory(std::string& error) const
        {
            const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            struct stat st{};
            if(fd < 0)
            {
                error = std::string("Cannot open peer pin directory: ") + std::strerror(errno);
                return -1;
            }
            if(::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()
               || (st.st_mode & 077) != 0)
            {
                ::close(fd);
                error = "Peer pin directory has invalid ownership or permissions";
                return -1;
            }
            return fd;
        }

        static int Sync(int fd)
        {
            int result;
            do
                result = ::fsync(fd);
            while(result < 0 && errno == EINTR);
            return result;
        }
#endif

        PeerPinStatus Read(const std::filesystem::path& path, std::string& value,
                           size_t limit, std::string& error) const
        {
#ifdef _WIN32
            error = "Peer pin storage is not implemented on Windows";
            return PeerPinStatus::Error;
#else
            const int dirfd = OpenDirectory(error);
            if(dirfd < 0)
                return PeerPinStatus::Error;
            const int fd = ::openat(dirfd, path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if(fd < 0)
            {
                const int saved = errno;
                ::close(dirfd);
                if(saved == ENOENT)
                    return PeerPinStatus::Unknown;
                error = std::string("Cannot open peer pin: ") + std::strerror(saved);
                return PeerPinStatus::Error;
            }
            ::close(dirfd);
            struct stat st{};
            if(::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid()
               || (st.st_mode & 077) != 0 || st.st_size <= 0
               || static_cast<uint64_t>(st.st_size) > limit)
            {
                ::close(fd);
                error = "Peer pin has invalid ownership, permissions or size";
                return PeerPinStatus::Error;
            }
            std::string buffer(static_cast<size_t>(st.st_size), '\0');
            size_t offset = 0;
            while(offset < buffer.size())
            {
                const ssize_t count = ::read(fd, buffer.data() + offset, buffer.size() - offset);
                if(count < 0 && errno == EINTR)
                    continue;
                if(count <= 0)
                {
                    ::close(fd);
                    error = "Cannot read complete peer pin";
                    return PeerPinStatus::Error;
                }
                offset += static_cast<size_t>(count);
            }
            if(::close(fd) != 0)
            {
                error = "Cannot close peer pin";
                return PeerPinStatus::Error;
            }
            value = std::move(buffer);
            return PeerPinStatus::Pinned;
#endif
        }

        bool WriteNew(const std::filesystem::path& path, const std::string& value, std::string& error) const
        {
#ifdef _WIN32
            error = "Peer identity storage is not implemented on Windows";
            return false;
#else
            std::array<unsigned char, 16> nonce{};
            if(RAND_bytes(nonce.data(), nonce.size()) != 1)
            {
                error = "Cannot generate temporary peer TLS filename";
                return false;
            }
            const std::string temporary = ".peer-tls-" + Hex(nonce.data(), nonce.size()) + ".tmp";

            const int dirfd = OpenDirectory(error);
            if(dirfd < 0)
                return false;
            const int fd = ::openat(dirfd, temporary.c_str(),
                O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if(fd < 0)
            {
                error = std::string("Cannot create temporary peer TLS file: ") + std::strerror(errno);
                ::close(dirfd);
                return false;
            }

            bool ok = true;
            const auto fail = [&](const char* action, int cause)
            {
                if(ok)
                    error = action;
                else
                    error += std::string("; ") + action;
                error += std::string(": ") + std::strerror(cause);
                ok = false;
            };

            size_t offset = 0;
            while(offset < value.size())
            {
                const ssize_t count = ::write(fd, value.data() + offset, value.size() - offset);
                if(count < 0 && errno == EINTR)
                    continue;
                if(count <= 0)
                {
                    fail("Cannot write temporary peer TLS file", count < 0 ? errno : EIO);
                    break;
                }
                offset += static_cast<size_t>(count);
            }
            if(ok && Sync(fd) != 0)
                fail("Cannot sync temporary peer TLS file", errno);
            if(::close(fd) != 0)
                fail("Cannot close temporary peer TLS file", errno);

            // A hard link publishes the complete file without replacing an existing entry.
            const bool published = ok && ::linkat(dirfd, temporary.c_str(), dirfd, path.c_str(), 0) == 0;
            if(ok && !published)
                fail("Cannot publish peer TLS file", errno);
            if(::unlinkat(dirfd, temporary.c_str(), 0) != 0)
                fail("Cannot remove temporary peer TLS file", errno);
            if(published && Sync(dirfd) != 0)
                fail("Cannot sync peer pin directory", errno);
            if(::close(dirfd) != 0)
                fail("Cannot close peer pin directory", errno);
            return ok;
#endif
        }

    public:
        explicit PeerTLSPins(std::filesystem::path path) : directory(std::move(path)) {}

        bool InitializeIdentity(SSL_CTX* context, std::string& error)
        {
            std::lock_guard<std::mutex> lock(mutex);
            error.clear();
            if(!context)
            {
                error = "Missing peer TLS context";
                return false;
            }

            struct Secret
            {
                std::string data;
                ~Secret() { if(!data.empty()) OPENSSL_cleanse(data.data(), data.size()); }
            } pem;
            const std::filesystem::path path("identity.pem");
            const auto status = Read(path, pem.data, 65536, error);
            if(status == PeerPinStatus::Error)
                return false;
            if(status == PeerPinStatus::Unknown)
            {
                using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
                using KeyContext = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
                using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;
                using MemoryBIO = std::unique_ptr<BIO, decltype(&BIO_free)>;
                KeyContext generator(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
                EVP_PKEY* generated = nullptr;
                if(!generator || EVP_PKEY_keygen_init(generator.get()) != 1
                   || EVP_PKEY_CTX_set_ec_paramgen_curve_nid(generator.get(), NID_X9_62_prime256v1) != 1
                   || EVP_PKEY_keygen(generator.get(), &generated) != 1)
                {
                    if(generated) EVP_PKEY_free(generated);
                    error = "Could not generate peer identity key";
                    return false;
                }
                Key key(generated, EVP_PKEY_free);
                Certificate certificate(X509_new(), X509_free);
                MemoryBIO output(BIO_new(BIO_s_mem()), BIO_free);
                std::array<unsigned char, 8> serial{};
                if(!certificate || !output || RAND_bytes(serial.data(), serial.size()) != 1)
                {
                    error = "Could not create peer certificate";
                    return false;
                }
                serial[0] &= 0x7f;
                unsigned long serialNumber = 0;
                for(size_t i = 0; i < sizeof(unsigned long); ++i)
                    serialNumber = (serialNumber << 8) | serial[i];
                serialNumber &= static_cast<unsigned long>(LONG_MAX);
                if(serialNumber == 0)
                    serialNumber = 1;
                const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(
                    X509_NAME_new(), X509_NAME_free);
                if(!name || X509_set_version(certificate.get(), 2) != 1
                   || ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), static_cast<long>(serialNumber)) != 1
                   || !X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -300)
                   || !X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 157680000L)
                   || X509_set_pubkey(certificate.get(), key.get()) != 1
                   || X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                          reinterpret_cast<const unsigned char*>("Nexus P2P"), -1, -1, 0) != 1
                   || X509_set_subject_name(certificate.get(), name.get()) != 1
                   || X509_set_issuer_name(certificate.get(), name.get()) != 1
                   || X509_sign(certificate.get(), key.get(), EVP_sha256()) <= 0
                   || PEM_write_bio_X509(output.get(), certificate.get()) != 1
                   || PEM_write_bio_PrivateKey(output.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
                {
                    error = "Could not generate peer identity certificate";
                    return false;
                }
                char* data = nullptr;
                const long length = BIO_get_mem_data(output.get(), &data);
                if(length <= 0 || !data)
                {
                    error = "Could not serialize peer identity";
                    return false;
                }
                pem.data.assign(data, static_cast<size_t>(length));
                OPENSSL_cleanse(data, static_cast<size_t>(length));
                if(!WriteNew(path, pem.data, error))
                    return false;
            }

            using MemoryBIO = std::unique_ptr<BIO, decltype(&BIO_free)>;
            using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;
            using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
            MemoryBIO input(BIO_new_mem_buf(pem.data.data(), static_cast<int>(pem.data.size())), BIO_free);
            if(!input)
            {
                error = "Could not read peer identity";
                return false;
            }
            Certificate certificate(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr), X509_free);
            bool passwordRequested = false;
            Key key(PEM_read_bio_PrivateKey(input.get(), nullptr,
                [](char*, int, int, void* data)
                {
                    *static_cast<bool*>(data) = true;
                    return -1;
                }, &passwordRequested), EVP_PKEY_free);
            if(passwordRequested)
            {
                error = "Encrypted peer identity private keys are not supported";
                return false;
            }
            if(!certificate || !key || X509_check_private_key(certificate.get(), key.get()) != 1
               || X509_verify(certificate.get(), key.get()) != 1
               || X509_cmp_current_time(X509_get0_notBefore(certificate.get())) >= 0
               || X509_cmp_current_time(X509_get0_notAfter(certificate.get())) <= 0
               || SSL_CTX_use_certificate(context, certificate.get()) != 1
               || SSL_CTX_use_PrivateKey(context, key.get()) != 1
               || SSL_CTX_check_private_key(context) != 1)
            {
                error = "Stored peer identity is invalid or expired";
                return false;
            }
            return true;
        }

        PeerPinStatus Status(const std::string& endpoint, std::string& error)
        {
            std::lock_guard<std::mutex> lock(mutex);
            error.clear();
            std::filesystem::path path;
            std::string pin;
            if(!PathFor(endpoint, path, error))
                return PeerPinStatus::Error;
            const auto status = Read(path, pin, 64, error);
            if(status == PeerPinStatus::Pinned
               && (pin.size() != 64 || pin.find_first_not_of("0123456789abcdef") != std::string::npos))
            {
                error = "Malformed peer pin";
                return PeerPinStatus::Error;
            }
            return status;
        }

        PeerPinResult VerifyAndPin(SSL* ssl, const std::string& endpoint, std::string& error)
        {
            std::lock_guard<std::mutex> lock(mutex);
            error.clear();
            if(!ssl || SSL_is_init_finished(ssl) != 1)
            {
                error = "TLS handshake is incomplete";
                return PeerPinResult::Error;
            }
            X509* certificate = SSL_get_peer_certificate(ssl);
            if(!certificate)
            {
                error = "TLS peer did not present a certificate";
                return PeerPinResult::Error;
            }
            std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
            unsigned int size = 0;
            const bool valid = X509_cmp_current_time(X509_get0_notBefore(certificate)) < 0
                && X509_cmp_current_time(X509_get0_notAfter(certificate)) > 0
                && X509_pubkey_digest(certificate, EVP_sha256(), digest.data(), &size) == 1;
            X509_free(certificate);
            if(!valid || size != 32)
            {
                error = "Invalid or expired peer certificate";
                return PeerPinResult::Error;
            }

            std::filesystem::path path;
            if(!PathFor(endpoint, path, error))
                return PeerPinResult::Error;
            const std::string observed = Hex(digest.data(), size);
            std::string pin;
            const PeerPinStatus status = Read(path, pin, 64, error);
            if(status == PeerPinStatus::Error)
                return PeerPinResult::Error;
            if(status == PeerPinStatus::Pinned)
            {
                if(pin.size() != 64 || pin.find_first_not_of("0123456789abcdef") != std::string::npos)
                {
                    error = "Malformed peer pin";
                    return PeerPinResult::Error;
                }
                if(CRYPTO_memcmp(pin.data(), observed.data(), observed.size()) == 0)
                    return PeerPinResult::Verified;
                error = "Peer public key does not match the stored pin";
                return PeerPinResult::Mismatch;
            }
            if(!WriteNew(path, observed, error))
                return PeerPinResult::Error;
            return PeerPinResult::FirstContact;
        }
    };
}
