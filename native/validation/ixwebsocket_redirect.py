import socket
import ssl
import subprocess
import sys
import tempfile
from pathlib import Path


def loopback_listener():
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen()
    listener.settimeout(4)
    return listener


def port(listener):
    return listener.getsockname()[1]


def reject_redirect(status, destination, tls=None):
    with loopback_listener() as origin, loopback_listener() as other:
        scheme = "wss" if tls else "ws"
        location = {
            "same origin": f"{scheme}://127.0.0.1:{port(origin)}/redirected",
            "other port": f"ws://127.0.0.1:{port(other)}/redirected",
            "relative": "/redirected",
            "absent": None,
        }[destination]
        with subprocess.Popen(
            ["./arb-ix-redirect-test", scheme, str(port(origin)), str(status)], stderr=subprocess.PIPE
        ) as process:
            try:
                incoming, _ = origin.accept()
                with incoming:
                    incoming.settimeout(4)
                    peer = tls.wrap_socket(incoming, server_side=True) if tls else incoming
                    with peer:
                        request = bytearray()
                        while not request.endswith(b"\r\n\r\n"):
                            chunk = peer.recv(4096)
                            if not chunk or len(request) + len(chunk) > 8192:
                                raise AssertionError("Expected an initial WebSocket handshake")
                            request.extend(chunk)
                        if not request.startswith(b"GET /initial HTTP/1.1\r\n") or (
                            b"\r\nupgrade: websocket\r\n" not in request.lower()
                        ):
                            raise AssertionError("Unexpected initial WebSocket handshake")
                        redirect = f"HTTP/1.1 {status} Redirect\r\nContent-Length: 0\r\n"
                        if location is not None:
                            redirect += f"Location: {location}\r\n"
                        peer.sendall((redirect + "\r\n").encode("ascii"))
                        _, stderr = process.communicate(timeout=8)
            finally:
                if process.poll() is None:
                    process.kill()

        # The client has finished. A second TCP connection would already be queued,
        # even if the client abandoned the follow-up handshake before we accepted it.
        for listener in (origin, other):
            listener.setblocking(False)
            try:
                unexpected, _ = listener.accept()
            except BlockingIOError:
                continue
            with unexpected:
                raise AssertionError(f"HTTP {status} ({scheme}, {destination}) opened a second TCP connection")
        if process.returncode:
            raise AssertionError(f"HTTP {status} ({scheme}, {destination}): {stderr.decode().strip()}")


def main():
    with tempfile.TemporaryDirectory(prefix="arb-ix-redirect-") as temp:
        cert = Path(temp) / "loopback.pem"
        key = Path(temp) / "loopback.key"
        subprocess.run(
            [
                "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256",
                "-days", "1", "-subj", "/CN=127.0.0.1", "-keyout", str(key), "-out", str(cert),
            ],
            check=True,
            timeout=5,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.minimum_version = ssl.TLSVersion.TLSv1_2
        tls.load_cert_chain(cert, key)

    reject_redirect(302, "other port", tls)
    reject_redirect(307, "same origin", tls)
    reject_redirect(301, "other port")
    reject_redirect(303, "relative")
    reject_redirect(308, "absent")


if __name__ == "__main__":
    if sys.argv[1:] != ["--offline"]:
        raise SystemExit("Run ix-redirect-rejection through CTest in a trusted build directory.")
    main()
