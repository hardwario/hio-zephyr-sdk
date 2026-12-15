#!/usr/bin/env python3
#
# Copyright (c) 2026 HARDWARIO a.s.
#
# SPDX-License-Identifier: LicenseRef-HARDWARIO-5-Clause
#
"""west flash-mcp: flash a build through the device-console MCP server.

The MCP server (rttt) owns the J-Link and the RTT session, so flashing
with `west flash` would fight it for the probe. This command asks the server
to flash instead and then re-attaches RTT, so the console and every agent
using the server keep working.

The server URL comes from --url, or from the `device-console` entry of the
nearest .mcp.json (the current directory and its parents, then the west
workspace), or from the file given with --mcp-json.

It speaks MCP Streamable HTTP with the standard library only, so it does not
depend on the version of the `mcp` package installed.
"""

import argparse
import itertools
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

try:
    from west.commands import WestCommand
    from west import log
except ImportError:
    if __name__ == '__main__':
        class WestCommand:
            def __init__(self, name, help, description):
                self.name = name
                self.help = help
                self.description = description
                self.topdir = None
                self.config = None

        class log:
            @staticmethod
            def inf(*a, **_):
                print(*a, flush=True)

            @staticmethod
            def wrn(*a, **_):
                print('WARNING:', *a, file=sys.stderr, flush=True)

            @staticmethod
            def die(*a, **_):
                sys.exit('FATAL ERROR: ' + ' '.join(str(x) for x in a))
    else:
        raise

DEFAULT_SERVER = 'device-console'
PROTOCOL_VERSION = '2025-06-18'
LOCAL_HOSTS = {'localhost', '127.0.0.1', '::1'}
# Inside the build directory, in order of preference.
FIRMWARE_CANDIDATES = ('merged.hex', 'zephyr/merged.hex', 'zephyr/zephyr.hex')


class MCPError(Exception):
    pass


class MCPClient:
    """Minimal MCP client over Streamable HTTP (JSON or SSE responses)."""

    def __init__(self, url, headers=None, timeout=600):
        self.url = url
        self.headers = dict(headers or {})
        self.timeout = timeout
        self.session_id = None
        self._ids = itertools.count(1)

    def _post(self, message, on_notification=None):
        headers = {
            'Content-Type': 'application/json',
            'Accept': 'application/json, text/event-stream',
            'MCP-Protocol-Version': PROTOCOL_VERSION,
            **self.headers,
        }
        if self.session_id:
            headers['Mcp-Session-Id'] = self.session_id
        req = urllib.request.Request(self.url, data=json.dumps(message).encode(),
                                     headers=headers, method='POST')
        try:
            resp = urllib.request.urlopen(req, timeout=self.timeout)
        except urllib.error.HTTPError as e:
            body = e.read().decode(errors='replace').strip()
            raise MCPError(f'HTTP {e.code} from {self.url}: {body or e.reason}') from None
        except (urllib.error.URLError, OSError) as e:
            reason = getattr(e, 'reason', e)
            raise MCPError(f'cannot reach MCP server {self.url}: {reason}') from None

        with resp:
            sid = resp.headers.get('Mcp-Session-Id')
            if sid:
                self.session_id = sid
            if 'id' not in message:  # notification: 202, no body
                return None
            ctype = resp.headers.get('Content-Type', '')
            if ctype.startswith('text/event-stream'):
                return self._read_sse(resp, message['id'], on_notification)
            body = resp.read().decode()
            return self._dispatch(json.loads(body), message['id'], on_notification)

    def _read_sse(self, resp, req_id, on_notification):
        data = []
        for raw in resp:
            line = raw.decode('utf-8', errors='replace').rstrip('\r\n')
            if line.startswith('data:'):
                data.append(line[5:].lstrip(' '))
            elif line == '' and data:
                result = self._dispatch(json.loads('\n'.join(data)), req_id, on_notification)
                data = []
                if result is not None:
                    return result
        raise MCPError('the MCP server closed the stream without a response')

    @staticmethod
    def _dispatch(msg, req_id, on_notification):
        for m in msg if isinstance(msg, list) else [msg]:
            if m.get('id') == req_id and ('result' in m or 'error' in m):
                if 'error' in m:
                    err = m['error']
                    raise MCPError(f"{err.get('message')} (code {err.get('code')})")
                return m['result']
            if 'method' in m and on_notification:
                on_notification(m['method'], m.get('params') or {})
        return None

    def request(self, method, params=None, on_notification=None):
        msg = {'jsonrpc': '2.0', 'id': next(self._ids), 'method': method}
        if params is not None:
            msg['params'] = params
        return self._post(msg, on_notification)

    def notify(self, method, params=None):
        msg = {'jsonrpc': '2.0', 'method': method}
        if params is not None:
            msg['params'] = params
        self._post(msg)

    def initialize(self):
        result = self.request('initialize', {
            'protocolVersion': PROTOCOL_VERSION,
            'capabilities': {},
            'clientInfo': {'name': 'west-flash-mcp', 'version': '1.0'},
        })
        self.notify('notifications/initialized')
        return result

    def call_tool(self, name, arguments=None, on_progress=None):
        params = {'name': name, 'arguments': arguments or {}}
        on_notification = None
        if on_progress:
            params['_meta'] = {'progressToken': f'{name}-{next(self._ids)}'}

            def on_notification(method, p):
                if method == 'notifications/progress':
                    on_progress(p)
        result = self.request('tools/call', params, on_notification)
        text = '\n'.join(c.get('text', '') for c in result.get('content', [])
                         if c.get('type') == 'text').strip()
        if result.get('isError'):
            raise MCPError(f'{name}: {text or "tool failed"}')
        if result.get('structuredContent') is not None:
            data = result['structuredContent']
            if isinstance(data, dict) and set(data) == {'result'}:
                data = data['result']
            return data, text
        try:
            return json.loads(text), text
        except ValueError:
            return None, text

    def close(self):
        if not self.session_id:
            return
        headers = {**self.headers, 'Mcp-Session-Id': self.session_id}
        req = urllib.request.Request(self.url, headers=headers, method='DELETE')
        try:
            urllib.request.urlopen(req, timeout=5).close()
        except (urllib.error.URLError, OSError):
            pass  # servers may refuse session termination (405)


