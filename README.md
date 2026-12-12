# Nexus

Nexus is a high performance Application Framework that provides a Peer to Peer electronic cash system with support for real-time smart contracts powered with a 64-bit register virtual machine. Nexus technology is developed to improve the overall security, scalability, and usability of Internet driven Applications.

## Branching

`NODE5` is this fork's default branch. The documentation describes that branch unless a guide says otherwise. For reproducible builds, use the source tag corresponding to the [release](https://github.com/NamecoinGithub/LLL-TAO/releases) you intend to run.

## Building

Use the build guides under [`docs/build/`](docs/build/):

- [Linux](docs/build/build-linux.md)
- [Raspberry Pi](docs/build/build-linux-rpi.md)
- [Windows](docs/build/build-win.md)
- [macOS](docs/build/build-osx.md)
- [iOS / Android (legacy build targets)](docs/build/build-mobile.md)
- [RISC-V](docs/build/riscv-build-guide.md)
- [Build Options](docs/build/build-params-reference.md)

For deterministic local/Codespaces/Copilot dependency bootstrap on Ubuntu, run:

```sh
sudo bash contrib/devtools/install-build-deps.sh
```

## Mining

Run a synchronized full node with an unlocked mining session. In the node's
[`nexus.conf`](docs/reference/nexus.conf.md), enable the mining listeners:

```conf
mining=1

# --- Network ---
listen=1
maxconnections=99
llpallowip=127.0.0.1:9323  # Local stateless lane
llpallowip=127.0.0.1:8323  # Local legacy lane

# Historical VPN configuration, retained for reference:
#llpallowip=0.0.0.0:9323
#llpallowip=0.0.0.0:8323

# --- Post-Quantum Authentication ---
falcon=1
```

By default, the stateless lane listens on `9323` (16-bit framing) and the
legacy lane on `8323` (8-bit framing), on both mainnet and testnet. Set
`legacyminingport=0` if you do not need the legacy lane. Loopback miners
need no `llpallowip` entry. Choose the matching lane in the
[NexusMiner configuration](https://github.com/NamecoinGithub/NexusMiner/tree/MINER/configs).

The historical `0.0.0.0` VPN entries are shown as comments, not as a tested
allow-all configuration: this branch's filter compares the connecting IPv4
address, and `0.0.0.0` does not match arbitrary VPN peers. Use the actual
VPN source address and destination port, as explained in the
[VPN access reference](docs/reference/nexus.conf.md#llpallowip). VPN behavior
still needs end-to-end testing. `falcon=1` is retained for transition
reference; no reader for that flag was found in the current node source, so
do not treat it as proof that authentication is enabled or working.

Use the [localhost sample](config/nexus.conf.localhost-mining) or the
[Windows sample](config/nexus.conf.windows-localhost-mining) for a fuller
example. For unattended mining, the configuration reference explains
`autologin`. Protect files containing credentials.

For remote miners, use a trusted VPN or authenticated encrypted tunnel with
port-scoped access rules. Falcon mining authentication does not encrypt the
connection. Native mining TLS is lab-only, and Noise is an opt-in Linux pilot;
see [encrypted mining transports](docs/current/mining/encrypted-mining-transports.md).

## Developing

Developing on Nexus has been designed to be powerful, yet simple to use. Tritium++ packages features from SQL Queries, filters, sorting, statistical operators, functions, variables, and much more. The API uses a RESTFul HTTP-JSON protocol, so that you can access the power of Smart Contracts on Nexus from very basic web experience to advanced capabilities. The API is always expanding, so if you find any bugs or wish to suggest improvements, please use the Issues tracker and submit your feedback.

### New Contributor Orientation

If you are new to this repository, start with the codebase shape rather than the project story:

- `src/LLP/` - networking, mining, session management, sync edge handling
- `src/TAO/` - ledger, consensus, contracts, registers, and API logic
- `src/LLD/` - storage and database access
- `src/Legacy/` - backward-compatible legacy wallet and RPC surface
- `tests/{unit,smoke,live,bench}` - validation layers for different development stages
- `makefile.cli` - the active build entrypoint used in this branch

For local onboarding, use the deterministic bootstrap path already wired into the repo:

```sh
sudo bash contrib/devtools/install-build-deps.sh
make -f makefile.cli -j"$(nproc)"
make -f makefile.cli UNIT_TESTS=1 -j"$(nproc)"
```

The highest-value reading path for a new coder is:

1. `README.md`
2. `docs/onboarding/ai-assisted-onboarding.md`
3. `src/LLP/` mining/session code
4. `src/TAO/Ledger/` consensus/sync code

## License

Nexus is released under the terms of the MIT license. See [LICENSE](LICENSE) for more
information or see https://opensource.org/licenses/MIT.

## Documentation & Diagrams

Architecture diagrams, protocol visualizations, and onboarding guides:

- [Diagram Templates & Architecture Diagrams](docs/diagrams/README.md) - 15+ Mermaid and ASCII diagrams
- [Linux Epoll Mining Architecture](docs/current/mining/linux-epoll-mining-architecture.md) - Why Linux-only epoll for mining I/O
- [Recent Mining Changes (PRs #502–#545)](docs/current/mining/recent-changes-summary.md) - Change log for future developers
- [Canonical Session Handling](docs/current/mining/canonical-session-handling.md) - Live vs inactive registry flow, lane handoff, and reactivation diagrams
- [Known Risks & Limitations](docs/current/mining/known-risks-and-limitations.md) - Current risks and escalation triggers
- [AI-Assisted Developer Onboarding](docs/onboarding/ai-assisted-onboarding.md) - Learning pathways with AI guidance
- [New Coder Repo Guide](docs/onboarding/new-coder-repo-guide.md) - Repo shape, architectural risks, workflow guidance, and AEP/dynAEP assessment
- [AI-Human Advancement Thesis](docs/philosophy/ai-human-advancement.md) - Collaboration philosophy
- [Philosophy explorations index](docs/README.md#philosophy) - Includes companion Eden lenses on controlled environments, agency, and discernment
- [Mining Debug Cheat Sheet](docs/onboarding/cheat-sheets/mining-debug.md)
- [Consensus Debug Cheat Sheet](docs/onboarding/cheat-sheets/consensus-debug.md)
- [Performance Tuning](docs/onboarding/cheat-sheets/performance-tuning.md)

## Contributing

If you would like to contribute as always submit a pull request. All code contributions should follow the comments and style guides. See [COMMENTS](contrib/COMMENTS.md) or [STYLEGUIDE](contrib/STYLEGUIDE.md) for more information.

### Working with GitHub Copilot Coding Agent

See [Coding Agent Best Practices](docs/CODING_AGENT_BEST_PRACTICES.md) for guidelines on creating effective PR descriptions that work within the 3,000 character limit.

Quick reference: [Cheat Sheet](docs/CODING_AGENT_CHEAT_SHEET.md)
