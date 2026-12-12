# Falcon verification for mining sessions

The node and NexusMiner use a Falcon challenge-response handshake to
authenticate a mining session. This is separate from network access,
transport encryption, and the node's signature-chain login.

## What the node verifies

1. The miner sends `AUTH_INIT` to begin the handshake.
2. The node issues `AUTH_CHALLENGE`; the miner signs the challenge and
   sends `AUTH_RESPONSE`.
3. The node verifies the response against the miner public key and binds
   successful authentication to the session, then sends `AUTH_RESULT`.
   Subsequent work submissions are checked against the session key; block
   acceptance still requires the usual ledger validation.

The control messages use the framing of the selected mining lane. See the
[handler entry points](../../../src/LLP/include/auth_response_handler.h),
[verification implementation](../../../src/LLP/stateless_miner.cpp), and
[opcode definitions](../../../src/LLP/include/opcode_utility.h) for wire and
implementation details. The stateless lane uses `0xD0CF` through `0xD0D2`
for these four messages, respectively.

## Configuration and troubleshooting

- Configure the key and network settings on the miner using the
  [NexusMiner mining setup guide](https://github.com/NamecoinGithub/NexusMiner/blob/MINER/configs/README.md).
  Keep the private key on the miner. The examples retain `falcon=1` for
  transition reference, but no reader for that flag was identified in the
  current node source. `minerallowkey` and `physicalsigner` are not known
  node-side controls on this branch; the setup guide's conditional miner key
  whitelist step does not apply to NODE5.
- Verify the miner connects to the configured legacy or stateless lane.
  For non-loopback miners, use the node's
  [port-scoped allowlist](../../reference/nexus.conf.md#llpallowip) over a
  trusted encrypted network. Falcon authentication alone does not encrypt
  the connection.
- A successful handshake does not mean work is available. If the miner
  authenticates but receives no template, check node synchronization,
  the mining unlock state, and reward/channel settings in the
  [troubleshooting guide](../troubleshooting/mining-server-issues.md).

The [early design](https://github.com/NamecoinGithub/LLL-TAO/blob/5b225a708627da281ceb78f06c93b4d4568dabac/docs/current/authentication/falcon-verification.md)
is retained in Git history, not as an operator runbook or wire specification.
