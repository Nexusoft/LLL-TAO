# Nexus node release candidate

This package contains the full node, an example localhost mining configuration,
the source revision, and mining transport documentation. Review the example,
replace its credentials, and place it in your node data directory before use.
Keep existing wallet and chain data backed up. The example is not loaded until
copied to `nexus.conf`.

Linux packages include experimental mining Noise; enable it only with a
matching Noise-enabled miner. The macOS and Windows node packages do not
include Noise. Native mining TLS is experimental and not ready for deployment.
See `encrypted-mining-transports.md` and the online
[mining setup guide](https://github.com/NamecoinGithub/LLL-TAO/blob/NODE5/docs/current/mining/encrypted-mining-transports.md)
for details.

Linux packages require compatible system C++ runtime, OpenSSL and Berkeley DB
libraries. macOS packages include the Berkeley DB runtime and use statically
linked OpenSSL. Verify the archive's SHA-256 checksum before extracting it.
