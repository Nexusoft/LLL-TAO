#!/usr/bin/env python3
"""Loopback-only Tritium TLS pilot smoke test using real Core processes."""

import contextlib
import http.client
import json
import pathlib
import socket
import ssl
import subprocess
import sys
import tempfile
import time


HOST = "127.0.0.1"
# config::Initialize currently forces the testnet number to 3.
ALPN = "nexus-tritium/1/testnet-3"


def ports(count):
    with contextlib.ExitStack() as stack:
        sockets = [stack.enter_context(socket.socket()) for _ in range(count)]
        for sock in sockets:
            sock.bind((HOST, 0))
        return [sock.getsockname()[1] for sock in sockets]


def wait_for(check, description, timeout=60):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.25)
    raise AssertionError(description)


def peers(port):
    connection = http.client.HTTPConnection(HOST, port, timeout=2)
    try:
        connection.request("GET", "/system/list/peers")
        response = connection.getresponse()
        if response.status != 200:
            return None
        return json.load(response)["result"]
    except (OSError, http.client.HTTPException):
        return None
    finally:
        connection.close()


def has_peer(port, tls, outgoing):
    return any(peer["tls"] == tls and peer["outgoing"] == outgoing
               and peer["version"] > 0 for peer in peers(port) or [])


@contextlib.contextmanager
def node(binary, root, name, api, *arguments):
    data = root / name
    data.mkdir(exist_ok=True)
    log = data / "console.log"
    with log.open("wb") as output:
        process = subprocess.Popen(
            [binary, f"-datadir={data}", "-testnet=1", "-regtest=1", "-nodns=1",
             "-seedconnect=0", "-manager=0", "-mining=0", "-lookup=0", "-apiauth=0",
             "-apiddos=0", "-apithreads=1", "-threads=1", "-verbose=3", f"-apiport={api}",
             *arguments],
            stdout=output, stderr=subprocess.STDOUT,
        )
        try:
            def ready():
                if process.poll() is not None:
                    raise AssertionError(f"{name} exited with {process.returncode}")
                return peers(api) is not None

            wait_for(ready, f"{name} API never became ready")
            yield log
        except Exception:
            print(f"\n--- {name} ---\n{log.read_text(errors='replace')[-6000:]}", file=sys.stderr)
            raise
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def rejected_without_certificate(tls_port, server_identity):
    client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    client.check_hostname = False
    client.load_verify_locations(cafile=str(server_identity))
    client.minimum_version = ssl.TLSVersion.TLSv1_2
    client.maximum_version = ssl.TLSVersion.TLSv1_2
    client.set_alpn_protocols([ALPN])
    with socket.create_connection((HOST, tls_port), timeout=5) as sock:
        try:
            with client.wrap_socket(sock, server_hostname=HOST):
                raise AssertionError("Tritium TLS accepted a client without a certificate")
        except ssl.SSLCertVerificationError:
            raise
        except ssl.SSLError:
            pass


def rejected_before_handshake(tls_port, source, log, reason):
    with socket.socket() as sock:
        sock.settimeout(3)
        sock.bind((source, 0))
        sock.connect((HOST, tls_port))
        try:
            data = sock.recv(1)
        except ConnectionResetError:
            data = b""
        except socket.timeout as error:
            raise AssertionError(f"{reason} client blocked the TLS listener") from error
        assert data == b"", f"{reason} client was not closed"
    wait_for(lambda: reason in log.read_text(errors="replace"), f"missing {reason} rejection")


def handshake_from(tls_port, source, server_identity, client_identity):
    client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    client.check_hostname = False
    client.load_verify_locations(cafile=str(server_identity))
    client.load_cert_chain(certfile=str(client_identity))
    client.minimum_version = ssl.TLSVersion.TLSv1_2
    client.set_alpn_protocols([ALPN])
    with socket.socket() as sock:
        sock.settimeout(5)
        sock.bind((source, 0))
        sock.connect((HOST, tls_port))
        with client.wrap_socket(sock, server_hostname=HOST):
            pass


def non_loopback_source():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        try:
            sock.connect(("192.0.2.1", 9))
        except OSError:
            return None
        source = sock.getsockname()[0]
    if source.startswith("127."):
        return None
    with socket.socket() as listener, socket.socket() as client:
        try:
            listener.bind((HOST, 0))
            listener.listen()
            client.settimeout(1)
            client.bind((source, 0))
            client.connect(listener.getsockname())
            with listener.accept()[0]:
                return source
        except OSError:
            return None


