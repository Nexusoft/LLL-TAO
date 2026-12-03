#!/usr/bin/env python3
"""Verify the shared LLP TLS floor and traffic after the handshake in a Linux netns."""

import http.client
import os
from pathlib import Path
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import warnings


HOST = "127.0.0.1"
P2P_PLAIN, API_PLAIN, API_TLS = 19888, 18080, 18443
FIXED_PORTS = {P2P_PLAIN, API_PLAIN, API_TLS}
VERSION = 0x15


def listening_ports():
    return {
        int(fields[1].split(":")[1], 16)
        for line in Path("/proc/net/tcp").read_text().splitlines()[1:]
        if (fields := line.split())[3] == "0A"
    }


def context(version, minimum=None):
    client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    if version < ssl.TLSVersion.TLSv1_2:
        client.set_ciphers("DEFAULT:@SECLEVEL=0")
    with warnings.catch_warnings():
        warnings.simplefilter("ignore", DeprecationWarning)
        client.minimum_version = version if minimum is None else minimum
        client.maximum_version = version
    client.check_hostname = False
    client.verify_mode = ssl.CERT_NONE
    return client


def exchange_version(sock, session):
    # Tritium 3.0 VERSION payload: protocol, session ID, and compact-size string.
    payload = struct.pack("<IQ", 3000000, session) + b"\x05smoke"
    sock.sendall(struct.pack("<HHI", VERSION, 0, len(payload)) + payload)
    with sock.makefile("rb") as stream:
        header, _, length = struct.unpack("<HHI", stream.read(8))
        assert header == VERSION and 13 <= length <= 1024, (header, length)
        assert len(stream.read(length)) == length, "Truncated peer VERSION"


def verify(p2p_tls):
    with socket.create_connection((HOST, P2P_PLAIN), timeout=5) as plain:
        exchange_version(plain, 1)

    allowed = ((ssl.TLSVersion.TLSv1_2, "TLSv1.2"), (ssl.TLSVersion.TLSv1_3, "TLSv1.3"))
    for session, (version, expected) in enumerate(allowed, 2):
        client = context(version, minimum=ssl.TLSVersion.TLSv1_2)
        with socket.create_connection((HOST, p2p_tls), timeout=5) as raw:
            with client.wrap_socket(raw, server_hostname="localhost") as peer:
                assert peer.version() == expected
                exchange_version(peer, session)
                print(f"Tritium: {peer.version()} {peer.cipher()[0]}, VERSION exchange OK")

        connection = http.client.HTTPSConnection(HOST, API_TLS, context=client, timeout=5)
        try:
            connection.connect()
            assert connection.sock.version() == expected
            connection.request("GET", "/system/get/info")
            with connection.getresponse() as response:
                assert response.status == 200, response.status
                assert response.read(), "Empty API response"
        finally:
            connection.close()

    for version in (ssl.TLSVersion.TLSv1, ssl.TLSVersion.TLSv1_1):
        client = context(version)
        for port in (p2p_tls, API_TLS):
            with socket.create_connection((HOST, port), timeout=5) as raw:
                try:
                    with client.wrap_socket(raw, server_hostname="localhost"):
                        raise AssertionError(f"{port} unexpectedly accepted {version.name}")
                except ssl.SSLError as error:
                    assert error.reason == "TLSV1_ALERT_PROTOCOL_VERSION", error
        print(f"Tritium and API rejected {version.name} with a protocol-version alert")


def main(binary):
    if (
        Path("/proc/self/ns/net").readlink() == Path("/proc/1/ns/net").readlink()
        or listening_ports()
    ):
        raise SystemExit("Run in a fresh Linux network namespace; see tests/smoke/README.md")

    with tempfile.TemporaryDirectory(prefix="nexus-legacy-tls-") as directory:
        data = Path(directory)
        # A permissive library policy ensures rejection comes from Core, not
        # a distribution minimum or a lack of legacy ciphers.
        openssl_conf = data / "openssl.cnf"
        openssl_conf.write_text(
            "openssl_conf = init\n[init]\nssl_conf = ssl\n[ssl]\nsystem_default = policy\n"
            "[policy]\nMinProtocol = TLSv1\nCipherString = DEFAULT:@SECLEVEL=0\n"
        )
        log = data / "console.log"
        with log.open("wb") as output:
            process = subprocess.Popen(
                [binary, f"-datadir={data}", "-testnet=1", "-regtest=1", "-nodns=1",
                 "-seedconnect=0", "-lookup=0", "-manager=0", "-listen=1", "-ssl=1",
                 "-apissl=1", "-apiauth=0", "-apithreads=1", "-threads=1", "-verbose=3",
                 f"-port={P2P_PLAIN}", f"-apiport={API_PLAIN}", f"-apisslport={API_TLS}"],
                env={**os.environ, "OPENSSL_CONF": str(openssl_conf)},
                stdout=output, stderr=subprocess.STDOUT,
            )
            try:
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline and process.poll() is None:
                    ports = listening_ports()
                    if FIXED_PORTS <= ports and "Started up in" in log.read_text():
                        p2p_tls, = ports - FIXED_PORTS
                        verify(p2p_tls)
                        return
                    time.sleep(0.25)
                raise AssertionError(f"Core did not become ready (exit={process.poll()})")
            except Exception:
                print(log.read_text(errors="replace")[-6000:], file=sys.stderr)
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=15)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <path-to-nexus>")
    main(str(Path(sys.argv[1]).resolve(strict=True)))
