# SPDX-License-Identifier: GPL-2.0-or-later
"""python -m pspc_crash serve|list|show|delete ... (see server/README.md)."""

import argparse
import ssl
import sys
import time

from . import __version__
from .server import DEFAULT_MAX_REPORT_BYTES, CrashServer
from .store import Store, StoreError


def _log(line):
    print('%s %s' % (time.strftime('%Y-%m-%d %H:%M:%S'), line), flush=True)


def serve(args):
    store = Store(args.db, args.reports_dir)
    host, _, port = args.listen.rpartition(':')
    server = CrashServer((host or '127.0.0.1', int(port)), store,
                         behind_proxy=args.behind_proxy, max_report_bytes=args.max_report_bytes, log=_log)
    scheme = 'http'
    if args.tls_cert:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        context.load_cert_chain(args.tls_cert, args.tls_key)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        scheme = 'https'
    mode = 'TLS' if scheme == 'https' else 'HTTPS via reverse proxy'
    _log('PSPC Crash %s on %s://%s:%d (%s; database %s, reports %s, max report %d bytes)' % (
        __version__, scheme, host or '127.0.0.1', server.server_address[1], mode, args.db, args.reports_dir,
        args.max_report_bytes))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        store.close()


def main(argv=None):
    ap = argparse.ArgumentParser(prog='python -m pspc_crash', description=__doc__)
    ap.add_argument('--db', default='crashes.sqlite', help='database file (default: %(default)s)')
    ap.add_argument('--reports-dir', default='reports', help='directory for report files (default: %(default)s)')
    sub = ap.add_subparsers(dest='command', required=True)
    s = sub.add_parser('serve', help='run the collector')
    s.add_argument('--listen', default='127.0.0.1:8424', help='address:port (default: %(default)s)')
    s.add_argument('--tls-cert', help='serve HTTPS with this certificate chain (PEM)')
    s.add_argument('--tls-key', help='private key for --tls-cert (PEM)')
    s.add_argument('--behind-proxy', action='store_true',
                   help="behind a TLS reverse proxy: require X-Forwarded-Proto: https and take client "
                        "addresses from CF-Connecting-IP or X-Forwarded-For")
    s.add_argument('--max-report-bytes', type=int, default=DEFAULT_MAX_REPORT_BYTES, metavar='N',
                   help='maximum request body size (default: %(default)s)')
    sub.add_parser('list', help='list stored reports (metadata only)')
    p = sub.add_parser('show', help='print the stored JSON of a report')
    p.add_argument('id')
    p = sub.add_parser('delete', help='delete a report record and its stored file')
    p.add_argument('id')
    args = ap.parse_args(argv)
    if args.command == 'serve':
        if bool(args.tls_cert) != bool(args.tls_key):
            ap.error('--tls-cert and --tls-key go together')
        if not args.tls_cert and not args.behind_proxy:
            ap.error('serve requires --tls-cert/--tls-key or --behind-proxy; plain HTTP is not served')
        if args.max_report_bytes <= 0:
            ap.error('--max-report-bytes must be positive')
        return serve(args)
    store = Store(args.db, args.reports_dir)
    try:
        if args.command == 'list':
            for r in store.list_reports():
                print('%s %s %-10s %-8s %-10s %-8s %8d %s' % (
                    r['id'], time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime(r['received_ms'] / 1000.0)),
                    r['crash_id'], (r['platform'] or '-')[:10], (r['app_version'] or '-')[:10],
                    (r['kind'] or '-')[:8], r['size'], r['game_id'] or '-'))
        elif args.command == 'show':
            raw = store.report_json(args.id)
            sys.stdout.write(raw.decode('utf-8'))
            if not raw.endswith(b'\n'):
                sys.stdout.write('\n')
        elif args.command == 'delete':
            store.delete_report(args.id)
            print('deleted %s' % args.id)
    except StoreError as e:
        print(e.message, file=sys.stderr)
        return 1
    finally:
        store.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
