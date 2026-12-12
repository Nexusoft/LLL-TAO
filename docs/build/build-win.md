# Build Nexus on Windows

For a prebuilt CLI, download the Windows ZIP from
[node releases](https://github.com/NamecoinGithub/LLL-TAO/releases) and verify
its SHA-256 against the digest shown for the release asset.
See the [portable package instructions](../release/windows-node/README.md)
before running it.

## Native MSYS2 build

Install [MSYS2](https://www.msys2.org/), update it as directed, and open the
**MINGW64** shell. The commands below use the dependencies and paths from
the [release workflow](../../.github/workflows/release-windows-node.yml).

```sh
pacman -S --needed base-devel git make mingw-w64-x86_64-toolchain \
    mingw-w64-x86_64-openssl mingw-w64-x86_64-db \
    mingw-w64-x86_64-miniupnpc mingw-w64-x86_64-zlib

git clone --branch NODE5 https://github.com/NamecoinGithub/LLL-TAO.git
cd LLL-TAO
make -f makefile.cli -j2 \
    OPENSSL_LIB_PATH=/mingw64/lib OPENSSL_INCLUDE_PATH=/mingw64/include \
    BDB_LIB_PATH=/mingw64/lib BDB_INCLUDE_PATH=/mingw64/include \
    MINIUPNPC_LIB_PATH=/mingw64/lib MINIUPNPC_INCLUDE_PATH=/mingw64/include
```

The executable is `release/nexus.exe`. Run it from MINGW64, or use the
portable package for a Windows shell outside MSYS2. The package includes
required MinGW runtime DLLs for a dynamic build. Review the
[Windows mining sample](../../config/nexus.conf.windows-localhost-mining)
before adding it to `%APPDATA%\Nexus\nexus.conf`. Mining Noise is not
available on Windows builds.

## Experimental Linux-hosted Windows cross-build

The [cross-build script](../../scripts/build-windows-node-cross.sh) wraps
`makefile.cli` for MinGW-w64 or MXE; it does not build third-party
dependencies. Example with a prepared MXE prefix:

```sh
DEPS_PREFIX=/opt/mxe/usr/x86_64-w64-mingw32.static \
TARGET_TRIPLET=x86_64-w64-mingw32.static \
PACKAGE=1 \
scripts/build-windows-node-cross.sh -j"$(nproc)"
```

Prefer the Windows-hosted release workflow for release builds. With a
dynamic triplet, the packaging shell must be able to resolve the
Windows-target DLLs when inspecting `release/nexus.exe` with `ldd`.
