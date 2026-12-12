# Build Nexus on macOS

Install the Xcode command line tools with `xcode-select --install` and install
[Homebrew](https://brew.sh/). Build the `NODE5` CLI from a native Terminal
session using the same dependency choices as the
[release workflow](../../.github/workflows/release-windows-node.yml):

```bash
brew install openssl@3 berkeley-db@5
git clone --branch NODE5 https://github.com/NamecoinGithub/LLL-TAO.git
cd LLL-TAO

db="$(brew --prefix berkeley-db@5)"
ssl="$(brew --prefix openssl@3)"
db_lib="$(find "$db/lib" -name 'libdb_cxx*.dylib' | sort | head -n 1)"
test -n "$db_lib" || { echo "Berkeley DB C++ library not found" >&2; exit 1; }

args=()
if [ "$(uname -m)" = arm64 ]; then
    args+=(ARM64=1 ARM64_FLAGS=-march=armv8-a)
fi

make -f makefile.cli -j2 "${args[@]}" nexus \
    BDB_INCLUDE_PATH="$db/include" BDB_LIB_PATH="$db/lib" BDB_LIBRARY="$db_lib" \
    OPENSSL_INCLUDE_PATH="$ssl/include" OPENSSL_LIB_PATH="$ssl/lib" \
    MACOS_MIN_VERSION=12.0
```

Run the resulting `./nexus` from the checkout. On macOS, the default config is
`~/Library/Application Support/Nexus/nexus.conf`. See the
[configuration reference](../reference/nexus.conf.md) before enabling API,
RPC or mining services. Mining Noise is not available on macOS.
