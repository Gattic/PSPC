# SPDX-License-Identifier: GPL-2.0-or-later
"""The PSPC Crash collector HTTP API. See server/README.md for the endpoints."""

import json
import re
import ssl
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from . import __version__
from .store import StoreError

DEFAULT_MAX_REPORT_BYTES = 2 * 1024 * 1024
DEFAULT_RATE_LIMIT = 30
DEFAULT_RATE_WINDOW = 3600
CRASH_ID_RE = re.compile(r'^[A-Za-z0-9._-]{1,64}$')
REQUIRED_KEYS = ('schema', 'crash_id', 'kind', 'process', 'time_utc', 'build', 'crash')


class RateLimiter:
    """At most `count` submissions per `window` seconds per client address."""

    def __init__(self, count, window):
        self.count, self.window = count, window
        self._hits, self._lock = {}, threading.Lock()

    def allow(self, addr):
        now = time.monotonic()
        with self._lock:
            hits = [t for t in self._hits.get(addr, ()) if now - t < self.window]
            if len(hits) >= self.count:
                self._hits[addr] = hits
                return False
            hits.append(now)
            self._hits[addr] = hits
            return True


class CrashServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address, store, *, behind_proxy=False, max_report_bytes=DEFAULT_MAX_REPORT_BYTES,
                 rate_limit=DEFAULT_RATE_LIMIT, rate_window=DEFAULT_RATE_WINDOW, log=print):
        super().__init__(address, Handler)
        self.store = store
        self.behind_proxy = behind_proxy
        self.max_report_bytes = max_report_bytes
        self.log_line = log
        self.crash_limit = RateLimiter(rate_limit, rate_window)

    def handle_error(self, request, client_address):
        if isinstance(sys.exc_info()[1], (ConnectionError, TimeoutError)):
            return
        super().handle_error(request, client_address)


class Handler(BaseHTTPRequestHandler):
    server_version = 'PSPCCrash/' + __version__
    protocol_version = 'HTTP/1.1'
    timeout = 30

    def log_message(self, fmt, *args):
        self.server.log_line('%s %s' % (self._client_ip(), fmt % args))

    def log_error(self, fmt, *args):
        if fmt.startswith('Request timed out'):
            return
        super().log_error(fmt, *args)

    # ---- plumbing

    def _is_https(self):
        if isinstance(self.connection, ssl.SSLSocket):
            return True
        if not self.server.behind_proxy:
            return False
        proto = (self.headers.get('X-Forwarded-Proto') or '').split(',')[-1].strip().lower()
        return proto == 'https'

    def _client_ip(self):
        headers = getattr(self, 'headers', None)
        if self.server.behind_proxy and headers is not None:
            cf = (headers.get('CF-Connecting-IP') or '').strip()
            if cf and ',' not in cf:
                return cf
            forwarded = [a.strip() for a in (headers.get('X-Forwarded-For') or '').split(',') if a.strip()]
            if forwarded:
                return forwarded[-1]
        return self.client_address[0]

    def _send(self, status, payload=None):
        body = b'' if payload is None else json.dumps(payload).encode('utf-8')
        self.send_response(status)
        if payload is not None:
            self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        if self._is_https():
            self.send_header('Strict-Transport-Security', 'max-age=31536000')
        self.end_headers()
        if body and self.command != 'HEAD':
            self.wfile.write(body)

    def _error(self, status, code, message):
        self._send(status, {'error': code, 'message': message})

    def _read_body(self):
        # Read before answering (see pspc_network): an unread body can reset the connection.
        try:
            length = int(self.headers.get('Content-Length') or 0)
        except ValueError:
            length = 0
        if length > self.server.max_report_bytes:
            self.close_connection = True
            self._body = None
            return
        if length <= 0:
            self._body = b''
            return
        self._body = self.rfile.read(length)

    def _dispatch(self, method):
        path = self.path.split('?', 1)[0].rstrip('/')
        self._read_body()
        try:
            if not self._is_https():
                raise StoreError(403, 'https_required', 'Crash reports are accepted only over HTTPS.')
            route = ROUTES.get((method, path))
            if route:
                return route(self)
            self._error(404, 'not_found', 'No such endpoint.')
        except StoreError as e:
            self._error(e.status, e.code, e.message)
        except Exception as e:
            self.server.log_line('error handling %s %s: %r' % (method, path, e))
            self._error(500, 'internal', 'Server error.')

    def do_GET(self):
        self._dispatch('GET')

    def do_POST(self):
        self._dispatch('POST')

    def do_PUT(self):
        self._dispatch('PUT')

    def do_DELETE(self):
        self._dispatch('DELETE')

    # ---- endpoints

    def get_info(self):
        self._send(200, {'name': 'PSPC Crash', 'version': __version__, 'api': 1, 'https_only': True})

    def post_crashes(self):
        if not self.server.crash_limit.allow(self._client_ip()):
            raise StoreError(429, 'slow_down', 'Too many crash reports; try again later.')
        if self._body is None:
            raise StoreError(413, 'too_large', 'Report too large.')
        content_type = (self.headers.get('Content-Type') or '').split(';', 1)[0].strip().lower()
        if content_type != 'application/json':
            raise StoreError(400, 'bad_content_type', 'Content-Type must be application/json.')
        try:
            data = json.loads(self._body.decode('utf-8'))
        except (ValueError, UnicodeDecodeError):
            raise StoreError(400, 'bad_json', 'The request body is not JSON.')
        if not isinstance(data, dict):
            raise StoreError(400, 'bad_json', 'The report must be a JSON object.')
        schema = data.get('schema')
        if type(schema) is not int or schema != 1:
            raise StoreError(400, 'bad_schema', 'Unsupported report schema.')
        crash_id = data.get('crash_id')
        if not isinstance(crash_id, str) or not CRASH_ID_RE.fullmatch(crash_id):
            raise StoreError(400, 'bad_crash_id', 'Invalid crash_id.')
        for key in REQUIRED_KEYS:
            if key not in data:
                raise StoreError(400, 'missing_field', 'Missing required field: %s.' % key)
        build = data.get('build') if isinstance(data.get('build'), dict) else {}
        game = data.get('game') if isinstance(data.get('game'), dict) else {}

        def text(value):
            return value if isinstance(value, str) else None

        report_id = self.server.store.save_report(
            self._body, crash_id=crash_id, schema=1,
            platform=text(build.get('platform')), app_version=text(build.get('version')),
            kind=text(data.get('kind')), game_id=text(game.get('id')))
        self.server.log_line('crash report stored: %s (%s)' % (report_id, crash_id))
        self._send(201, {'id': report_id})


ROUTES = {
    ('GET', '/v1/info'): Handler.get_info,
    ('POST', '/v1/crashes'): Handler.post_crashes,
}