_ENV_REF = re.compile(r'\$\{([A-Za-z_][A-Za-z0-9_]*)(?::-([^}]*))?\}')


def expand_env(value):
    """Expand ${VAR} and ${VAR:-default} the way Claude Code does in .mcp.json."""
    if not isinstance(value, str):
        return value
    return _ENV_REF.sub(lambda m: os.environ.get(m.group(1), m.group(2) or ''), value)


def find_mcp_json(topdir):
    starts = [Path.cwd()]
    if topdir:
        starts.append(Path(topdir))
    seen = set()
    for start in starts:
        for d in [start, *start.parents]:
            if d in seen:
                continue
            seen.add(d)
            p = d / '.mcp.json'
            if p.is_file():
                return p
    return None


def load_server(path, name):
    try:
        cfg = json.loads(Path(path).read_text())
    except (OSError, ValueError) as e:
        log.die(f'cannot read {path}: {e}')
    servers = cfg.get('mcpServers', {})
    if name not in servers:
        log.die(f'{path} has no MCP server "{name}" (has: {", ".join(servers) or "none"})')
    server = servers[name]
    url = expand_env(server.get('url'))
    if not url:
        log.die(f'MCP server "{name}" in {path} has no url (type {server.get("type")}); '
                'only HTTP servers are supported')
    headers = {k: expand_env(v) for k, v in (server.get('headers') or {}).items()}
    return url, headers


def zephyr_find_build_dir(build_dir, topdir, config):
    """Zephyr's own build directory heuristic, like `west flash -d`."""
    zephyr_base = os.environ.get('ZEPHYR_BASE')
    if not zephyr_base and topdir and config is not None:
        base = config.get('zephyr.base') if hasattr(config, 'get') else None
        if base:
            zephyr_base = os.path.join(topdir, base)
    if zephyr_base:
        sys.path.insert(0, os.path.join(zephyr_base, 'scripts', 'west_commands'))
        try:
            from build_helpers import find_build_dir
            return find_build_dir(build_dir)
        except Exception:
            pass
    return os.path.abspath(build_dir or 'build')


