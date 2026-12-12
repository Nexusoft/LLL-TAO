# Build Nexus on Debian or Ubuntu

To build the `NODE5` branch:

```sh
sudo apt-get update
sudo apt-get install -y git
git clone --branch NODE5 https://github.com/NamecoinGithub/LLL-TAO.git
cd LLL-TAO
sudo bash contrib/devtools/install-build-deps.sh
make -f makefile.cli -j4 nexus
```

For a release build, check out the matching tag from
[releases](https://github.com/NamecoinGithub/LLL-TAO/releases) before compiling.
The bootstrap script installs the build tools, OpenSSL and Berkeley DB
development dependencies, and checks that the Berkeley DB C++ headers compile.
Adjust `-j4` to fit the host's available memory and CPU.

For a non-system Berkeley DB installation, pass `BDB_INCLUDE_PATH` and
`BDB_LIB_PATH` to `make`. Shared libraries must also be discoverable at
runtime. See [build parameters](build-params-reference.md) for other options.
For the optional experimental Noise transport, follow the
[Linux Noise build instructions](../current/mining/encrypted-mining-transports.md#build-and-test-the-node).

Review the [example node configuration](../../config/nexus.conf.minimal) and the
[configuration reference](../reference/nexus.conf.md). If you need a new
config, copy the example to `~/.Nexus/nexus.conf`, enable only the services you
need, and restrict file permissions before adding any credentials. Do not
overwrite an existing config.

Run `./nexus` from the checkout. By default it runs in the foreground; allow
the node to synchronize before using it for mining or staking.
