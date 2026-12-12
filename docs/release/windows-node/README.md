# Nexus LLL-TAO Windows Node Release

This portable package contains `nexus.exe`, an example localhost mining
configuration, and dependency DLLs when the build is dynamically linked.
This Windows build does not support mining Noise. Native mining TLS is
experimental and not ready for deployment; use a trusted tunnel for remote
mining.

The MSYS2 Windows package uses Berkeley DB 6.2, distributed under AGPL-3.0
or later. Back up your wallet before moving between Berkeley DB versions.
`third-party-licenses` contains the runtime license notices, and
`MSYS2_PACKAGES.txt` records installed dependency versions. The matching
[node source](https://github.com/NamecoinGithub/LLL-TAO) is identified by
`SOURCE_COMMIT.txt`; the [MSYS2 Berkeley DB build recipe](https://github.com/msys2/MINGW-packages/tree/master/mingw-w64-db)
identifies its upstream source and patches.

## Quick start

1. Compare the ZIP's SHA-256 (`Get-FileHash .\nexus-node-windows.zip`)
   with the digest published for the downloaded asset. Then extract the ZIP
   to a folder such as `C:\NexusNode`.
2. Create the Nexus config directory under your Windows APPDATA folder if it
   does not already exist, then copy `nexus.conf.example` there:

   ```powershell
   New-Item -ItemType Directory -Force "$env:APPDATA\Nexus"
   $conf = "$env:APPDATA\Nexus\nexus.conf"
   if (-not (Test-Path -LiteralPath $conf)) {
       Copy-Item .\nexus.conf.example $conf
   }
   ```

   This usually maps to
   `C:\Users\YourUsername\AppData\Roaming\Nexus\nexus.conf`. If the file
   already exists, back it up and merge the settings you need.
3. Replace the placeholder RPC/API credentials and choose a wallet-session setup:
   - For unattended mining, uncomment `autologin=1`, `username`, `password`, and
     `pin` in `nexus.conf` and fill in an existing sigchain's credentials. After
     starting the node, wait for synchronization and autologin to finish.
   - To avoid storing sigchain credentials in the config, leave autologin disabled
     and, after starting and synchronizing the node, log in through the API and
     unlock the default session for mining.

   Complete one of these options before starting the miner. Falcon miner
   authentication does not replace the node's wallet-signing session.
4. Start the node:

   ```powershell
   .\nexus.exe
   ```

5. Start `NexusMiner.exe` on the same machine and point it at
   `127.0.0.1:9323` for stateless mining.

The example config enables both mining lanes for localhost use:

- Stateless mining: `127.0.0.1:9323`
- Legacy mining: `127.0.0.1:8323`

## Files

- `nexus.exe` - Nexus LLL-TAO node binary.
- `nexus.conf.example` - localhost node config for pairing with
  `NexusMiner.exe`.
- `SHA256SUMS.txt` - checksums for files inside this package.
- `*.dll` - runtime libraries copied from the build environment when required.

## Validation checklist

- Verify the ZIP checksum before extracting.
- Run `nexus.exe` on a clean Windows host to confirm no DLLs are missing.
- Confirm `%APPDATA%\Nexus\nexus.conf` is loaded and the mining ports bind.
- Confirm `NexusMiner.exe` can connect to `127.0.0.1:9323`.