def default_domain_dir(build_dir):
    """Build directory of the default sysbuild domain (the application)."""
    domains = Path(build_dir) / 'domains.yaml'
    if domains.is_file():
        try:
            import yaml
            d = yaml.safe_load(domains.read_text())
            for dom in d.get('domains', []):
                if dom.get('name') == d.get('default'):
                    return Path(dom['build_dir'])
        except Exception:
            pass
    return Path(build_dir)


def rtt_address_from_elf(elf):
    try:
        from elftools.elf.elffile import ELFFile
        from elftools.elf.sections import SymbolTableSection
    except ImportError:
        log.die('reading _SEGGER_RTT needs pyelftools (pip install pyelftools)')
    with open(elf, 'rb') as f:
        for section in ELFFile(f).iter_sections():
            if isinstance(section, SymbolTableSection):
                for sym in section.get_symbol_by_name('_SEGGER_RTT') or []:
                    return f"0x{sym['st_value']:08x}"
    return None


def upload(url, headers, firmware):
    """Upload the firmware to a remote server; returns its server-side path."""
    u = urllib.parse.urlsplit(url)
    query = urllib.parse.urlencode({'filename': firmware.name})
    up = urllib.parse.urlunsplit((u.scheme, u.netloc, '/upload', query, ''))
    req = urllib.request.Request(up, data=firmware.read_bytes(), method='POST',
                                 headers={**headers, 'Content-Type': 'application/octet-stream'})
    try:
        with urllib.request.urlopen(req, timeout=120) as resp:
            return json.loads(resp.read().decode())['path']
    except (urllib.error.URLError, OSError, ValueError, KeyError) as e:
        log.die(f'upload to {up} failed: {e}')


class Progress:
    """Flash progress: one rewritten line on a terminal, every 10 % otherwise."""

    def __init__(self):
        self.tty = sys.stdout.isatty()
        self.step = -1
        self.width = 0

    def update(self, p):
        total = p.get('total')
        pct = int(100 * p.get('progress', 0) / total) if total else None
        line = '   ' + ' '.join(x for x in (f'{pct:3d}%' if pct is not None else '',
                                            p.get('message') or '') if x)
        if self.tty:
            print('\r' + line.ljust(self.width), end='', flush=True)
            self.width = len(line)
        elif pct is None or pct // 10 != self.step:
            self.step = pct // 10 if pct is not None else self.step
            print(line, flush=True)

    def end(self):
        if self.tty and self.width:
            print('\r' + ' ' * self.width + '\r', end='', flush=True)