def run(binary, root):
    api_a, api_b, api_c, legacy_port, tls_port = ports(5)
    listen = ("-p2ptls=1", "-p2ptlslocal=1", f"-port={legacy_port}", f"-p2ptlsport={tls_port}")
    dial = ("-p2ptls=1", "-listen=0", f"-connect={HOST}:{tls_port}")
    source = non_loopback_source()
    source_allowlist = (f"-llpallowip={source}:{tls_port}",) if source else ()
    if not source:
        print("Skipping non-loopback source and ban tests: no usable IPv4 route", file=sys.stderr)

    pin = None
    identity = None
    for _ in range(2):
        with node(binary, root, "server", api_a, *listen, "-p2ptlsrequired=1",
                  *source_allowlist):
            with node(binary, root, "dialer", api_b, *dial, "-p2ptlsrequired=1"):
                wait_for(lambda: has_peer(api_b, True, True), "outbound TLS peer did not exchange VERSION")
                wait_for(lambda: has_peer(api_a, True, False), "inbound TLS peer did not exchange VERSION")
                try:
                    with socket.create_connection((HOST, legacy_port), timeout=1):
                        raise AssertionError("strict mode opened the plaintext listener")
                except ConnectionRefusedError:
                    pass
                server_identity, = (root / "server").rglob("identity.pem")
                client_identity, = (root / "dialer").rglob("identity.pem")
                current_identity = client_identity.read_bytes()
                if identity is not None:
                    assert identity == current_identity, "identity changed after restart"
                identity = current_identity
                rejected_without_certificate(tls_port, server_identity)
                handshake_from(tls_port, HOST, server_identity, client_identity)
                if source:
                    handshake_from(tls_port, source, server_identity, client_identity)
        current_pin, = (root / "dialer").rglob("*.pin")
        observed = current_pin.read_bytes()
        if pin is not None:
            assert observed == pin, "pin changed after restart"
        pin = observed

    with node(binary, root, "server", api_a, *listen, "-p2ptlsrequired=1"):
        with node(binary, root, "dialer", api_b, "-p2ptls=1", "-listen=0",
                  f"-connect=localhost:{tls_port}", "-p2ptlsrequired=1"):
            wait_for(lambda: has_peer(api_b, True, True), "hostname TLS peer did not exchange VERSION")
            pins = list((root / "dialer").rglob("*.pin"))
            assert len(pins) == 2, "hostname did not get a separate pin from the numeric address"
            assert all(path.read_bytes() == pin for path in pins), "same peer key produced different pins"

    if source:
        with node(binary, root, "allowlist", api_a, *listen, "-p2ptlsrequired=1",
                  f"-llpallowip=192.0.2.1:{tls_port}") as log:
            rejected_before_handshake(tls_port, source, log, "Denied by allowip whitelist")
            allowed_identity, = (root / "allowlist").rglob("identity.pem")
            handshake_from(tls_port, HOST, allowed_identity, client_identity)

        with node(binary, root, "banned", api_a, *listen, "-p2ptlsrequired=1",
                  f"-llpallowip={source}:{tls_port}", f"-banned={source}", "-cscore=10000") as log:
            rejected_before_handshake(tls_port, source, log, "refused... Banned")
            banned_identity, = (root / "banned").rglob("identity.pem")
            handshake_from(tls_port, HOST, banned_identity, client_identity)

    with node(binary, root, "replacement", api_a, *listen):
        with node(binary, root, "dialer", api_b, *dial) as log:
            wait_for(lambda: "does not match the stored pin" in log.read_text(errors="replace"),
                     "replacement key was not rejected by the pin gate")
            assert peers(api_b) == [], "peer published despite a pin mismatch"

    with socket.socket() as legacy_endpoint:
        legacy_endpoint.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        legacy_endpoint.bind((HOST, legacy_port))
        legacy_endpoint.listen()
        legacy_endpoint.settimeout(1)
        with node(binary, root, "unknown", api_c, "-p2ptls=1", "-listen=0",
                  f"-p2ptlspeerport={tls_port}", f"-port={legacy_port}", f"-connect={HOST}") as log:
            wait_for(lambda: f"Connection failed {HOST}:{tls_port}" in log.read_text(errors="replace"),
                     "the pilot did not attempt the unavailable TLS port")
            try:
                connection, _ = legacy_endpoint.accept()
            except TimeoutError:
                pass
            else:
                connection.close()
                raise AssertionError("compatibility mode fell back to the plaintext port")

    with node(binary, root, "server", api_a, *listen):
        with node(binary, root, "dialer", api_b, *dial):
            with node(binary, root, "legacy", api_c, "-listen=0", f"-port={legacy_port}", f"-connect={HOST}"):
                wait_for(lambda: has_peer(api_a, True, False), "compatibility mode lost its TLS peer")
                wait_for(lambda: has_peer(api_a, False, False),
                         "compatibility mode did not admit a separate plaintext peer from the same IP")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(f"Usage: {sys.argv[0]} /path/to/nexus")
    with tempfile.TemporaryDirectory(prefix="nexus-p2p-tls-") as directory:
        run(str(pathlib.Path(sys.argv[1]).resolve()), pathlib.Path(directory))
    print("P2P TLS pilot smoke passed")
