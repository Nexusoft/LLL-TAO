# Nexus node containers

`NODE5` does not ship a supported Nexus node container image or a root
Dockerfile. The [development container](../../.devcontainer/devcontainer.json)
is for building and testing; it is not a production deployment.

The [historical LISP Dockerfile](../../lisp/Dockerfile) is for a separate
LISP environment. It expects artifacts not provided by this checkout and is
not a way to build or deploy the current Nexus node.

For a node installation, use the [platform build guides](../README.md#build)
or download a matching [release](https://github.com/NamecoinGithub/LLL-TAO/releases).
