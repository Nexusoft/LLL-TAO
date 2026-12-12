# Nexus Node Configuration Reference (nexus.conf)

This reference applies to the `NODE5` branch of LLL-TAO. NexusMiner reads a
separate [TOML configuration](https://github.com/NamecoinGithub/NexusMiner/blob/MINER/configs/README.md).

## Configuration Formats

| Platform | Default configuration file |
| --- | --- |
| Linux | `~/.Nexus/nexus.conf` |
| macOS | `~/Library/Application Support/Nexus/nexus.conf` |
| Windows | `%APPDATA%\Nexus\nexus.conf` |

Use one `key=value` per line without the command-line `-` prefix. `#` starts a
comment at the beginning of a line or after whitespace in an unquoted value.
For literal values that contain whitespace followed by `#`, use matching
single or double quotes. Repeat only settings that accept multiple values
(such as `llpallowip`); the first occurrence of a scalar setting is used.
Restart the node after changing the file.

Use `-datadir=/path/to/data/` on the command line to select another base
directory, and `-conf=filename.conf` to select a different config filename
within that directory. Testnet chain data and logs are stored under the
`testnet/` subdirectory; put the config in the base directory for a full node.
Back up existing data and do not overwrite an existing config with an example.

Protect configuration files containing credentials with `chmod 600` on
POSIX, or restrict their file permissions to the intended Windows user.
Keep real credentials out of version control.

## Mining Server Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `mining` | `0` | Enable mining listeners on a full node, not in client mode. |
| `miningport` | `9323` | Stateless (16-bit framing) listener on mainnet and testnet. |
| `legacyminingport` | `8323` | Legacy (8-bit framing) listener on both networks. Set to `0` to disable this lane. |
| `miningthreads` | `8` | LLP worker threads per mining lane, not the miner's CPU worker count. |
| `miningtimeout` | `300` seconds | Fallback socket read-idle timeout for both lanes. |
| `miningstatelesstimeout` | Falls back to `miningtimeout` | Override the stateless lane timeout. |
| `mininglegacytimeout` | Falls back to `miningtimeout` | Override the legacy lane timeout. |
| `miningddos` | `0` | Enable mining LLP connection/request scoring. |
| `miningcscore` | `1` | Connection score threshold when mining DDoS protection is enabled. |
| `miningrscore` | `500` | Request score threshold when mining DDoS protection is enabled. |
| `miningtimespan` | `60` seconds | Mining DDoS scoring window. |

Authenticated miners are exempt from the socket read-idle timeout; the mining
session has its own [keepalive rules](../current/keepalive-unified-protocol.md).
`maxconnections`, `maxincoming` and `threads` tune Tritium P2P, not mining
listeners. See the [mining server guide](../current/mining/mining-server.md) and
the [listener factory](../../src/LLP/include/mining_server_factory.h).

### Mining transport

Use loopback for a miner on the same host. For remote miners use a trusted VPN
or authenticated encrypted tunnel, restrict the mining ports at the firewall,
and list only the required source addresses in `llpallowip`. The legacy
genesis-derived wrapper does not provide transport confidentiality.

Native mining TLS (`miningssl`) is for isolated lab testing only. Mining Noise
(`miningnoise`) is an experimental, opt-in mode requiring matching native
64-bit Linux node and miner builds; it replaces plaintext on the mining ports
and cannot be enabled together with mining TLS. See the
[transport guide](../current/mining/encrypted-mining-transports.md) for all
transport settings and their requirements.

## Network Configuration

| Setting | Default | Meaning |
| --- | --- | --- |
| `testnet` | `0` | Set to `1` for the public testnet. Use a separate data directory for isolated experiments. |
| `port` | `9888` on mainnet | Tritium P2P port. Use the same setting when making a port-scoped allowlist. |
| `listen` | `1` on a full node, `0` in client mode | Enable incoming Tritium P2P connections. This is not a switch for the mining or API listeners. |
| `maxconnections` | `100` | Total Tritium P2P connections. |
| `maxincoming` | `84` | Incoming Tritium P2P connections. |
| `threads` | `4` | Tritium P2P worker threads. |

### `llpallowip`

Non-loopback miners need a port-scoped allowlist entry for each listener
they connect to. Use the miner's IPv4 source address as seen by the node
and the actual destination port. Repeat the key for multiple entries:

```ini
llpallowip=192.0.2.10:9323
llpallowip=192.0.2.11:8323
```

Replace these documentation addresses with the miner's VPN IPv4 address
as seen by the node; NAT or a tunnel may change it. Repeat for each miner
and each lane used. A portless `llpallowip=127.0.0.1` is ignored by the
filter parser, although loopback (`127.0.0.1` and `::1`) is already allowed.

The following settings were previously used as VPN references:

```ini
#llpallowip=0.0.0.0:9323
#llpallowip=0.0.0.0:8323
```

In the current `NODE5` source these match only the literal peer address
`0.0.0.0`; they do not mean "all interfaces" or match arbitrary VPN
addresses. They are retained for historical troubleshooting, not as
verified VPN settings. If a previous deployment needed them, check the exact
node version and the source address seen at the listener before changing it.
Octet wildcards such as `192.0.2.*:9323` are supported; CIDR notation is not.
`*.*.*.*:9323` and `*.*.*.*:8323` match all IPv4 sources on the respective
ports, so use them only when firewall rules restrict access to a trusted
network. The wildcard does not itself configure a VPN or encrypt traffic.

For VPN troubleshooting, verify the tunnel is connected on both hosts,
that the miner targets the node's VPN address and the intended lane, and
that the firewall allows the traffic. Check the node log for `Denied by
allowip whitelist` and the peer address it reports. A successful TCP
connection alone does not establish that authentication, work delivery, and
block submission work. No end-to-end VPN test has been established here.

A remote API or RPC listener also needs its own permissions; a mining entry
never grants access to other ports.

For details, see the [argument parser](../../src/Util/args.cpp) and
[permission checks](../../src/LLP/permissions.cpp). P2P TLS has a separate
[experimental runbook](../current/node/p2p-tls-integration-plan.md).

## Authentication & Security

`falcon=1` is retained in the mining examples as a transition reference.
The current `NODE5` source has Falcon authentication handlers but no
identified reader for the `falcon` configuration key. Its presence does not
establish that a miner can authenticate, and its behavior in a different
version or deployment has not been tested here. `minerallowkey` is not a
supported node access control on this branch. Use the network restrictions
above. Do not copy miners' private keys to the node.

The node needs a synchronized chain and an unlocked mining session to serve
work. For unattended operation with an existing signature chain in
single-user mode, configure:

```ini
autologin=1
username=YOUR_SIGCHAIN_USERNAME
password=YOUR_SIGCHAIN_PASSWORD
pin=YOUR_SIGCHAIN_PIN
```

Leave those settings unset if unlocking manually. Signature-chain login
credentials are distinct from `apiuser`/`apipassword` and
`rpcuser`/`rpcpassword`.

## Performance Tuning

The `dbcache` setting configures the legacy Berkeley DB cache in MiB
(default `25`); it is not a global cache for all node databases.
Keep the defaults unless a measured workload warrants tuning.

## Logging Configuration

Logs are written under `log/` in the network data directory, with `0.log`
as the active file. `verbose` controls diagnostic detail (default `0`),
`logfiles` sets the rotation count (default `20`), and `logsizeMB` sets the
rotation threshold (default `5` MiB). `log`, `logfile` and `logtimestamps`
are not configuration switches on this branch.

## API/RPC Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `apiuser`, `apipassword` | Not set | HTTP Basic authentication credentials. Both are needed to start the authenticated API listener. |
| `apiauth` | `1` | Keep authentication enabled; `0` starts the API without credentials and should not be used for remote access. |
| `apiport` | `8080` / `7080` | HTTP API port (mainnet / testnet). |
| `apissl`, `apisslrequired` | `0` | Enable API TLS, or require it when TLS is enabled. |
| `apisslport` | `8443` / `7443` | HTTPS API port (mainnet / testnet). |
| `apithreads` | `8` | API worker threads. |
| `apiremote` | `0` | Keep the API local unless deliberately configuring remote access. |
| `apiddos` | `1` | Enable API connection/request scoring. |
| `apicscore`, `apirscore` | `5`, `5` | API connection and request score thresholds. |
| `apitimespan`, `apitimeout` | `60`, `30` seconds | API scoring window and idle socket timeout. |
| `rpcuser`, `rpcpassword` | Not set | Both credentials are needed to start legacy RPC in a wallet-enabled build. |
| `rpcport` | `9336` / `8336` | Legacy RPC port (mainnet / testnet). |
| `rpcthreads` | `4` | Legacy RPC worker threads. |
| `rpcremote` | `0` | Keep legacy RPC local unless deliberately configuring remote access. |

`server=1` does not enable these listeners. `-api` is a CLI selector, not
an API server switch. `sslcertificate`, `sslcertificatekey` and
`sslcabundle` configure the shared TLS context, not the separate mining TLS
context. See the [API quick start](../guides/how-to-api.md) and
[wire protocol](../API/PROTOCOL.MD).

## Database Settings

### Startup after an unclean shutdown

If genesis is unreadable in an existing chain database, the best-chain record
points to an unreadable block, or a full node's saved tip still points to a
successor, the node stops before starting network or staking services.
Recreating genesis or rewriting the tip cannot repair transaction indexes or
other chain state that may have been partially committed. If an LLD database
cannot open safely, startup stops before replaying or clearing recovery
journals. This includes missing or truncated keychain shards, keychain entries
pointing beyond sector files, and missing or empty keychains when sector data
still exists. A full node creates genesis only when all consensus databases
are empty, not when the ledger alone is missing.

Stop the node and preserve a copy of the data directory and logs before
recovery. Restore a known-good, consistent blockchain data backup or resync
from scratch. Keep wallet files and keys separate and backed up; do not delete
them when replacing blockchain data.

## Advanced Settings

| Setting | Default | Meaning |
| --- | --- | --- |
| `daemon` | `0` | Run in the background on supported POSIX builds. |
| `stake` | `0` | Enable staking; a suitable unlocked session is also needed. |
| `client` | `0` | Enable light-client mode; mining listeners are not available in this mode. |
| `peerbestchainrecovery` | `1` | Allow automatic peer-best chain recovery. |
| `llpsleep`, `llpwait` | `0`, `1` ms | General LLP event loop sleep and wait settings; mining-specific paths may override them. |

## Examples

- [Minimal full node](../../config/nexus.conf.minimal)
- [Localhost mining release example](../../config/nexus.conf.localhost-mining)
- [Windows localhost mining release example](../../config/nexus.conf.windows-localhost-mining)
- [Testnet mining](config-examples/mining-node-testnet.conf)
- [Mining through a trusted network](config-examples/mining-node-whitelisted.conf)
- [Mining setup and upgrade checklist](../upgrade-guides/upgrading-to-5.1.md)
