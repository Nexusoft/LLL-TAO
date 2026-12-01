# Nexus LLL-TAO Windows Node Release

This portable package contains `nexus.exe`, an example localhost mining
configuration, and dependency DLLs when the build is dynamically linked.

## Quick start

1. Extract the ZIP to a folder such as `C:\NexusNode`.
2. Create the Nexus config directory under your Windows APPDATA folder if it
   does not already exist, then copy `nexus.conf.example` there:

   ```powershell
   New-Item -ItemType Directory -Force "$env:APPDATA\Nexus"
   Copy-Item .\nexus.conf.example "$env:APPDATA\Nexus\nexus.conf"
   ```

   This usually maps to
   `C:\Users\YourUsername\AppData\Roaming\Nexus\nexus.conf`.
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
