#!/usr/bin/env python3
"""Real repeated-connection and parallel-target tests.
Usage: python3 test_acl_probe_connections.py ADMIN_CLI LOG_DIR RUNTIME_LIB_DIR [IB_DEVICE]
An omitted IB_DEVICE exercises the default device-selection policy.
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
root = pathlib.Path(sys.argv[2]).resolve()
root.mkdir(parents=True, exist_ok=True)
os.environ['LD_LIBRARY_PATH'] = sys.argv[3] + ':' + os.environ.get('LD_LIBRARY_PATH', '')
command = [binary, 'acl-probe']
device = ['--ib-device', sys.argv[4]] if len(sys.argv) > 4 else []


@contextlib.contextmanager
def server(index):
    acl = root / f'server-{index}.toml'
    acl.write_text('ro = ["0.0.0.0/0"]\n')
    with socket.socket() as s:
        s.bind(('0.0.0.0', 0))
        port = s.getsockname()[1]
    path = root / f'server-{index}.log'
    with path.open('w') as out:
        p = subprocess.Popen(command + ['server', str(acl), str(port)] + device,
                             stdout=out, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 20
            while 'LISTEN TCP://' not in path.read_text(errors='backslashreplace'):
                if p.poll() is not None or time.monotonic() > deadline:
                    raise AssertionError(path.read_text(errors='backslashreplace'))
                time.sleep(.1)
            endpoint = re.search(r'LISTEN RDMA://([0-9.:]+)', path.read_text()).group(1)
            yield endpoint, path
        finally:
            p.terminate()
            try:
                p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()


def run(label, args, timeout=150):
    with (root / f'{label}.log').open('wb') as log:
        result = subprocess.run(command + args + device, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
    return result.returncode, (root / f'{label}.log').read_text(errors='backslashreplace')


with server(1) as (a, server_a), server(2) as (b, server_b):
    targets = ['RDMA://' + a, 'RDMA://' + b, 'TCP://' + a]
    code, text = run('parallel-new', ['client', ','.join(targets), '1', 'ro', '--connections', '10'])
    print(f'parallel-new exit_code={code}', flush=True)
    # All attempts must be accounted for, even if a hidden device-selection attempt fails.
    for target in targets:
        assert f'SUMMARY server={target} mode=NEW attempted=10' in text, text
        rounds = list(re.finditer(r'ROUND (\d+) server=' + re.escape(target) + r' probe_id=([^\s]+)', text))
        assert len(rounds) == 10, text
        assert {int(m.group(1)) for m in rounds} == set(range(1, 11)), text
        blocks = [text[m.start():text.find('\nROUND ', m.end()) if '\nROUND ' in text[m.end():] else len(text)]
                  for m in rounds]
        connections = [re.search(r'peer_connection=([^\s]+)', block).group(1)
                       for block in blocks if re.search(r'peer_connection=([^\s]+)', block)]
        assert len(connections) == len(set(connections)), ('reused connection', target, connections)
        print(f'PASS {target}: 10 rounds, {len(connections)} distinct observed connections', flush=True)
    # A second target must begin before the first target finishes all 10 rounds.
    for target in targets:
        first = text.index('ROUND 1 server=' + target)
        for other in targets:
            assert first < text.index('ROUND 10 server=' + other), text
    print('PASS targets overlap; round blocks remain identifiable', flush=True)
    assert code == 0, 'Connection or policy failures observed; inspect parallel-new.log:\n' + text[-5000:]
    assert len(re.findall(r'^PASS$', text, flags=re.M)) == 30, text
    for path in [server_a, server_b]:
        assert 'probe_id=' in path.read_text(errors='backslashreplace')

    code, reuse = run('reuse', ['client', 'RDMA://' + a, '3', 'ro'])
    assert code == 0, reuse
    assert len(set(re.findall(r'peer_connection=([^\s]+)', reuse))) == 1, reuse
    print('PASS legacy COUNT keeps the same RDMA connection', flush=True)

    # A bound but non-listening TCP port produces a deterministic connection refusal.
    with socket.socket() as closed:
        closed.bind(('0.0.0.0', 0))
        bad = 'TCP://' + a.split(':')[0] + ':' + str(closed.getsockname()[1])
        code, partial = run('partial-failure', ['client', targets[0] + ',' + bad, '1', 'ro', '--connections', '2'])
    assert code == 2, partial
    assert f'SUMMARY server={targets[0]} mode=NEW attempted=2 passed=2 failed=0 errors=0' in partial, partial
    assert f'SUMMARY server={bad} mode=NEW attempted=2 passed=0 failed=0 errors=2' in partial, partial
    print('PASS a failed target is retried and does not interrupt the healthy target', flush=True)
print('Logs: ' + str(root), flush=True)
