# P2P TLS Integration Plan

**Status: design draft, not an enabled transport.** The identity and pin
helpers in the parent draft are not connected to the Tritium server. This plan
describes the remaining implementation and acceptance gates; it does not
change node behavior.

## Security and compatibility

Use a dedicated P2P TLS context with the persistent node key. Prefer ChaCha20
where available, retain AES-GCM, and require TLS 1.2 or newer. Keep Tritium
packet formats unchanged. Do not reuse the global SSL context: its certificate
verification callback accepts every certificate.

Automatic first-contact pinning (TOFU) establishes continuity of a peer key,
not the operator's identity. An attacker can intercept the first connection
or make an unknown TLS endpoint appear unavailable, causing an opportunistic
peer to choose plaintext. A pin does not authenticate another DNS alias or IP
address. Logged-in Interface keys are not used: Tritium login AUTH currently
does not verify its signature.

Provide an opt-in compatibility mode for legacy nodes and a TLS-required mode
that refuses plaintext inbound and outbound. A known outbound endpoint must
never fall back to plaintext, including after restart. A failed handshake,
pin mismatch or storage error is not evidence that an endpoint is legacy.
TLS-required mode must fail closed if TLS cannot be initialized.

**Inbound limitation:** an accepted TCP connection contains an ephemeral
source port, not a trustworthy listening endpoint. IP alone can represent
multiple nodes behind NAT. A plaintext inbound connection cannot be reliably
attributed to a previously pinned endpoint, so compatibility mode cannot
guarantee per-peer inbound downgrade protection. Operators needing that
guarantee must use TLS-required mode. An inbound TLS client certificate can
prove possession of its key but, without a separate authenticated binding, it
does not prove a particular operator or advertised service endpoint.

## Endpoint and discovery contract

1. Define a canonical outbound peer key containing the network, the
   normalized logical service host and the legacy service port, using an
   unambiguous, versioned encoding. Normalize DNS case and terminal dots and
   normalize numeric addresses consistently. Preserve this key through DNS
   resolution, TLS probing and plaintext fallback. For peers learned only as
   numeric addresses, use their normalized IP and service port. Do not
   silently treat aliases or new DNS answers as the same pinned identity;
   document how an operator authorizes an address or key change.
2. Discover TLS by probing the corresponding TLS service port before the
   legacy port. The existing Tritium constants specify mainnet plaintext 9888
   and TLS 7888, and testnet plaintext 8888 plus its testnet offset and TLS
   7888 plus that offset. Both networks' first TLS port is 7888, so detect
   local bind conflicts. Define explicit mappings for non-default ports and
   reject invalid or ambiguous mappings. Unauthenticated peer advertisements
   or DNS data must not replace an existing pin or establish an alias as
   trusted.
3. Keep the existing manager and seed mechanisms, but carry the logical
   endpoint instead of losing it during resolution. Audit
   `BaseAddress(const std::string&, ...)`, which currently assigns the
   supplied default port after lookup, and `AddressManager::SetPort`, which
   rewrites stored ports. Do not accidentally merge two services on the same
   IP or silently discard a configured port.

An endpoint key is a continuity scope, not a globally unique node identity.
Moving a node, load-balancing distinct keys behind one name, or changing the
configured alias requires an explicit operational procedure. Never authorize a
new key merely because it was advertised by an already connected peer. A new
unverified alias is a new first contact, including when gossip introduces a
numeric address for a pinned hostname; opportunistic mode cannot prevent
that alias from being downgraded. Only explicitly verified or configured alias
bindings may share a pin, and TLS-required mode is needed for a broader
guarantee.

## Live transport work

1. **Startup and storage.** Provision a private, network-specific pin
   directory, initialize a separate P2P `SSL_CTX` using
   `PeerTLSPins::InitializeIdentity`, and configure both client and server
   use. Propagate directory, certificate, cipher and context failures to
   startup; do not silently generate a replacement for invalid existing
   state. Define certificate renewal, explicit pin inspection/reset, backups
   and supported-platform behavior before deployment. Renew a certificate
   with the same key before expiry, using crash-safe replacement; changing a
   key requires an explicit trust update. The parent helper currently has
   POSIX-only storage and does not implement renewal.
