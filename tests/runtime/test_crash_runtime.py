#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Runtime crash reporting: opt-in, fatal/signal capture, guest snapshot and collector upload."""
import argparse
import json
import os
import runpy
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path


def make_programs(make_elf):
    return {
        # jr ra; nop
        'exit': make_elf(struct.pack('<2I', 0x03E00008, 0)),
        # b .; nop (infinite guest loop)
        'loop': make_elf(struct.pack('<2I', 0x1000FFFF, 0)),
        # lui t9,0xdead; ori t9,t9,0xbeef; jalr t9; nop -> Fatal invalid guest PC
        'jump': make_elf(struct.pack('<4I', 0x3C19DEAD, 0x3739BEEF, 0x0320F809, 0)),
    }


def base_env(work):
    env = dict(os.environ, HOME=str(work / 'home'), DEBUGINFOD_URLS='',
               XDG_DATA_HOME=str(work / 'data'), XDG_CONFIG_HOME=str(work / 'config'),
               XDG_CACHE_HOME=str(work / 'cache'), XDG_STATE_HOME=str(work / 'state'),
               SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', SDL_VIDEO_DRIVER='dummy',
               SDL_AUDIO_DRIVER='dummy', PSPC_CRASH_URL='https://127.0.0.1:1')
    for name in ('home', 'data', 'config', 'cache', 'state'):
        (work / name).mkdir(parents=True, exist_ok=True)
    return env


def run_pspc(pspc, elf, work, env, extra=(), timeout=15):
    command = [str(pspc), '--config', 'none', '--headless', '--no-plugins', '--timeout', '5'] + list(extra) + [str(elf)]
    return subprocess.run(command, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors='replace', timeout=timeout)


