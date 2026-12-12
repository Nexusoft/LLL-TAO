# Nexus API quick start

Set `apiuser` and `apipassword` to strong, unique values in the node's
[configuration file](../reference/nexus.conf.md#apirpc-settings), then start
the node. Keep the HTTP API local; `apiremote` defaults to `0`.
The default HTTP port is `8080` on mainnet and `7080` on testnet.

Use the local CLI with the same node configuration, or send an HTTP request:

```sh
./nexus system/get/info
curl --silent --show-error --user "$NEXUS_API_USER" http://127.0.0.1:8080/system/get/info
```

Set `NEXUS_API_USER` to the configured API username; `curl` prompts for the
password. HTTP Basic authentication is not encryption. Do not expose
plaintext HTTP or send signature-chain credentials to a node you do not
control. Use POST for requests containing credentials instead of placing
them in URLs.

For request formats, HTTPS configuration and JSON responses (`result` on
success or `error` on failure), see the [API protocol](../API/PROTOCOL.MD).
The [command index](../API/README.MD) covers
[profile creation](../API/COMMANDS/PROFILES.MD),
[login sessions](../API/COMMANDS/SESSIONS.MD), and
[finance and token commands](../API/COMMANDS/FINANCE.MD).
API authentication is separate from signing in to a signature chain.
