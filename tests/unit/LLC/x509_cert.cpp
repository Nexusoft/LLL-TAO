/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

____________________________________________________________________________________________*/

#include <unit/catch2/catch.hpp>

#include <LLC/include/x509_cert.h>

#include <openssl/pem.h>
#include <openssl/x509.h>

#include <ctime>
#include <memory>

namespace
{
    void CheckCertificate(LLC::X509Cert& certificate)
    {
        std::vector<uint8_t> pem;
        REQUIRE(certificate.GetPEM(pem));
        std::unique_ptr<BIO, decltype(&BIO_free)> bio(
            BIO_new_mem_buf(pem.data(), pem.size()), BIO_free);
        REQUIRE(bio);
        std::unique_ptr<X509, decltype(&X509_free)> x509(
            PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), X509_free);
        REQUIRE(x509);

        char* subject = X509_NAME_oneline(X509_get_subject_name(x509.get()), nullptr, 0);
        REQUIRE(subject);
        const std::string subjectName(subject);
        OPENSSL_free(subject);
        char* issuer = X509_NAME_oneline(X509_get_issuer_name(x509.get()), nullptr, 0);
        REQUIRE(issuer);
        const std::string issuerName(issuer);
        OPENSSL_free(issuer);

        REQUIRE(subjectName == "/O=Nexus/CN=example");
        REQUIRE(issuerName == subjectName);
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(X509_get_pubkey(x509.get()), EVP_PKEY_free);
        REQUIRE(key);
        REQUIRE(X509_verify(x509.get(), key.get()) == 1);
    }
}

TEST_CASE("Self-signed certificates preserve their legacy name and hash", "[x509_cert]")
{
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    OpenSSL_add_all_algorithms();
#endif
    constexpr uint64_t validFrom = 1609459200;

    SECTION("RSA")
    {
        LLC::X509Cert certificate;
        REQUIRE(certificate.GenerateRSA("example", validFrom));
        CheckCertificate(certificate);
    }

    SECTION("EC")
    {
        uint512_t secret;
        secret.SetHex("01");
        LLC::X509Cert certificate;
        REQUIRE(certificate.GenerateEC(secret, "example", validFrom));
        CheckCertificate(certificate);
        /* Hash recorded from the pre-PR implementation using OpenSSL 1.0.2u. */
        REQUIRE(certificate.Hash().GetHex() == "c1ff36be1abfba7b296f3366e728a50da534ec607aba9f028c9c7556c7275e43");
    }

    if(sizeof(time_t) >= 8)
    {
        SECTION("EC with generalized validity times")
        {
            uint512_t secret;
            secret.SetHex("01");
            LLC::X509Cert certificate;
            REQUIRE(certificate.GenerateEC(secret, "example", 2556144000));
            CheckCertificate(certificate);
            REQUIRE(certificate.Hash().GetHex() == "f44684cb5c4ab9e69bcab73d0196156a5ecdaa4ecfe7a2fa1cb80beda1669a5c");
        }
    }
}
