/*__________________________________________________________________________________________

            Hash(BEGIN(Satoshi[2010]), END(Sunny[2012])) == Videlicet[2014]++

            (c) Copyright The Nexus Developers 2014 - 2026

            Distributed under the MIT software license, see the accompanying
            file COPYING or http://www.opensource.org/licenses/mit-license.php.

            "ad vocem populi" - To the Voice of the People

____________________________________________________________________________________________*/

#include <LLC/include/x509_cert.h>

#include <LLP/include/network.h>
#include <LLP/include/mining_tls.h>

#include <Util/include/debug.h>

#include <openssl/ssl.h>

namespace LLP
{

    /* The global SSL Context for the LLP */
    SSL_CTX *pSSL_CTX = nullptr;
    SSL_CTX *pMiningSSL_CTX = nullptr;

    /* Perform any necessary processing to initialize the underlying network
     * resources such as sockets, etc.
     */
    bool NetworkInitialize()
    {

    #ifdef WIN32
        /* Initialize Windows Sockets */
        WSADATA wsaData;
        int32_t ret = WSAStartup(MAKEWORD(2, 2), &wsaData);

        if(ret != NO_ERROR)
        {
            debug::error(FUNCTION, "TCP/IP socket library failed to start (WSAStartup returned error ", ret, ") ");
            return false;
        }
        else if(LOBYTE(wsaData.wVersion) != 2 || HIBYTE(wsaData.wVersion) != 2)
        {
            /* Winsock version incorrect */
            debug::error(FUNCTION, "Windows sockets does not support requested version 2.2");
            WSACleanup();
            return false;
        }

        debug::log(3, FUNCTION, "Windows sockets initialized for Winsock version 2.2");

    #else
    {
        struct rlimit lim;
        lim.rlim_cur = 4096;
        lim.rlim_max = 4096;
        if(setrlimit(RLIMIT_NOFILE, &lim) == -1)
            debug::error(FUNCTION, "Failed to set max file descriptors");
    }

    {
        struct rlimit lim;
        getrlimit(RLIMIT_NOFILE, &lim);

        debug::log(2, FUNCTION "File descriptor limit set to ", lim.rlim_cur, " and maximum ", lim.rlim_max);
    }

    #endif



        /* OpenSSL initialization. */
        SSL_load_error_strings();
        OpenSSL_add_ssl_algorithms();

        /* Set an explicit floor instead of inheriting the OpenSSL build's defaults. */
        #if defined(IPHONE) || defined(ANDROID)
            pSSL_CTX = SSL_CTX_new(SSLv23_method());
        #else
            pSSL_CTX = SSL_CTX_new(TLS_method());
        #endif
        if(!pSSL_CTX)
            return debug::error(FUNCTION, "Could not create the LLP TLS context");

        #if defined(SSL_CTX_set_min_proto_version) && defined(SSL_CTX_get_min_proto_version)
        const int nConfiguredMin = SSL_CTX_get_min_proto_version(pSSL_CTX);
        const bool fFloorSet = nConfiguredMin >= TLS1_2_VERSION
            || SSL_CTX_set_min_proto_version(pSSL_CTX, TLS1_2_VERSION) == 1;
        #else
        const auto nDisabled = SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3 | SSL_OP_NO_TLSv1 | SSL_OP_NO_TLSv1_1;
        const bool fFloorSet = (SSL_CTX_set_options(pSSL_CTX, nDisabled) & nDisabled) == nDisabled;
        #endif

        if(!fFloorSet)
        {
            SSL_CTX_free(pSSL_CTX);
            pSSL_CTX = nullptr;
            return debug::error(FUNCTION, "Could not require TLS 1.2 or newer for LLP");
        }

        /* Set the verification callback to always true. */
        SSL_CTX_set_verify(pSSL_CTX, SSL_VERIFY_PEER, LLC::always_true_callback);

        /* Turn off session caching as this causes issues with some browsers if they establish a new connection when an existing
           socket connection to the same host already exists. */
        SSL_CTX_set_session_cache_mode(pSSL_CTX, SSL_SESS_CACHE_OFF);
        SSL_CTX_set_options(pSSL_CTX, SSL_OP_NO_TICKET);

        /* Instantiate a certificate for use with SSL context */
        LLC::X509Cert cert;


        /* Check to see if an external certficate is configured */
        std::string strCert = config::GetArg("-sslcertificate", "");
        if(!strCert.empty())
        {
            /* Get the certificate key path */
            std::string strKey = config::GetArg("-sslcertificatekey", "");

            /* Get the CA bundle path */
            std::string strCABundle = config::GetArg("-sslcabundle", "");

            /* Read the external certificate file and key */
            cert.Read(strCert, strKey, strCABundle);
        }
        else
        {
            /* Generate an ephemeral RSA based certificate for this session */
            cert.GenerateRSA("localhost");
        }


        /* Initialize the new SSL context. */
        if(!cert.Init_SSL(pSSL_CTX))
            return debug::error(FUNCTION, "Certificate Init Failed for SSL Context");

        /* Verify that certificate chain is valid. */
        if(!cert.Verify(pSSL_CTX))
            return debug::error(FUNCTION, "Certificate Verify Failed for SSL Context");

        if(config::GetBoolArg("-miningsslrequired", false) && !config::GetBoolArg("-miningssl", false))
            return debug::error(FUNCTION, "-miningsslrequired requires -miningssl=1");

        if(config::GetBoolArg("-miningssl", false))
        {
            const std::string strMiningCert = config::GetArg("-miningsslcertificate", "");
            const std::string strMiningKey = config::GetArg("-miningsslcertificatekey", "");
            const std::string strClientCA = config::GetArg("-miningsslclientca", "");
            if(strMiningCert.empty() || strMiningKey.empty())
                return debug::error(FUNCTION, "Mining TLS requires -miningsslcertificate and -miningsslcertificatekey");

            pMiningSSL_CTX = SSL_CTX_new(TLS_server_method());
            if(!pMiningSSL_CTX)
                return debug::error(FUNCTION, "Could not create mining TLS context");

            if(SSL_CTX_set_min_proto_version(pMiningSSL_CTX, TLS1_2_VERSION) != 1
                || !ConfigureMiningTLSCiphers(pMiningSSL_CTX)
                || SSL_CTX_use_certificate_chain_file(pMiningSSL_CTX, strMiningCert.c_str()) != 1
                || SSL_CTX_use_PrivateKey_file(pMiningSSL_CTX, strMiningKey.c_str(), SSL_FILETYPE_PEM) != 1
                || SSL_CTX_check_private_key(pMiningSSL_CTX) != 1)
            {
                SSL_CTX_free(pMiningSSL_CTX);
                pMiningSSL_CTX = nullptr;
                return debug::error(FUNCTION, "Invalid mining TLS configuration, certificate or private key");
            }

            if(!strClientCA.empty())
            {
                if(SSL_CTX_load_verify_locations(pMiningSSL_CTX, strClientCA.c_str(), nullptr) != 1)
                {
                    SSL_CTX_free(pMiningSSL_CTX);
                    pMiningSSL_CTX = nullptr;
                    return debug::error(FUNCTION, "Could not load mining TLS client CA");
                }
                SSL_CTX_set_verify(pMiningSSL_CTX, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
            }
            else
                SSL_CTX_set_verify(pMiningSSL_CTX, SSL_VERIFY_NONE, nullptr);
        }

        /* Debug logging. */
        debug::log(3, FUNCTION, "SSL context and certificate creation complete.");
        debug::log(2, FUNCTION, "Network resource initialization complete");

        return true;
    }


    /* Perform any necessary processing to shutdown and release underlying network resources.*/
    bool NetworkShutdown()
    {

    #ifdef WIN32
        /* Clean up Windows Sockets */
        int32_t ret = WSACleanup();

        if(ret != NO_ERROR)
        {
            debug::error("Windows socket cleanup failed (WSACleanup returned error ", ret, ") ");
            return false;
        }

    #endif

        /* Free the SSL context. */
        SSL_CTX_free(pSSL_CTX);
        SSL_CTX_free(pMiningSSL_CTX);
        pSSL_CTX = nullptr;
        pMiningSSL_CTX = nullptr;

        return true;
    }


    /* Asynchronously invokes the lispers.net API to cache the EIDs and RLOCs used by this node
    *  and caches them for future use */
    void CacheEIDsAndRLOCs()
    {

    }

}
