#pragma once

#include <openssl/ssl.h>

namespace LLP
{
    inline bool ConfigureMiningTLSCiphers(SSL_CTX* pContext)
    {
        SSL_CTX_set_options(pContext, SSL_OP_CIPHER_SERVER_PREFERENCE);
        return SSL_CTX_set_ciphersuites(pContext,
                   "TLS_CHACHA20_POLY1305_SHA256:TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256") == 1
            && SSL_CTX_set_cipher_list(pContext,
                   "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
                   "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
                   "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256") == 1;
    }
}