class FlashMCP(WestCommand):

    def __init__(self):
        super().__init__(
            'flash-mcp',
            'flash through the device-console MCP server and reconnect RTT',
            __doc__)

    def do_add_parser(self, parser_adder):
        parser = parser_adder.add_parser(self.name, help=self.help, description=self.description,
                                         formatter_class=argparse.RawDescriptionHelpFormatter)
        self._add_arguments(parser)
        return parser

    @staticmethod
    def _add_arguments(parser):
        parser.add_argument('-d', '--build-dir', help='build directory (default: as west flash)')
        parser.add_argument('-f', '--file', help='firmware file to flash (default: merged.hex, '
                            'zephyr/merged.hex or zephyr/zephyr.hex in the build directory)')
        parser.add_argument('--url', help='MCP server URL (overrides .mcp.json)')
        parser.add_argument('--mcp-json', help='.mcp.json to read (default: nearest one in the '
                            'current directory, its parents or the west workspace)')
        parser.add_argument('--server', default=DEFAULT_SERVER,
                            help=f'MCP server name in .mcp.json (default: {DEFAULT_SERVER})')
        parser.add_argument('-H', '--header', action='append', default=[], metavar='NAME:VALUE',
                            help='extra HTTP header, e.g. "Authorization: Bearer TOKEN"')
        parser.add_argument('--upload', action=argparse.BooleanOptionalAction, default=None,
                            help='upload the firmware to the server first '
                            '(default: only when the server is not on this machine)')
        parser.add_argument('--rtt-address', default='',
                            help='RTT control block address for the reconnect: "elf" takes '
                            '_SEGGER_RTT from the application ELF, "auto" returns to J-Link '
                            'auto-search, 0x... sets it; sticky on the server '
                            '(default: keep the server setting)')
        parser.add_argument('--no-reconnect', dest='reconnect', action='store_false',
                            help='do not reconnect RTT after flashing')
        parser.add_argument('--wait', type=float, default=30, metavar='SECONDS',
                            help='wait this long for RTT to connect after the reconnect, '
                            '0 to not wait (default: 30)')

    def do_run(self, args, unknown_args):
        topdir = getattr(self, 'topdir', None)
        config = getattr(self, 'config', None)

        # Server
        headers = {}
        if args.url:
            url = args.url
        else:
            mcp_json = Path(args.mcp_json) if args.mcp_json else find_mcp_json(topdir)
            if not mcp_json:
                log.die('no .mcp.json found; pass --url or --mcp-json')
            url, headers = load_server(mcp_json, args.server)
            log.inf(f'-- flash-mcp: {args.server} from {mcp_json}')
        for h in args.header:
            name, sep, value = h.partition(':')
            if not sep:
                log.die(f'bad --header "{h}", expected NAME:VALUE')
            headers[name.strip()] = value.strip()

        # Firmware
        if args.file:
            firmware = Path(args.file).resolve()
            build_dir = Path(zephyr_find_build_dir(args.build_dir, topdir, config))
        else:
            build_dir = Path(zephyr_find_build_dir(args.build_dir, topdir, config))
            firmware = next((build_dir / c for c in FIRMWARE_CANDIDATES
                             if (build_dir / c).is_file()), None)
            if not firmware:
                log.die(f'no firmware in {build_dir} (looked for {", ".join(FIRMWARE_CANDIDATES)}); '
                        'build first or pass --file')
        if not firmware.is_file():
            log.die(f'{firmware} does not exist')

        rtt_address = args.rtt_address
        if rtt_address == 'elf':
            elf = default_domain_dir(build_dir) / 'zephyr' / 'zephyr.elf'
            if not elf.is_file():
                log.die(f'{elf} does not exist; pass --rtt-address 0x...')
            rtt_address = rtt_address_from_elf(elf)
            if not rtt_address:
                log.wrn(f'{elf} has no _SEGGER_RTT, keeping the server setting')
                rtt_address = ''

        host = urllib.parse.urlsplit(url).hostname or ''
        do_upload = args.upload if args.upload is not None else host not in LOCAL_HOSTS

        client = MCPClient(url, headers)
        try:
            info = client.initialize().get('serverInfo', {})
            log.inf(f"-- flash-mcp: {info.get('name', 'MCP server')} {info.get('version', '')} "
                    f'at {url}')

            path = str(firmware)
            if do_upload:
                log.inf(f'-- flash-mcp: uploading {firmware.name}')
                path = upload(url, headers, firmware)

            log.inf(f'-- flash-mcp: flashing {firmware}')
            progress = Progress()
            try:
                data, text = client.call_tool('flash', {'file_path': path},
                                              on_progress=progress.update)
            finally:
                progress.end()
            summary = data.get('summary') if isinstance(data, dict) else None
            log.inf(f'-- flash-mcp: {summary or text or "flashed"}')

            if args.reconnect:
                log.inf('-- flash-mcp: reconnecting RTT'
                        + (f' at {rtt_address}' if rtt_address else ''))
                data, text = client.call_tool('reconnect', {'address': rtt_address})
                if not (isinstance(data, dict) and data.get('status') == 'ok'):
                    log.wrn(f'reconnect: {text}')
                if args.wait > 0:
                    data, text = client.call_tool('wait_for_connection', {'timeout': args.wait})
                    if isinstance(data, dict) and data.get('connected'):
                        log.inf(f"-- flash-mcp: RTT connected ({data.get('elapsed', 0):.1f} s)")
                    else:
                        log.die(f'RTT did not connect: {text}')
        except MCPError as e:
            log.die(str(e))
        finally:
            client.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    FlashMCP._add_arguments(parser)
    FlashMCP().do_run(parser.parse_args(), [])