2. **Handshake gate.** Request a client certificate on inbound TLS, and
   require proof of key possession and valid certificate times. On outbound
   TLS, complete the handshake and call `VerifyAndPin` using the canonical
   endpoint before publishing the connection, emitting `EVENTS::CONNECT`, or
   sending/processing LLP data. Reject missing certificates, invalid times,
   mismatches and persistence failures. Do not mistake an OpenSSL callback
   accepting a self-signed certificate for peer authentication. A requested
   TLS connection must fail if SSL allocation or setup fails; it must never
   continue with an unencrypted socket.
3. **One outbound decision path.** Route manager attempts in `server.cpp`,
   `MakeConnections` seed and `-connect` calls in `include/global.h`,
   `-addnode`, `ConnectNode`, and public `AddConnection` through the same
   Tritium-specific transport selector. The two
   `DataThread::NewConnection` overloads currently publish separately; both
   must enforce the handshake gate. Preserve unrelated protocol behavior.
4. **Typed outcomes.** Distinguish TCP endpoint-unavailable from TLS
   handshake, certificate, pin, local I/O and shutdown failures. Only an
   unknown endpoint with an unavailable TLS service may try plaintext in
   compatibility mode; initially treat only an explicit TCP connection
   refusal as eligible, not a timeout, network error or TLS error. An
   on-path attacker can still forge a refusal on first contact. Never mark a
   peer connected until the selected transport passes its checks.
5. **No race to plaintext.** Serialize decisions for each canonical endpoint
   or recheck persisted pin state immediately before publishing a plaintext
   connection, under the same synchronization as pin creation. Test concurrent
   first connections and separate processes sharing a data directory. An
   error or conflicting first-contact write must not become a plaintext
   success.
6. **Listener and lifecycle.** In TLS-required mode, do not open the plaintext
   listener. For compatibility mode, explicitly document the inbound
   limitation above. Verify the TLS context outlives sockets, and bound
   concurrent handshakes and timeouts so stalled clients cannot monopolize
   the listener. Handle TLS read/write backpressure and shutdown without
   losing or duplicating bytes.

Keep the feature opt-in until the integration and operational gates below are
met. Proposed node flags are `-p2ptls` (default off), `-p2ptlsrequired`
(requires `-p2ptls`) and a validated `-p2ptlsport`. They must not alter
mining or other servers' TLS settings. The Interface currently passes
`-p2pssl`, which the node ignores; do not silently repurpose that argument or
the existing `-ssl` and `-sslrequired` behavior. Coordinate any Interface
migration and report unsupported or conflicting configurations explicitly.

## Required validation

- Two real node instances discover and connect over TLS, exchange Tritium
  packets and synchronize; repeat after restarting both nodes with the same
  identities and pins. Confirm TLS is actually negotiated.
- Exercise manager, seed, manual `-connect`, `-addnode` and `ConnectNode`
  paths; use both default and explicit ports and two services sharing an IP.
- An unknown legacy peer can connect only in compatibility mode. A known
  peer never falls back after TLS refusal, timeout, malformed handshake,
  changed key, expired certificate, pin-store error or restart. TLS-required
  mode refuses all plaintext, including accepted inbound connections.
- Verify no LLP connect event or packet is delivered before a successful pin
  decision. Cover concurrent connections, pin-creation races, DNS/alias
  changes, missing client certificates, invalid storage permissions,
  shutdown during handshake, and certificate/key rotation procedures.
- Exercise fragmented and coalesced packets, TLS WANT_READ/WANT_WRITE retries,
  reconnects, synchronization, burst load and resource exhaustion. Compare
  throughput and stability with plaintext and run multi-day mining and sync
  before considering TLS as a default.
