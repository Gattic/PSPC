# SPDX-License-Identifier: GPL-2.0-or-later
"""PSPC Crash collector tests: python -m unittest discover -s server/tests (from the repository)."""

import contextlib
import hashlib
import io
import json
import os
import sys
import tempfile
import threading
import unittest
import urllib.error
import urllib.request

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))

from pspc_crash.__main__ import main  # noqa: E402
from pspc_crash.server import (  # noqa: E402
    DEFAULT_MAX_REPORT_BYTES, DEFAULT_RATE_LIMIT, DEFAULT_RATE_WINDOW, CrashServer)
from pspc_crash.store import Store, StoreError  # noqa: E402


def sample_report(crash_id='20260726T123456Z-4242-0', marker='MARKER-ONLY-IN-REPORT'):
    return {
        'schema': 1,
        'crash_id': crash_id,
        'kind': 'signal',
        'process': 'runtime',
        'time_utc': '2026-07-26T12:34:56Z',
        'build': {'version': '0.1.2', 'platform': 'linux', 'abi': 'x86_64'},
        'crash': {'signal': 'SIGSEGV', 'signal_number': 11, 'message': marker},
        'game': {'id': 'NPUG80114', 'title': 'Test Game'},
    }


def minimal_report(crash_id='minimal-1'):
    return {'schema': 1, 'crash_id': crash_id, 'kind': 'fatal', 'process': 'launcher',
            'time_utc': '2026-07-26T12:34:56Z', 'build': {}, 'crash': {}}


class ApiTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.db = os.path.join(cls.tmp.name, 'crashes.sqlite')
        cls.reports_dir = os.path.join(cls.tmp.name, 'reports')
        cls.store = Store(cls.db, cls.reports_dir)
        cls.server = CrashServer(('127.0.0.1', 0), cls.store, behind_proxy=True, log=lambda line: None)
        cls.server.crash_limit.count = 1000
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.base = 'http://127.0.0.1:%d' % cls.server.server_address[1]

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.server.server_close()
        cls.store.close()
        cls.tmp.cleanup()

    def call(self, method, path, raw=None, headers=None, https=True):
        req = urllib.request.Request(self.base + path, data=raw, method=method)
        merged = dict(headers or {})
        if https:
            merged.setdefault('X-Forwarded-Proto', 'https')
        for k, v in merged.items():
            req.add_header(k, v)
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                body = r.read()
                return r.status, json.loads(body) if body else None, body
        except urllib.error.HTTPError as e:
            body = e.read()
            try:
                parsed = json.loads(body) if body else None
            except ValueError:
                parsed = None
            return e.code, parsed, body

    def upload(self, report, content_type='application/json'):
        raw = json.dumps(report).encode('utf-8')
        headers = {'Content-Type': content_type} if content_type is not None else {}
        return self.call('POST', '/v1/crashes', raw, headers)

    def test_defaults(self):
        self.assertEqual(DEFAULT_MAX_REPORT_BYTES, 2 * 1024 * 1024)
        fresh = CrashServer(('127.0.0.1', 0), self.store, log=lambda line: None)
        try:
            self.assertEqual(fresh.max_report_bytes, 2 * 1024 * 1024)
            self.assertEqual(fresh.crash_limit.count, 30)
            self.assertEqual(fresh.crash_limit.window, 3600)
            self.assertEqual((DEFAULT_RATE_LIMIT, DEFAULT_RATE_WINDOW), (30, 3600))
        finally:
            fresh.server_close()

    def test_plain_http_is_rejected(self):
        before = len(self.store.list_reports())
        raw = json.dumps(sample_report(crash_id='plain-http')).encode()
        status, body, _ = self.call('POST', '/v1/crashes', raw, {'Content-Type': 'application/json'}, https=False)
        self.assertEqual(status, 403, body)
        self.assertEqual(body['error'], 'https_required')
        status, body, _ = self.call('GET', '/v1/info', https=False)
        self.assertEqual(status, 403)
        self.assertEqual(len(self.store.list_reports()), before)

    def test_valid_upload_and_stored_content(self):
        report = sample_report()
        raw = json.dumps(report).encode('utf-8')
        status, body, _ = self.upload(report)
        self.assertEqual(status, 201, body)
        self.assertEqual(set(body), {'id'})
        report_id = body['id']
        path = os.path.join(self.reports_dir, report_id + '.json')
        self.assertTrue(os.path.exists(path))
        with open(path, 'rb') as f:
            stored = f.read()
        self.assertEqual(json.loads(stored), report)
        meta = self.store.get_report(report_id)
        self.assertIsNotNone(meta)
        self.assertEqual(meta['crash_id'], report['crash_id'])
        self.assertEqual(meta['schema'], 1)
        self.assertEqual(meta['platform'], 'linux')
        self.assertEqual(meta['app_version'], '0.1.2')
        self.assertEqual(meta['kind'], 'signal')
        self.assertEqual(meta['game_id'], 'NPUG80114')
        self.assertEqual(meta['size'], len(raw))
        self.assertEqual(meta['sha256'], hashlib.sha256(raw).hexdigest())
        self.assertGreater(meta['received_ms'], 0)
        # Optional fields are not required.
        status, body, _ = self.upload(minimal_report())
        self.assertEqual(status, 201, body)
        meta = self.store.get_report(body['id'])
        self.assertIsNone(meta['game_id'])
        self.assertEqual(meta['kind'], 'fatal')

    def test_rejections(self):
        report = sample_report()
        # Missing or wrong content type.
        raw = json.dumps(report).encode()
        self.assertEqual(self.call('POST', '/v1/crashes', raw)[0], 400)
        self.assertEqual(self.call('POST', '/v1/crashes', raw, {'Content-Type': 'text/plain'})[0], 400)
        self.assertEqual(self.upload(report, content_type='application/json; charset=utf-8')[0], 201)
        # Bad JSON and non-object JSON.
        self.assertEqual(self.call('POST', '/v1/crashes', b'{not json', {'Content-Type': 'application/json'})[0], 400)
        self.assertEqual(self.call('POST', '/v1/crashes', b'[]', {'Content-Type': 'application/json'})[0], 400)
        # Schema mismatch, including booleans which are ints in Python.
        for bad_schema in (2, '1', True, None):
            r = dict(report, schema=bad_schema)
            self.assertEqual(self.upload(r)[0], 400, bad_schema)
        # crash_id charset and length.
        for bad_id in ('', 'has space', 'bad/slash', 'x' * 65, 'line\n', 123, None):
            r = dict(report, crash_id=bad_id)
            self.assertEqual(self.upload(r)[0], 400, bad_id)
        self.assertEqual(self.upload(dict(report, crash_id='a' * 64))[0], 201)
        # Every required top-level key.
        for key in ('schema', 'crash_id', 'kind', 'process', 'time_utc', 'build', 'crash'):
            r = dict(report)
            del r[key]
            self.assertEqual(self.upload(r)[0], 400, key)

    def test_bug_report_accepted_and_metadata(self):
        report = sample_report(crash_id='bug-1')
        report['kind'] = 'bug'
        del report['crash']
        report['bug'] = {'description': 'The game freezes on the\nsecond mission.'}
        status, body, _ = self.upload(report)
        self.assertEqual(status, 201, body)
        report_id = body['id']
        with open(os.path.join(self.reports_dir, report_id + '.json'), 'rb') as f:
            stored = f.read()
        self.assertEqual(json.loads(stored), report)
        meta = self.store.get_report(report_id)
        self.assertEqual(meta['kind'], 'bug')
        self.assertEqual(meta['platform'], 'linux')
        self.assertEqual(meta['game_id'], 'NPUG80114')
        # A bug report may explicitly carry a null crash field and empty stack.
        with_null = dict(report, crash=None, stack=[])
        self.assertEqual(self.upload(with_null)[0], 201)

    def test_bug_report_rejections(self):
        base = sample_report(crash_id='bug-bad')
        base['kind'] = 'bug'
        del base['crash']
        good = dict(base, bug={'description': 'broken'})
        self.assertEqual(self.upload(good)[0], 201)
        bad_cases = [
            base,  # missing bug
            dict(base, bug={}),  # missing description
            dict(base, bug={'description': ''}),  # empty
            dict(base, bug={'description': '  \r\n\t '}),  # whitespace only
            dict(base, bug={'description': 123}),
            dict(base, bug={'description': 'hi', 'extra': 1}),
            dict(good, stack=[{'frame': 0}]),  # call stack not allowed for bug reports
            dict(good, crash={'message': 'x'}),
            dict(good, bug='nope'),
        ]
        for i, report in enumerate(bad_cases):
            status, body, _ = self.upload(report)
            self.assertEqual(status, 400, (i, body))
        # Crash reports may not carry a bug section.
        crash = sample_report(crash_id='crash-with-bug')
        self.assertEqual(self.upload(dict(crash, bug={'description': 'x'}))[0], 400)

    def test_inputs_are_sanitized(self):
        report = sample_report(crash_id='sanitize-1')
        report['crash'] = {
            'signal': 'SIG\x1b[31mSEGV',
            'signal_number': 11,
            'message': 'boom \x1b[31mred\x07\x00\u202e spoof\nnext\tline' + 'x' * 6000,
            'thread_id': 7,
            'fault_in_guest_memory': False,
            'registers': {'pc': '0x1\x1b'},
        }
        report['build'] = {'version': '0.1.2\x07', 'platform': 'linux'}
        report['log_tail'] = {'truncated': False, 'lines': ['a\x1b[2J\x00b', 'y' * 5000]}
        status, body, _ = self.upload(report)
        self.assertEqual(status, 201, body)
        stored_path = os.path.join(self.reports_dir, body['id'] + '.json')
        with open(stored_path, 'rb') as f:
            raw = f.read()
        self.assertTrue(raw.isascii())
        stored = json.loads(raw)

        def walk(value):
            if isinstance(value, str):
                return [value]
            if isinstance(value, list):
                return sum((walk(v) for v in value), [])
            if isinstance(value, dict):
                return sum((walk(v) for v in value.values()), [])
            return []
        for text in walk(stored):
            self.assertNotIn('\x1b', text)
            self.assertNotIn('\x07', text)
            self.assertNotIn('\x00', text)
            self.assertNotIn('\u202e', text)
        self.assertLessEqual(len(stored['crash']['message']), 4096)
        self.assertIn('\nnext\tline', stored['crash']['message'])
        self.assertLessEqual(len(stored['log_tail']['lines'][1]), 2048)
        self.assertEqual(stored['crash']['registers']['pc'], '0x1 ')
        meta = self.store.get_report(body['id'])
        self.assertEqual(meta['app_version'], '0.1.2 ')

        # Bug descriptions are sanitized and capped at 8192 characters.
        bug = sample_report(crash_id='sanitize-bug')
        bug['kind'] = 'bug'
        del bug['crash']
        bug['bug'] = {'description': '  \x1b[31mbroken\x07 \u202e look\r\nline2' + 'z' * 12000}
        status, body, _ = self.upload(bug)
        self.assertEqual(status, 201, body)
        with open(os.path.join(self.reports_dir, body['id'] + '.json'), 'rb') as f:
            stored = json.load(f)
        description = stored['bug']['description']
        self.assertLessEqual(len(description), 8192)
        self.assertGreater(len(description), 8000)
        self.assertTrue(description.startswith('[31mbroken  ? look\nline2z'), description[:40])
        self.assertNotIn('\x1b', description)

    def test_rejects_malformed_reports(self):
        report = sample_report(crash_id='malformed')
        raw = json.dumps(report).encode()
        # Duplicate keys are rejected so validation cannot be bypassed.
        dup = raw[:-1] + b', "kind": "fatal"}'
        status, body, _ = self.call('POST', '/v1/crashes', dup, {'Content-Type': 'application/json'})
        self.assertEqual(status, 400, body)
        self.assertEqual(body['error'], 'bad_json')
        # Non-finite numbers are rejected.
        nan = raw[:-1] + b', "x": NaN}'
        status, body, _ = self.call('POST', '/v1/crashes', nan, {'Content-Type': 'application/json'})
        self.assertEqual(status, 400, body)
        # Deep nesting is handled as a bad request, not a server error.
        deep = (b'[' * 5000) + (b']' * 5000)
        status, _, _ = self.call('POST', '/v1/crashes', deep, {'Content-Type': 'application/json'})
        self.assertEqual(status, 400)
        # Unknown fields, kinds and malformed field values are rejected.
        bad_reports = [
            dict(report, unexpected='x'),
            dict(report, kind='hack'),
            dict(report, kind=123),
            dict(report, process='has space'),
            dict(report, process=7),
            dict(report, time_utc='yesterday'),
            dict(report, build=[]),
            dict(report, environment='x'),
            dict(report, crash=[]),
            dict(report, crash={'message': 12}),
            dict(report, crash={'registers': {'pc': 1}}),
            dict(report, stack='x'),
            dict(report, stack=[{'frame': 0}] * 600),
            dict(report, modules=[{'name': 'a'}] * 300),
            dict(report, log_tail={'lines': ['a'] * 600}),
        ]
        for i, bad in enumerate(bad_reports):
            status, body, _ = self.upload(bad)
            self.assertEqual(status, 400, (i, body))

    def test_rejects_ambiguous_body_framing(self):
        import http.client
        host, port = self.server.server_address
        conn = http.client.HTTPConnection(host, port, timeout=10)
        try:
            conn.putrequest('POST', '/v1/crashes')
            conn.putheader('Content-Type', 'application/json')
            conn.putheader('Transfer-Encoding', 'chunked')
            conn.putheader('X-Forwarded-Proto', 'https')
            conn.endheaders()
            conn.send(b'2\r\n{}\r\n0\r\n\r\n')
            response = conn.getresponse()
            response.read()
            self.assertEqual(response.status, 400)
        finally:
            conn.close()

    def test_no_public_retrieval(self):
        report = sample_report(marker='SECRET-REPORT-MARKER-9876')
        status, body, _ = self.upload(report)
        self.assertEqual(status, 201)
        report_id = body['id']
        for method, path in (('GET', '/v1/crashes'), ('GET', '/v1/crashes/' + report_id),
                             ('GET', '/%s.json' % report_id), ('GET', '/v1/crashes/' + report_id + '.json'),
                             ('POST', '/v1/crashes/' + report_id), ('DELETE', '/v1/crashes/' + report_id)):
            status, _, raw = self.call(method, path)
            self.assertIn(status, (404, 405), (method, path, status))
            self.assertNotIn(b'SECRET-REPORT-MARKER-9876', raw)
            self.assertNotIn(report['crash_id'].encode(), raw)
        self.assertEqual(self.call('GET', '/v1/info')[0], 200)


