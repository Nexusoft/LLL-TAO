# P2P TLS Integration Plan

**Status: opt-in POSIX test pilot, not a production transport.** The pilot
uses a separate TLS 1.2+ context and Tritium/network-specific ALPN. Both sides
present a certificate; outbound connections check or persist the peer's public
key before emitting the Tritium connect event. No mode dials plaintext once
the pilot is enabled. Plaintext inbound is permitted only in compatibility mode.

## Staged test

1. **Framing and mining.** Validate fragmented Tritium headers independently
   (LLL-TAO #754; the pin branch already carries the same repair). With the
   mining TLS foundations (LLL-TAO #753 and NexusMiner #739), use an isolated
   node plus miner and start with `miningssl=1` and `miningsslrequired=1`.
   Follow the [mining configuration](../mining/mining-server.md#ssltls-encryption).
   Try both logical lanes (`8323` with TLS destination `8325`, then `9323`
   with TLS destination `9325`). Check Falcon authentication, work, a real
   submission, and reconnect on both lanes. Repeat with a trusted client
   certificate, a missing certificate and an untrusted certificate when
   `miningsslclientca` is set. Keep a separate plaintext baseline for comparison.
2. **Tritium strict mode.** After the stack is merged, build Core and run
   `python3 tests/smoke/p2p_tls.py ./nexus`. It starts temporary loopback Core
   processes and checks VERSION exchange over TLS, strict plaintext listener
   suppression, inbound certificate requirement, pin restart persistence, a
   replacement-key rejection, and mixed TLS/plaintext inbound from the same
   IP in compatibility mode. For a manual test set `p2ptls=1`,
   `p2ptlsrequired=1`, `p2ptlslocal=1`, and a unique `p2ptlsport` on each
   listener. Set `connect=127.0.0.1:<other-node-tls-port>` on the dialer.
   Verify `system/list/peers` reports `tls: true` and a nonzero `version`.
3. **Compatibility and Interface.** Remove `p2ptlsrequired` only on a test
   listener. Confirm a legacy inbound peer can coexist with a TLS inbound
   peer from the same address. Confirm pilot nodes still refuse to dial
   plaintext. If testing through the Interface, keep its API settings unchanged
   and put the `p2ptls` settings in the embedded Core's `nexus.conf`. Do not
   assume a Core binary without the pilot enforces these settings.

## VPN and address changes

Changing the dialer's VPN server or source IP does not change its persistent
key or the pin for its destination. If the receiver restricts its TLS port,
its allowlist and firewall must permit the new source IP; check the IP it
actually sees after VPN/NAT. Nonstandard TLS ports normally require an allowlist.
For example, `llpallowip=203.0.113.42:7888` allows that source on port 7888;
this parser accepts exact IPv4 octets and `*` wildcards, not CIDR. Keep any
allowlist or firewall changes as narrow as practical. Existing connections
may drop when the route changes. A VPN must permit inbound port forwarding
if other nodes need to reach a listener through it; an outbound-only VPN need
not accept inbound connections.

The self-signed certificate is not bound to an IP address or hostname. Keep
the same network data directory and `p2p-tls/identity.pem` when changing VPN
servers or restarting; changing or losing the key causes peers that pinned
this destination to reject it. Check system time and certificate expiry as
well. Never share `identity.pem`: it contains the private key.

If the *destination* changes IP, an explicitly configured stable DNS name
and TLS port retain the same outbound pin, so the new server must present
the same key. DNS answers can be cached for the life of a process; restart
the dialer after changing DNS. Pilot `-connect` and `-addnode` attempts occur
at startup/resume, not as recurring hostname retries. Connecting to a new
numeric IP or different hostname/port instead creates a separate TOFU pin:
independently verify the key on first contact; trust does not transfer from
the old endpoint. Manager-discovered numeric endpoints likewise do not
inherit a hostname pin. Never disable verification or delete pins just
because a VPN address changed.

Use distinct data directories; `p2p-tls/identity.pem` and `.pin` files are
created below the network's data directory. Keep both in private backups. Do
not delete a pin to recover connectivity without independently verifying the
replacement key. Loss of the identity or changing the destination name/port
does not migrate trust. The pilot has no automatic renewal or rotation.

## Pilot endpoint contract

`-p2ptlsport` sets the local TLS listener; `-p2ptlspeerport` sets the
default remote TLS port. Both default to 7888 on mainnet and 7888 plus
the testnet number minus one on numbered testnets. They are independent of
`-port`, which remains the legacy service port. A manual `-connect` or
`-addnode` can specify `host:tls-port` (bracket IPv6 with a port).
`-p2ptlslocal=1` binds both Tritium listeners to loopback and disables their
UPnP mappings; without it the enabled listeners bind publicly. For a routed
test, set `llpallowip=<peer-source-ip>:<tls-listener-port>` on the receiving
node and add a separate entry for the plaintext listener in compatibility
mode. Use the source IP the receiver sees after NAT. This allowlist grants
network access; it does not identify a peer or associate plaintext with a pin.
`-addnode` attempts the explicit endpoint at startup/resume; recurring
manager discovery uses numeric addresses and the default destination port.
There is no advertised TLS-port capability or authenticated DNS/IP alias
binding. Pins are scoped by network, logical host and TLS destination port;
numeric manager entries do not inherit DNS pins.

## Remaining production design

## Security and compatibility

Use a dedicated P2P TLS context with the persistent node key. Prefer ChaCha20
where available, retain AES-GCM, and require TLS 1.2 or newer. Keep Tritium
packet formats unchanged. Do not reuse the global SSL context: its certificate
verification callback accepts every certificate.

Automatic first-contact pinning (TOFU) establishes continuity of a peer key,
not the operator's identity. An attacker can intercept the first connection.
Any future opportunistic outbound fallback would add another downgrade risk:
an attacker could make an unknown TLS endpoint appear unavailable.
A pin does not authenticate another DNS alias or IP
address. Logged-in Interface keys are not used: Tritium login AUTH currently
does not verify its signature.

Provide an opt-in compatibility mode for legacy nodes and a TLS-required mode
that refuses plaintext inbound and outbound. A known outbound endpoint must
never fall back to plaintext, including after restart. A failed handshake,
pin mismatch or storage error is not evidence that an endpoint is legacy.
TLS-required mode must fail closed if TLS cannot be initialized.
The listener still performs one handshake at a time: an allowed client can
stall it until the handshake deadline. Admission checks do not replace
connection-rate limits or the remaining concurrent-handshake work.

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
   handshake, certificate, pin, local I/O and shutdown failures.    Only an
   unknown endpoint with an unavailable TLS service could be eligible for a
   future opt-in outbound fallback; initially treat only an explicit TCP connection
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
met. The pilot flags `-p2ptls` (default off), `-p2ptlsrequired`
(requires `-p2ptls`) and `-p2ptlsport` do not alter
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
- A legacy peer can connect inbound only in compatibility mode. Pilot peers
  never dial plaintext, including after TLS refusal, timeout, malformed handshake,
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
