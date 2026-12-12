# Build Nexus on Raspberry Pi and other ARM64 Linux hosts

Use a 64-bit Debian-based OS on an ARM64 board (`uname -m` should report
`aarch64`). Use an SSD with room for a growing database for a full node.
32-bit Raspberry Pi boards and operating systems are not covered by this guide;
`32BIT=1` in the makefile selects x86, not ARM.

Follow the [Linux guide](build-linux.md) through dependency installation.
From the LLL-TAO checkout, build with:

```sh
make -f makefile.cli -j2 ARM64=1 ARM64_FLAGS=-march=armv8-a nexus
```

Reduce the job count if the compiler runs out of memory. For other build
variants, see the [build parameters](build-params-reference.md).

## Run and connect

1. Review the [configuration reference](../reference/nexus.conf.md) before
   configuring `~/.Nexus/nexus.conf`. Use a full node for mining; light-client
   mode does not start mining listeners.
2. Run `./nexus` in the foreground on the first start. Let it synchronize.
   The current log is `~/.Nexus/log/0.log` on mainnet.
3. To administer the node from another machine, prefer an SSH session on
   the Pi for CLI commands. Keep API and legacy RPC local rather than
   opening them to the Internet. If you connect Nexus Interface over a
   trusted tunnel, use its
   [connection diagnostics](https://github.com/NamecoinGithub/NexusInterface/blob/Merging/README.md#connection-diagnostics)
   to check the selected endpoint. For remote mining, follow the
   [mining transport guide](../current/mining/encrypted-mining-transports.md).
