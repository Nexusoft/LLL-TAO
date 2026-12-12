# Encrypted mining transports: TLS and Noise

| Transport | Status | Server identity |
| --- | --- | --- |
| Native mining TLS | Configurable for isolated lab testing only. Stream handling and sustained mining are not validated for deployment. | A PEM certificate and matching private key; the miner verifies the certificate chain and server name or IP. Optional mutual TLS also verifies miner certificates. |
| Mining Noise v1 | Experimental, opt-in node and NexusMiner transport on native 64-bit Linux. | A persistent X25519 mining key and miner-side first-use pinning. No certificates. |

For remote mining today, use a trusted VPN or other authenticated encrypted
tunnel and restrict the mining listener to the trusted network. Do not expose
plaintext mining on an untrusted network. The legacy genesis-derived wrapper
is not a confidential tunnel. Neither TLS nor Noise replaces Falcon mining
authentication or changes reward routing, public P2P, or staking.

## Native TLS: isolated lab setup

**Requirements:** matching TLS-capable LLL-TAO and NexusMiner builds using
OpenSSL 1.1.1 or newer (not the legacy OpenSSL 1.0 build configuration), a
synchronized node with normal mining configuration, and a miner configured
for the intended channel, genesis, and Falcon authentication. Use the
[NexusMiner setup and templates](https://github.com/NamecoinGithub/NexusMiner/tree/MINER/configs)
for those application settings. Use a PEM server certificate chain with a
subject alternative name (SAN) matching the DNS name or IP the miner verifies,
and a matching PEM private key readable only by the node service account.
Use system trust for a publicly trusted certificate or install the private
CA's PEM bundle on the miner.

1. Add these settings to the lab node's `nexus.conf` and restart the node:

   ```ini
   mining=1
   miningssl=1
   miningsslrequired=1
   miningsslcertificate=/absolute/path/server-chain.pem
   miningsslcertificatekey=/absolute/path/server-key.pem
   llpallowip=192.0.2.10:8325
   ```

   `miningsslrequired=1` suppresses both plaintext mining listeners. Restrict
   access to the selected TLS port to lab miners. Replace the example IP in
   `llpallowip` with the miner's IPv4 source address as seen by the node
   (`127.0.0.1` for loopback). Use the selected TLS port in that entry;
   repeat for additional lab miners. The default ports are the same on
   mainnet and testnet:

   | LLP lane | NexusMiner `[wallet] port` (framing) | NexusMiner `[tls] ssl_port` (destination) | Node TLS port override |
   | --- | --- | --- | --- |
   | Legacy | `8323` | `8325` | `mininglegacysslport` |
   | Stateless | `9323` | `9325` | `miningstatelesssslport` |

   If you override a TLS port, change `ssl_port`, not the framing selector.
   Prime and Hash are mining channels, not LLP lanes.
2. In the miner's TOML `.config` file, set the wallet and TLS fields below
   (legacy lane shown). Keep the other template settings appropriate to your
   miner. Start it with `./NexusMiner miner.config`.

   ```toml
   [wallet]
   ip = "mining.example.net"
   port = 8323

   [tls]
   enable_tls = true
   ssl_port = 8325
   tls_verify_peer = true
   tls_ca_cert_path = "/absolute/path/mining-ca.pem"
   tls_server_name = ""
   ```

   An empty `tls_ca_cert_path` uses system trust. An empty `tls_server_name`
   verifies the connected host; if set, the override applies to failover
   endpoints too. Use a TLS-capable miner: older miners may ignore these
   options, which is another reason to disable the plaintext listeners.
3. For **mutual TLS**, set `miningsslclientca=/absolute/path/client-ca.pem`
   on the node and set both `tls_client_cert_path` and `tls_client_key_path`
   in the miner's `[tls]` section. If needed, set `tls_client_key_password`
   there as well. The miner still needs independent trust in the node
   certificate. Restart both sides after updating their configuration.
4. Check the node logs for the expected TLS port and plaintext suppression.
   Confirm that the miner verifies the certificate and receives work after
   Falcon authentication. In the lab, confirm that the wrong CA or server
   name fails without fallback, and that mTLS refuses a missing client
   certificate. A successful TLS handshake alone does not establish that
   the miner can submit work or run reliably. Set node `verbose=3` for TLS
   diagnostics.

## Noise v1: Linux solo-mining pilot

Noise wraps the entire mining connection, including Falcon authentication,
work and submissions. It does not encrypt P2P, API or staking traffic. The
node and miner must both be Noise-enabled native 64-bit Linux builds. Current
macOS and Windows binaries do not support this transport; use a trusted tunnel
for remote connections on those platforms. Noise is experimental: one
successful local block does not establish sustained or remote reliability.

### Build and test the node

Install the normal [Linux build dependencies](../../build/build-linux.md)
and Rust/Cargo 1.88 or newer. Rustup's current stable toolchain is recommended:
distribution packages may be too old for `Cargo.lock`. After installing rustup,
run `source "$HOME/.cargo/env"` and check `rustc --version` and
`cargo --version`. From the LLL-TAO root:

```sh
make -f makefile.cli -j"$(nproc)" MINING_NOISE=1 CARGO="$HOME/.cargo/bin/cargo +stable" nexus
make -f makefile.cli MINING_NOISE=1 CARGO="$HOME/.cargo/bin/cargo +stable" test-mining-noise-socket
"$HOME/.cargo/bin/cargo" +stable test --locked --manifest-path src/LLP/mining-noise/Cargo.toml
```

The first command must finish with `Finished building nexus`; the Rust
library alone is not the node executable. The socket helper and Rust tests
exercise the transport but do not prove that the full node can mine. First
builds download the locked Cargo dependencies. Do not delete `Cargo.lock` to
work around an old Cargo version.

### Configure and verify

1. On a synchronized Linux node with an unlocked mining session, add to its
   existing `nexus.conf` and restart:

   ```ini
   mining=1
   miningnoise=1
   ```

   These settings require a full node. Noise replaces plaintext on **both**
   ordinary mining listeners: legacy port 8323 and stateless port 9323 by
   default. Older miners and non-Noise miners cannot connect. Do not combine
   with `miningssl` or `miningsslrequired`. Restrict access to trusted miners.
2. Use a matching Noise-enabled NexusMiner and the appropriate existing
   genesis, Falcon keys and channel. In its `.config` file, set:

   ```toml
   [wallet]
   ip = "127.0.0.1"
   port = 9323

   [noise]
   enable = true

   [tls]
   enable_tls = false
   ```

   For JSON `.conf`, use `enable_noise: true`. Port 8323 selects legacy
   framing, while 9323 selects stateless; both carry Prime and Hash. Noise
   uses the regular mining port, not the dedicated TLS ports.
3. Check node startup for `Mining Noise enabled on the mining listeners
   (plaintext mining disabled)` and the miner for `[Noise] Mining transport
   established`. The first-use key warning is expected on initial enrollment.
   Then verify successful Falcon authentication, work arrival, and an accepted
   submission. The establishment message alone proves only the handshake.
   Quiet logs after establishment are normal; `nseqdiag=1` is an unrelated
   sequence diagnostic, not a Noise traffic log.

### Identity and failure handling

The node stores its persistent private identity in
`mining-noise/identity.key` under its network data directory; it must belong
to the node account and have no group/other access. Protect and back up this
file. The miner stores endpoint-specific pins under `$HOME/.nexusminer-noise`.
The first connection uses trust on first use: a remote attacker can intercept
it. On initial local enrollment, record the public key logged by a miner
connecting over loopback on the node itself; compare that value over a trusted
channel with the remote miner's first-use key. A VPN is recommended for remote
testing. This verifies initial trust only when the node and local machine are
themselves trusted.
Never publish the node's private identity or Falcon private key.

A changed identity causes the miner to reject the connection; do not blindly
delete pins. Verify any deliberate rotation out of band before re-enrolling.
Existing sessions are not reset by replacing an identity file; restart the
node for new connections, and disconnect sessions if compromise is suspected.
Both peers fail closed on handshake or record errors, without plaintext
fallback. Node logs report handshake failures; a binary without Noise refuses
`miningnoise=1`. Keep certificate TLS disabled while using Noise.

### More tests and implementation details

From a matching NexusMiner checkout, run
`bash scripts/test-mining-noise.sh /absolute/path/to/LLL-TAO` for the
cross-language codec and pin tests. For an isolated live loopback test of
both binaries, stop any service using local port 8323 and run:

```sh
python3 scripts/test-mining-noise-live.py /absolute/path/to/nexus /absolute/path/to/NexusMiner
```

The live test uses temporary credentials and an isolated test chain, checks
both framing lanes, rejects plaintext and a changed identity, and exercises
Falcon exchange; it does not mine or validate production readiness. See the
[crate README and C ABI](../../../src/LLP/mining-noise/README.md) for handshake,
record limits, deadlines, security limitations and socket tests.
