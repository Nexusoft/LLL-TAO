# Public Testnet Info

To run a node against the public testnet, you should build nexus from
scratch using this version of the codebase.

Then, you can use the script named

public-testnet-setup.sh

It will output information on where it puts the config files and how to run it.

Alternatively, you can place the file called

examples/nexus.conf.publictestnet

in your ~/.Nexus/ directory.

If you choose to do this be careful not to run any other instances of nexus on this computer.

# Docker

You can run a test environment using Docker.

Change into the directory containing Dockerfile.test - this is currently the root directory of this project (two levels down from this readme).

To build:

```Bash
docker build -t nexus-test-build -f Dockerfile.test .
```

To run:

```Bash
docker run -it  nexus-test-build bash
```

From inside, run this command to start two nexus daemons and the prime solo miner:

```Bash
/bin/bash /home/dev/code/Nexus/qa/smoke/start-local-testnet.sh
```

# Local Nexus smoke testing info.

## Ledger startup with damaged database files

Run `python3 tests/smoke/ledger_startup.py ./nexus` against a production build.
The test uses a disposable data directory and verifies that startup preserves
recovery journals after partial database loss, including truncation of a
sector still referenced by the keychain, and refuses to recreate genesis.

## Legacy LLP TLS protocol floor

On Linux with Python 3.9+ linked against an OpenSSL with TLS 1.0 through 1.3
available, run from the repository root in an isolated network namespace:

```bash
sudo unshare --net -- sh -c 'ip link set lo up && python3 tests/smoke/legacy_tls_floor.py ./nexus'
```

The test uses a disposable data directory and deliberately permits older
versions in the library policy. Core should still reject TLS 1.0/1.1 and
exchange peer and API messages over TLS 1.2/1.3. The separate plaintext
Tritium listener should still work.

The other scripts in this directory are designed help you smoke test nexus locally.

## Prereq: Install the CPU mining code

In order to be able to produce blocks, you need to install the CPU miner code.
This is easy if you're on ubuntu. 
Grab this script and run it

https://github.com/physicsdude/nexusscripts/blob/master/install-cpu-miner-on-ubuntu.sh

Then, when you're ready to mine blocks on your mini-chain, use the script below.

## setup-two-local-test-nodes.sh

This will set up a fresh local test net with 2 nodes that communicate with each other.
Look in ~/nexustest after you run this.

## run-start-nexus-test.sh

This script will set up a test data directory and start nexus in test modes for you.
It can also be used to set up an environment suitable for step through debugging.
Check out the source for more info.

## setup-two-local-test-nodes.sh

This will set up a fresh local test net with 2 nodes that communicate with each other.
Look in ~/nexustest after you run this.

## makefile.unix.test

If you want to step-through debug, it's useful to compile with no optimizations.
Otherwise some variables get 'optimized out'.
This file is identical to makefile.unix with the setting -O0.
It's mostly for reference and if it gets out of date just grab the standard makefile.unix
and change -O2 to -O0

## setup-for-debugger.sh

Simple script to set up a nexus environment for step through debugging.

## Notes

The testnet, regtest, and istimeseed options are all important for successfully running a local testnet.
Either use or copy the configs used in run-start-nexus-test.sh.

If you want to step-through debug, it's useful to compile with no optimizations.
Otherwise some variables get 'optimized out'.
This file is identical to makefile.unix with the setting -O0.
It's mostly for reference and if it gets out of date just grab the standard makefile.unix
and change -O2 to -O0
