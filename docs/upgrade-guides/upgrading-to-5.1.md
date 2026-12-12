# Upgrading a Nexus node for stateless mining

1. Stop the node gracefully (use `Ctrl+C` if it is running in the foreground).
   After it stops, make a private backup of the full
   [data directory](../reference/nexus.conf.md#configuration-formats),
   including configuration and wallet data. Record the current node and
   miner versions.
2. Select a matching node and miner build. Download the package for your
   platform from [node releases](https://github.com/NamecoinGithub/LLL-TAO/releases)
   and verify its published SHA-256 checksum, or build from the corresponding
   source tag with the [platform guides](../README.md#build). Read the
   selected release notes before replacing a running installation.
3. Keep the existing `nexus.conf`. For mining, compare it with the
   [localhost sample](../../config/nexus.conf.localhost-mining) and the
   [configuration reference](../reference/nexus.conf.md). `mining=1`
   starts the stateless listener at `9323` and the legacy listener at `8323`
   on mainnet and testnet by default. Set `legacyminingport=0` if it is not
   needed. No broadcast or public mining access is needed for a local miner.
4. Start the node on the intended network. Wait for synchronization and
   unlock the mining session before starting NexusMiner. Configure the
   chosen lane, channel, authentication, and reward settings using the
   [NexusMiner templates](https://github.com/NamecoinGithub/NexusMiner/tree/MINER/configs)
   and [migration guide](https://github.com/NamecoinGithub/NexusMiner/blob/MINER/docs/upgrade-guides/legacy-to-stateless.md).
5. Confirm the node reports the expected listener and that the miner
   authenticates and receives a template. See the
   [troubleshooting guide](../current/troubleshooting/mining-server-issues.md)
   if the miner cannot connect or obtain work.

For remote miners, use a trusted encrypted tunnel and port-scoped access
rules. Native mining TLS is experimental; Noise is an opt-in Linux pilot.
See [encrypted mining transports](../current/mining/encrypted-mining-transports.md).

Do not assume an older executable can read data modified by a newer build.
If rollback is necessary, follow the release's compatibility guidance and
keep the pre-upgrade backup intact.
