#!/usr/bin/env python3
"""End-to-end TCP tests against the compiled probe, no cluster/RDMA required."""
import pathlib
import socket
import subprocess
import sys
import tempfile
import time

binary = pathlib.Path(sys.argv[1]).resolve()
command = [str(binary), "acl-probe"]
help_result = subprocess.run(command + ["--help"], capture_output=True, text=True, timeout=10)
assert help_result.returncode == 0, help_result.stdout + help_result.stderr
assert "admin_cli acl-probe server" in help_result.stdout
assert "admin_cli acl-probe client" in help_result.stdout
print("PASS standalone admin_cli command help")


def wait_for(path, text, process, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if text in path.read_text():
            return
        if process.poll() is not None:
            raise AssertionError(path.read_text())
        time.sleep(0.05)
    raise AssertionError(f"Timed out waiting for {text}: {path.read_text()}")


with tempfile.TemporaryDirectory(prefix="acl-probe-test-") as tmp:
    root = pathlib.Path(tmp)
    acl = root / "acl.toml"
    log = root / "server.log"
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    address = f"TCP://127.0.0.1:{port}"

    def update(content):
        staging = root / "acl.new"
        staging.write_text(content)
        staging.replace(acl)

    update('rw = [false]\n')
    with log.open("w") as out:
        server = subprocess.Popen(command + ["server", str(acl), str(port), "LOCAL"],
                                  stdout=out, stderr=subprocess.STDOUT)
        try:
            wait_for(log, "LISTEN", server)
            initial = subprocess.run(command + ["client", address, "1", "denied"],
                                     capture_output=True, text=True, timeout=20)
            assert initial.returncode == 0, initial.stdout + initial.stderr
            assert "no valid snapshot (fail closed)" in initial.stdout
            print("PASS invalid initial configuration fails closed")
            cases = [
                ("ro", 'ro = ["127.0.0.1"]', "ro[1]=127.0.0.1/32"),
                ("rw", 'rw = ["192.0.2.0/24", "127.0.0.0/8"]\nro = ["127.0.0.1"]', "rw[2]=127.0.0.0/8"),
                ("admin", 'admin = ["127.0.0.1"]\nrw = ["127.0.0.0/8"]', "admin[1]=127.0.0.1/32"),
                ("denied", 'admin = []\nrw = []\nro = []', "default deny"),
            ]
            for level, content, rule in cases:
                update(content)
                time.sleep(1.3)
                result = subprocess.run(command + ["client", address, "1", level],
                                        capture_output=True, text=True, timeout=20)
                assert result.returncode == 0, result.stdout + result.stderr
                assert rule in result.stdout, result.stdout
                assert "peer_tcp=127.0.0.1" in result.stdout
                print(f"PASS {level} / {rule}")
            # Invalid update retains the last good denied snapshot.
            update('rw = [false]')
            time.sleep(1.3)
            result = subprocess.run(command + ["client", address, "1", "denied"],
                                    capture_output=True, text=True, timeout=20)
            assert result.returncode == 0, result.stdout + result.stderr
            print("PASS invalid update retains previous snapshot")
            wrong = subprocess.run(command + ["client", address, "1", "admin"],
                                   capture_output=True, text=True, timeout=20)
            assert wrong.returncode == 1, wrong.stdout + wrong.stderr
            assert "requested_level=admin actual_level=denied check=MISMATCH" in wrong.stdout
            print("PASS expectation mismatch is explained and returns 1")
            # One client remains running across a real ACL reload.
            client_log = root / "client.log"
            with client_log.open("w") as client_out:
                client = subprocess.Popen(command + ["client", address, "5"],
                                          stdout=client_out, stderr=subprocess.STDOUT)
                try:
                    wait_for(client_log, "effective=denied", client)
                    update('ro = ["127.0.0.1"]')
                    rc = client.wait(timeout=20)
                    text = client_log.read_text()
                    assert "effective=ro" in text, text
                    assert "\nFAIL\n" not in text, text
                    assert rc == 0 or (rc == 1 and "INCONCLUSIVE" in text), text
                finally:
                    if client.poll() is None:
                        client.kill()
                        client.wait()
            assert "client_reported:" in log.read_text()
            print("PASS hot reload on running client and server result logging")
        finally:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