def reports_in(work):
    reports = work / 'state' / 'pspc' / 'crashes' / 'reports'
    return sorted(p for p in reports.glob('*/report.json') if p.is_file())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--pspc', type=Path, required=True)
    args = parser.parse_args()
    pspc = args.pspc.resolve()
    repo = Path(__file__).resolve().parents[2]
    make_elf = runpy.run_path(str(repo / 'tests' / 'aot' / 'test_pipeline.py'))['make_elf']
    programs = make_programs(make_elf)

    with tempfile.TemporaryDirectory(prefix='pspc-crash-runtime-') as folder:
        base = Path(folder)
        # 1. Off by default: a fatal guest bug exits 3 and leaves no crash files.
        work = base / 'disabled'
        work.mkdir()
        env = base_env(work)
        elf = work / 'jump.elf'
        elf.write_bytes(programs['jump'])
        result = run_pspc(pspc, elf, work, env)
        assert result.returncode == 3, (result.returncode, result.stdout[-1000:])
        assert not (work / 'state' / 'pspc' / 'crashes').exists(), 'crash files created while disabled'

        # 2. Fatal reports are finalized immediately, keep exit code 3, and include guest state.
        work = base / 'fatal'
        work.mkdir()
        env = base_env(work)
        elf = work / 'jump.elf'
        elf.write_bytes(programs['jump'])
        result = run_pspc(pspc, elf, work, env, ['--set', 'crash_reports=1', '--set', 'np_token=SECRET12345'])
        assert result.returncode == 3, (result.returncode, result.stdout[-1000:])
        reports = reports_in(work)
        assert len(reports) == 1, reports
        report_text = reports[0].read_text()
        assert 'SECRET12345' not in report_text, 'np_token leaked into report'
        report = json.loads(report_text)
        assert report['schema'] == 1 and report['kind'] == 'fatal' and report['process'] == 'runtime'
        assert 'Guest jumped to invalid address deadbeef' in report['crash']['message']
        assert report['build']['platform'] == 'linux' and report['build']['version']
        assert len(report['stack']) > 0 and any(m['name'] == 'pspc' for m in report['modules'])
        guest = report['guest']['thread']
        assert guest and guest['name'] == 'ELF' and guest['pc'] == '0x8804008', guest
        assert report['runtime']['firmware'] == '6.60'
        assert report['log_tail']['lines'], 'missing recent log tail'
        assert (reports[0].parent / 'stack.txt').read_text().strip()
        incoming = work / 'state' / 'pspc' / 'crashes' / 'incoming'
        assert not any(incoming.glob('*.raw')), 'fatal report left an unfinalized raw record'

        # 2b. Turning reporting off clears a queued report before any upload attempt.
        work = base / 'optout'
        work.mkdir()
        env = base_env(work)
        elf = work / 'jump.elf'
        elf.write_bytes(programs['jump'])
        result = run_pspc(pspc, elf, work, env, ['--set', 'crash_reports=1'])
        assert result.returncode == 3, (result.returncode, result.stdout[-1000:])
        assert len(reports_in(work)) == 1
        exit_elf = work / 'exit.elf'
        exit_elf.write_bytes(programs['exit'])
        result = run_pspc(pspc, exit_elf, work, env, ['--set', 'crash_reports=0'])
        assert result.returncode == 0, (result.returncode, result.stdout[-1000:])
        assert not (work / 'state' / 'pspc' / 'crashes').exists(), 'turning reporting off did not clear the queue'

        # 3. Host signals write a bounded raw record and re-raise; the next start finalizes it.
        work = base / 'signal'
        work.mkdir()
        env = base_env(work)
        loop = work / 'loop.elf'
        loop.write_bytes(programs['loop'])
        exit_elf = work / 'exit.elf'
        exit_elf.write_bytes(programs['exit'])
        command = [str(pspc), '--config', 'none', '--headless', '--no-plugins', '--timeout', '10',
                   '--set', 'crash_reports=1', str(loop)]
        process = subprocess.Popen(command, cwd=work, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   text=True, errors='replace')
        time.sleep(0.8)
        assert process.poll() is None, 'guest loop exited before the injected signal'
        process.send_signal(signal.SIGSEGV)
        output, _ = process.communicate(timeout=10)
        assert process.returncode == -signal.SIGSEGV, (process.returncode, output[-1000:])
        incoming = work / 'state' / 'pspc' / 'crashes' / 'incoming'
        raws = list(incoming.glob('*.raw'))
        assert len(raws) == 1 and raws[0].stat().st_size > 0, raws
        assert not reports_in(work), 'signal handler should not finalize synchronously'
        result = run_pspc(pspc, exit_elf, work, env, ['--set', 'crash_reports=1'])
        assert result.returncode == 0, (result.returncode, result.stdout[-1000:])
        reports = reports_in(work)
        assert len(reports) == 1, reports
        signal_report = json.loads(reports[0].read_text())
        assert signal_report['kind'] == 'signal'
        assert signal_report['crash']['signal'] == 'SIGSEGV' and signal_report['crash']['signal_number'] == 11
        assert signal_report['crash']['registers'], 'missing registers'
        assert signal_report['crash']['fault_address']
        assert len(signal_report['stack']) > 0
        assert not any(incoming.glob('*.raw')), 'finalization did not consume the raw record'

        # 4. End-to-end upload to the local collector service; the client deletes its copy.
        work = base / 'upload'
        work.mkdir()
        env = base_env(work)
        elf = work / 'jump.elf'
        elf.write_bytes(programs['jump'])
        result = run_pspc(pspc, elf, work, env, ['--set', 'crash_reports=1'])
        assert result.returncode == 3
        local_reports = reports_in(work)
        assert len(local_reports) == 1
        payload = local_reports[0].read_bytes()
        collector_root = base / 'collector'
        collector_root.mkdir()
        probe = socket.socket()
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
        probe.close()
        if sys.platform == 'win32' or not shutil.which('openssl'):
            print('  (skipped local HTTPS collector upload: requires openssl outside Windows)')
        else:
            cert = collector_root / 'cert.pem'
            key = collector_root / 'key.pem'
            subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', str(key),
                            '-out', str(cert), '-days', '1', '-subj', '/CN=localhost',
                            '-addext', 'subjectAltName=IP:127.0.0.1'],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            collector = subprocess.Popen(
                [sys.executable, '-m', 'pspc_crash', '--db', str(collector_root / 'crashes.sqlite'),
                 '--reports-dir', str(collector_root / 'reports'), 'serve', '--listen', f'127.0.0.1:{port}',
                 '--tls-cert', str(cert), '--tls-key', str(key)],
                cwd=repo / 'server', stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            try:
                unverified = ssl._create_unverified_context()
                for _ in range(100):
                    try:
                        urllib.request.urlopen(f'https://127.0.0.1:{port}/v1/info', timeout=0.5,
                                               context=unverified).read()
                        break
                    except Exception:
                        time.sleep(0.05)
                else:
                    raise AssertionError('collector did not start')
                upload_env = dict(env, CURL_CA_BUNDLE=str(cert), SSL_CERT_FILE=str(cert))
                result = run_pspc(pspc, loop, work, upload_env,
                                  ['--set', 'crash_reports=1', '--set', f'crash_server=https://127.0.0.1:{port}',
                                   '--timeout', '2'])
                assert result.returncode == 124, (result.returncode, result.stdout[-1000:])
                stored = sorted((collector_root / 'reports').glob('*.json'))
                for _ in range(60):
                    if stored:
                        break
                    time.sleep(0.05)
                    stored = sorted((collector_root / 'reports').glob('*.json'))
                assert len(stored) == 1, stored
                assert stored[0].read_bytes() == payload, 'uploaded bytes differ from report.json'
                assert json.loads(stored[0].read_text())['kind'] == 'fatal'
                assert not reports_in(work), 'client did not delete the uploaded report'
                assert not any((work / 'state' / 'pspc' / 'crashes' / 'claim').iterdir())

                # A plain-HTTP endpoint override is rejected: the report stays queued locally.
                work_http = base / 'rejected-http'
                work_http.mkdir()
                env_http = dict(base_env(work_http), PSPC_CRASH_URL=f'http://127.0.0.1:{port}')
                elf_http = work_http / 'jump.elf'
                elf_http.write_bytes(programs['jump'])
                result = run_pspc(pspc, elf_http, work_http, env_http,
                                  ['--set', 'crash_reports=1'])
                assert result.returncode == 3, (result.returncode, result.stdout[-1000:])
                assert len(reports_in(work_http)) == 1, 'HTTP endpoint should leave the report queued'
                assert len(list((collector_root / 'reports').glob('*.json'))) == 1
            finally:
                collector.terminate()
                try:
                    collector.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    collector.kill()
                    collector.wait(timeout=5)

    print('Runtime crash reporting: opt-in, fatal/signal reports, guest snapshot and collector upload passed.')


if __name__ == '__main__':
    main()
