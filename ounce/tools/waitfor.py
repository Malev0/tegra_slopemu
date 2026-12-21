"""Wait for a condition instead of sleeping a fixed time.

  waitfor.py log REGEX [--count N] [--cap SECS] [--from-end]
      Poll logs/mesosphere-virt.log (UTF-16LE) until REGEX matched N times
      (counting only new lines with --from-end). Resumes a paused VM.
  waitfor.py sync ID[,ID...] [--min V] [--stable SECS] [--cap SECS]
      Poll syncpoints until every one is >= --min, or (with --stable) until
      none has changed for SECS seconds. Prints the values.
  waitfor.py file PATH REGEX [--count N] [--cap SECS]
      Poll a text file (e.g. gdb output) until REGEX matched N times.

Exit status 0 when the condition is met, 1 on the safety cap.
"""
import argparse
import os
import re
import socket
import json
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
LOG = os.path.join(HERE, '..', 'logs', 'mesosphere-virt.log')


class Qmp:
    def __init__(self, timeout):
        port = int(os.environ.get('QMP_PORT', '4444'))
        self.s = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        try:
            self.f = self.s.makefile('rwb')
        except BaseException:
            self.s.close()
            raise
        try:
            self._read()
            self.cmd('qmp_capabilities')
        except BaseException:
            self.close()
            raise

    def close(self):
        try:
            self.f.close()
        finally:
            self.s.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def _read(self):
        while True:
            line = self.f.readline()
            if not line:
                raise RuntimeError('QMP closed')
            msg = json.loads(line)
            if 'event' not in msg:
                return msg

    def cmd(self, name, **args):
        self.f.write(json.dumps({'execute': name, 'arguments': args}).encode() + b'\n')
        self.f.flush()
        return self._read()

    def hmp(self, line):
        return self.cmd('human-monitor-command', **{'command-line': line}).get('return', '')

    def resume_if_paused(self):
        st = self.cmd('query-status').get('return', {})
        if st.get('status') == 'paused':
            self.cmd('cont')

    def syncpt(self, i):
        out = self.hmp('xp /1wx 0x%x' % (0x60000000 + i * 0x10000))
        m = re.search(r':\s*(0x[0-9a-fA-F]+)', out)
        return int(m.group(1), 16) if m else None


def read_log(path):
    try:
        with open(path, 'rb') as f:
            data = f.read()
    except OSError:
        return ''
    if data[:2] in (b'\xff\xfe', b'\xfe\xff') or (len(data) > 1 and data[1:2] == b'\0'):
        return data.decode('utf-16', errors='replace')
    return data.decode('utf-8', errors='replace')


def wait_text(path, regex, count, cap, from_end, poll, qmp_resume):
    rx = re.compile(regex, re.MULTILINE)
    start = len(read_log(path)) if from_end else 0
    t0 = time.monotonic()
    deadline = t0 + cap
    while time.monotonic() < deadline:
        text = read_log(path)[start:]
        hits = rx.findall(text)
        if len(hits) >= count:
            lines = [line for line in text.splitlines() if rx.search(line)]
            last = lines[-1] if lines else str(hits[-1])
            print('met after %.0fs: %s' % (time.monotonic() - t0, last.strip()[:200]))
            return 0
        remaining = deadline - time.monotonic()
        if qmp_resume and remaining > 0:
            try:
                with Qmp(min(1, remaining)) as q:
                    q.resume_if_paused()
            except (OSError, RuntimeError):
                pass
        time.sleep(max(0, min(poll, deadline - time.monotonic())))
    print('cap %ds reached (%d/%d matches)' % (cap, len(rx.findall(read_log(path)[start:])), count))
    return 1


def wait_sync(ids, vmin, stable, cap, poll):
    t0 = time.monotonic()
    deadline = t0 + cap
    last = None
    changed = t0
    monitor_error = None
    while (remaining := deadline - time.monotonic()) > 0:
        try:
            # QEMU accepts one QMP client on this socket. Leave room for
            # snapshots, screenshots and interactive monitor commands.
            with Qmp(min(1, remaining)) as q:
                q.resume_if_paused()
                vals = [q.syncpt(i) for i in ids]
        except (OSError, RuntimeError) as exc:
            monitor_error = exc
            changed = time.monotonic()
        else:
            monitor_error = None
            now = time.monotonic()
            if vals != last:
                last, changed = vals, now
            if all(v is not None for v in vals):
                if vmin is not None and all(v >= vmin for v in vals):
                    break
                if stable and now - changed >= stable:
                    break
            else:
                changed = now
        time.sleep(max(0, min(poll, deadline - time.monotonic())))
    else:
        print('cap %ds reached' % cap)
        if monitor_error:
            print('QMP: %s' % monitor_error)
        print(' '.join('%d=%s' % (i, '?' if v is None else '%#x' % v)
                       for i, v in zip(ids, last or [])))
        return 1
    print('after %.0fs: ' % (time.monotonic() - t0) + ' '.join('%d=%#x' % (i, v or 0) for i, v in zip(ids, last)))
    return 0


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest='mode', required=True)
    a = sub.add_parser('log')
    a.add_argument('regex')
    a.add_argument('--count', type=int, default=1)
    a.add_argument('--cap', type=float, default=600)
    a.add_argument('--from-end', action='store_true')
    a.add_argument('--no-resume', action='store_true')
    b = sub.add_parser('sync')
    b.add_argument('ids')
    b.add_argument('--min', type=lambda x: int(x, 0))
    b.add_argument('--stable', type=float)
    b.add_argument('--cap', type=float, default=120)
    c = sub.add_parser('file')
    c.add_argument('path')
    c.add_argument('regex')
    c.add_argument('--count', type=int, default=1)
    c.add_argument('--cap', type=float, default=120)
    args = ap.parse_args()
    if args.mode == 'log':
        return wait_text(LOG, args.regex, args.count, args.cap, args.from_end, 2, not args.no_resume)
    if args.mode == 'file':
        return wait_text(args.path, args.regex, args.count, args.cap, False, 0.5, False)
    return wait_sync([int(x, 0) for x in args.ids.split(',')], args.min, args.stable, args.cap, 0.5)


if __name__ == '__main__':
    sys.exit(main())
