#ifndef NEXUS_MINING_NOISE_H
#define NEXUS_MINING_NOISE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NexusMiningNoise NexusMiningNoise;
typedef struct NexusMiningNoiseIdentity NexusMiningNoiseIdentity;

enum {
    NEXUS_NOISE_LEGACY = 1,
    NEXUS_NOISE_STATELESS = 2,
    NEXUS_NOISE_KEY_BYTES = 32,
    NEXUS_NOISE_TAG_BYTES = 16,
    NEXUS_NOISE_CLIENT_HELLO_BYTES = NEXUS_NOISE_KEY_BYTES,
    // NX responder: ephemeral key, tagged static key, and tag for the empty payload.
    NEXUS_NOISE_SERVER_HELLO_BYTES = 2 * NEXUS_NOISE_KEY_BYTES + 2 * NEXUS_NOISE_TAG_BYTES,
    NEXUS_NOISE_PREFIX_BYTES = 2,
    NEXUS_NOISE_MAX_PLAINTEXT = 16384,
    NEXUS_NOISE_ARGUMENT = -1,
    NEXUS_NOISE_STATE = -2,
    NEXUS_NOISE_SIZE = -3,
    NEXUS_NOISE_IDENTITY = -4,
    NEXUS_NOISE_CRYPTO = -5,
    NEXUS_NOISE_STORAGE = -6
};

// Paths are UTF-8 filenames in an existing private data directory.
// Load once at startup and free after all calls using the identity return.
// Sessions do not borrow the identity or reread credential files after setup.
// The public key call returns 32 bytes on success.
int32_t nexus_mining_noise_identity_load(const char* key_file, NexusMiningNoiseIdentity** out);
int32_t nexus_mining_noise_identity_public_key(const NexusMiningNoiseIdentity* identity, uint8_t* out);
void nexus_mining_noise_identity_free(NexusMiningNoiseIdentity* identity);

// Sessions are single-owner: serialize access and free each successful result.
// Out-of-order setup calls return NEXUS_NOISE_STATE without resetting the session.
int32_t nexus_mining_noise_client(uint8_t lane, NexusMiningNoise** out);
int32_t nexus_mining_noise_server_from_identity(uint8_t lane, const NexusMiningNoiseIdentity* identity,
                                                NexusMiningNoise** out);
void nexus_mining_noise_free(NexusMiningNoise* noise);

int32_t nexus_mining_noise_client_hello(NexusMiningNoise* noise, uint8_t* out);
int32_t nexus_mining_noise_server_hello(NexusMiningNoise* noise, const uint8_t* hello, uint8_t* out);
int32_t nexus_mining_noise_client_finish(NexusMiningNoise* noise, const uint8_t* hello, uint8_t* peer_key);
// Pass an independently verified key as required (mandatory on Windows, even with a saved pin).
// Where first-use pinning is allowed, pass NULL to use it. A missing required key returns NEXUS_NOISE_IDENTITY.
// Returns 1 for a new pin, 0 for an existing pin, or a negative error.
int32_t nexus_mining_noise_client_pin(NexusMiningNoise* noise, const char* pin_file,
                                     const uint8_t* required);

// Fixed handshake and key buffers use the sizes above. Variable input/output
// buffers must not overlap. The seal/open calls return a byte count on success.
// Only the record-sized output prefix may be written; ignore output on error.
int32_t nexus_mining_noise_record_size(const uint8_t* prefix);
int32_t nexus_mining_noise_seal(NexusMiningNoise* noise, const uint8_t* data,
                               size_t size, uint8_t* out, size_t capacity);
int32_t nexus_mining_noise_open(NexusMiningNoise* noise, const uint8_t* data,
                               size_t size, uint8_t* out, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