class LimitTests(unittest.TestCase):
    def run_server(self, **kw):
        tmp = tempfile.TemporaryDirectory()
        store = Store(os.path.join(tmp.name, 'crashes.sqlite'), os.path.join(tmp.name, 'reports'))
        server = CrashServer(('127.0.0.1', 0), store, log=lambda line: None,
                             **({'behind_proxy': True} | kw))
        threading.Thread(target=server.serve_forever, daemon=True).start()

        def stop():
            server.shutdown()
            server.server_close()
            store.close()
            tmp.cleanup()
        self.addCleanup(stop)
        return server

    def post(self, server, raw, content_type='application/json', forwarded=None, proto='https'):
        req = urllib.request.Request('http://127.0.0.1:%d/v1/crashes' % server.server_address[1],
                                     data=raw, method='POST')
        if content_type is not None:
            req.add_header('Content-Type', content_type)
        if proto is not None:
            req.add_header('X-Forwarded-Proto', proto)
        if forwarded:
            req.add_header('X-Forwarded-For', forwarded)
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                r.read()
                return r.status
        except urllib.error.HTTPError as e:
            e.read()
            return e.code

    def test_oversize(self):
        server = self.run_server(max_report_bytes=1024)
        payload = json.dumps(sample_report()).encode() + b' ' * 2000
        self.assertGreater(len(payload), 1024)
        self.assertEqual(self.post(server, payload), 413)
        # At or under the limit is still accepted.
        small = json.dumps(minimal_report()).encode()
        self.assertLessEqual(len(small), 1024)
        self.assertEqual(self.post(server, small), 201)

    def test_rate_limit_per_address(self):
        server = self.run_server(rate_limit=2, rate_window=3600)
        raw = json.dumps(minimal_report()).encode()
        self.assertEqual([self.post(server, raw) for _ in range(3)], [201, 201, 429])
        self.assertEqual(self.post(server, raw, forwarded='2.2.2.2'), 201)
        self.assertEqual(self.post(server, raw, proto='http'), 403)

    def test_rate_limit_behind_proxy(self):
        server = self.run_server(rate_limit=2, rate_window=3600)
        raw = json.dumps(minimal_report()).encode()
        self.assertEqual([self.post(server, raw, forwarded='1.1.1.1') for _ in range(3)], [201, 201, 429])
        self.assertEqual(self.post(server, raw, forwarded='1.1.1.1, 3.3.3.3'), 201)
        self.assertEqual(self.post(server, raw, forwarded='3.3.3.3'), 201)
        self.assertEqual(self.post(server, raw, forwarded='3.3.3.3'), 429)
        self.assertEqual(self.post(server, raw, forwarded='2.2.2.2'), 201)


class CommandTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.db = os.path.join(self.tmp.name, 'crashes.sqlite')
        self.reports_dir = os.path.join(self.tmp.name, 'reports')

    def run_main(self, args, stdin=''):
        out, err = io.StringIO(), io.StringIO()
        old = sys.stdin
        sys.stdin = io.StringIO(stdin)
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = main(['--db', self.db, '--reports-dir', self.reports_dir] + args)
        finally:
            sys.stdin = old
        return rc, out.getvalue(), err.getvalue()

    def seed(self):
        store = Store(self.db, self.reports_dir)
        try:
            one = json.dumps(sample_report('first-report', 'ONE'), indent=2).encode()
            two = json.dumps(sample_report('second-report', 'TWO')).encode()
            return (store.save_report(one, crash_id='first-report', schema=1, platform='linux',
                                      app_version='0.1.2', kind='signal', game_id='NPUG80114'),
                    store.save_report(two, crash_id='second-report', schema=1, platform='windows',
                                      app_version='0.1.3', kind='fatal', game_id=None))
        finally:
            store.close()

    def test_list_show_delete(self):
        first, second = self.seed()
        rc, out, _ = self.run_main(['list'])
        self.assertEqual(rc, 0)
        self.assertIn(first, out)
        self.assertIn(second, out)
        self.assertIn('first-report', out)
        self.assertIn('NPUG80114', out)
        # show prints the stored JSON exactly.
        rc, out, _ = self.run_main(['show', first])
        self.assertEqual(rc, 0)
        shown = json.loads(out)
        self.assertEqual(shown['crash_id'], 'first-report')
        self.assertEqual(shown['crash']['message'], 'ONE')
        # delete removes both the row and the file.
        path = os.path.join(self.reports_dir, first + '.json')
        self.assertTrue(os.path.exists(path))
        rc, _, _ = self.run_main(['delete', first])
        self.assertEqual(rc, 0)
        self.assertFalse(os.path.exists(path))
        self.assertEqual(self.run_main(['show', first])[0], 1)
        self.assertEqual(self.run_main(['delete', first])[0], 1)
        self.assertEqual(self.run_main(['show', '../etc/passwd'])[0], 1)
        rc, out, _ = self.run_main(['list'])
        self.assertNotIn(first, out)
        self.assertIn(second, out)
        store = Store(self.db, self.reports_dir)
        try:
            self.assertIsNone(store.get_report(first))
            self.assertIsNotNone(store.get_report(second))
        finally:
            store.close()

    def test_tls_options_come_together(self):
        with self.assertRaises(SystemExit):
            self.run_main(['serve'])
        with self.assertRaises(SystemExit):
            self.run_main(['serve', '--tls-cert', 'cert.pem'])
        with self.assertRaises(SystemExit):
            self.run_main(['serve', '--tls-key', 'key.pem'])
        with self.assertRaises(SystemExit):
            self.run_main(['serve', '--max-report-bytes', '0'])


if __name__ == '__main__':
    unittest.main()
