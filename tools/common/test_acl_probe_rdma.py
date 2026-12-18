#!/usr/bin/env python3
"""Real RDMA + TCP tests on one server port. Requires usable RoCE hardware.
Usage: python3 test_acl_probe_rdma.py ADMIN_CLI [LOG_DIR] [RUNTIME_LIB_DIR] [IB_DEVICE]
"""
import contextlib
import os
import pathlib
import re
import socket
import subprocess
import sys
import time

binary = str(pathlib.Path(sys.argv[1]).resolve())
root = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else '/tmp/3fs-acl-rdma-matrix').resolve()
root.mkdir(parents=True, exist_ok=True)
if len(sys.argv) > 3:
    os.environ['LD_LIBRARY_PATH'] = sys.argv[3] + ':' + os.environ.get('LD_LIBRARY_PATH', '')
command = [binary, 'acl-probe']
device_args = ['--ib-device', sys.argv[4]] if len(sys.argv) > 4 else []


def wait_for(path, text, process, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if text in path.read_text(errors='backslashreplace'):
            return
        if process.poll() is not None:
            raise AssertionError(path.read_text(errors='backslashreplace'))
        time.sleep(.05)
    raise AssertionError('Timeout: ' + path.read_text(errors='backslashreplace'))


def replace(path, content):
    temp = path.with_suffix('.new')
    temp.write_text(content)
    temp.replace(path)


@contextlib.contextmanager
def server(label, content, mode=None):
    acl = root / (label + '.toml')
    acl.write_text(content)
    with socket.socket() as s:
        s.bind(('0.0.0.0', 0))
        port = s.getsockname()[1]
    log = root / (label + '-server.log')
    args = command + ['server', str(acl), str(port)]
    if mode is not None:
        args += ['RDMA', mode]
    with log.open('w') as out:
        process = subprocess.Popen(args + device_args, stdout=out, stderr=subprocess.STDOUT)
        try:
            wait_for(log, 'LISTEN TCP://', process)
            match = re.search(r'LISTEN RDMA://([0-9.]+):(\d+)', log.read_text(errors='backslashreplace'))
            assert match, log.read_text(errors='backslashreplace')
            host = match.group(1) + ':' + match.group(2)
            assert 'LISTEN TCP://' + host in log.read_text(errors='backslashreplace')
            yield host, acl, log
        finally:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def client(host, transport, expected, label):
    result = subprocess.run(command + ['client', transport + '://' + host, '1', expected] + device_args,
                            capture_output=True, timeout=25)
    raw = result.stdout + result.stderr
    (root / (label + '-client.log')).write_bytes(raw)
    text = raw.decode('utf-8', errors='backslashreplace')
    assert result.returncode == 0, text
    assert 'transport=' + transport in text, text
    assert f'requested_transport={transport} actual_transport={transport} check=OK' in text
    return text


with server('discovery', 'ro = ["0.0.0.0/0"]\n') as (host, _, _):
    text = client(host, 'RDMA', 'ro', 'discovery-rdma')
    match = re.search(r'peer_tcp=([0-9.]+) peer_gid=([0-9.]+) transport=RDMA', text)
    assert match, 'RDMA works, but no IPv4 GID; dual-IP RoCE matrix cannot run:\n' + text
    tcp, gid = match.groups()
    assert tcp != gid, 'Need distinct TCP/GID IPs to test policy differences'
    client(host, 'TCP', 'ro', 'discovery-tcp')
    print(f'PASS default server: same-port TCP/RDMA; peer_tcp={tcp} peer_gid={gid}', flush=True)

mixed = f'admin = []\nrw = ["{gid}/32"]\nro = ["{tcp}/32"]\n'
gid_only = f'rw = ["{gid}/32"]\n'
for mode, expected, only_expected in [('TCP', 'ro', 'denied'), ('GID', 'rw', 'rw'),
                                      ('ANY', 'rw', 'rw'), ('ALL', 'ro', 'denied')]:
    with server(mode, mixed, mode) as (host, acl, log):
        client(host, 'RDMA', expected, mode + '-rdma')
        client(host, 'TCP', 'ro', mode + '-tcp')
        print(f'PASS {mode}: RDMA={expected}, TCP=ro (TCP rule=ro, GID rule=rw)', flush=True)
        replace(acl, gid_only)
        time.sleep(1.3)
        client(host, 'RDMA', only_expected, mode + '-gid-only-rdma')
        client(host, 'TCP', 'denied', mode + '-gid-only-tcp')
        print(f'PASS {mode} GID-only rule: RDMA={only_expected}, TCP=denied', flush=True)
        assert 'transport=RDMA' in log.read_text(errors='backslashreplace') and 'transport=TCP' in log.read_text(errors='backslashreplace')

with server('admin', f'admin = ["{gid}/32"]\nro = ["{tcp}/32"]\n', 'ANY') as (host, _, _):
    client(host, 'RDMA', 'admin', 'admin-rdma')
    client(host, 'TCP', 'ro', 'admin-tcp')
    print('PASS RDMA admin via GID; TCP remains ro', flush=True)

with server('reload', mixed, 'ANY') as (host, acl, _):
    path = root / 'reload-client.log'
    with path.open('w') as out:
        process = subprocess.Popen(command + ['client', 'RDMA://' + host, '6'] + device_args,
                                   stdout=out, stderr=subprocess.STDOUT)
        try:
            wait_for(path, 'effective=rw', process)
            replace(acl, f'ro = ["{tcp}/32", "{gid}/32"]\n')
            code = process.wait(timeout=25)
            text = path.read_text(errors='backslashreplace')
            assert 'effective=ro' in text and 'actual_transport=RDMA' in text, text
            assert '\nFAIL\n' not in text, text
            assert code == 0 or (code == 1 and 'INCONCLUSIVE' in text), text
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    print('PASS RDMA running-client hot reload rw -> ro', flush=True)
print('Logs: ' + str(root), flush=True)
