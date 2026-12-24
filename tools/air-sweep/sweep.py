#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run air_sweep over .metallib files and keep one JSON line per function.

    sweep.py AIR_SWEEP OUT.jsonl [-c 0|1|u] [-j JOBS] [-t SECONDS] FILE...

A function that crashes the compiler or passes the time limit is recorded and skipped. Functions
already in OUT are not run again, so a stopped sweep continues where it was.
"""
import argparse, concurrent.futures, json, os, struct, subprocess, threading

CHUNK = 40


def count(path):
    with open(path, 'rb') as f:
        head = f.read(88)
        f.seek(struct.unpack_from('<Q', head, 24)[0])
        return struct.unpack('<I', f.read(4))[0]


def chunk(exe, path, mode, first, end, limit):
    out, at = [], first
    while at < end:
        p = subprocess.Popen([exe, '-c', mode, '-f', str(at), path], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, encoding='utf-8', errors='replace')
        late = []
        def expire():
            late.append(1)
            p.kill()
        timer, now, said, started = None, None, [], False
        for line in p.stdout:
            part = line.rstrip('\n').split('\t')
            if part[0] == 'B' and len(part) == 4:
                if int(part[1]) >= end:
                    now = None
                    p.kill()
                    break
                now, said, started = part, [], True
                timer = threading.Timer(limit, expire)
                timer.start()
            elif part[0] == 'R' and now and part[1] == now[1]:
                timer.cancel()
                row = dict(file=os.path.basename(path), index=int(now[1]), type=now[2], name=now[3],
                           mode=mode, status=part[2])
                if len(part) > 3:
                    row.update((k, int(v)) for k, v in (x.split('=') for x in part[3].split()))
                    row['why'] = part[4]
                if said:
                    row['said'] = said[-12:]
                out.append(row)
                at, now = int(part[1]) + 1, None
            elif now:
                said.append(line.rstrip()[:300])
        p.stdout.close()
        code = p.wait()
        if timer:
            timer.cancel()
        if now:
            out.append(dict(file=os.path.basename(path), index=int(now[1]), type=now[2], name=now[3],
                            mode=mode, status='timeout' if late else 'crash', code=code, said=said[-12:]))
            at = int(now[1]) + 1
        elif not started and at < end:
            raise RuntimeError(f'{path}: nothing run from {at}, exit {code}')
    return out


def main():
    a = argparse.ArgumentParser()
    a.add_argument('exe')
    a.add_argument('out')
    a.add_argument('files', nargs='+')
    a.add_argument('-c', default='0', choices=['0', '1', 'u'])
    a.add_argument('-j', type=int, default=max(1, (os.cpu_count() or 2) // 2))
    a.add_argument('-t', type=float, default=30)
    a = a.parse_args()
    a.exe = os.path.abspath(a.exe)
    done = set()
    if os.path.exists(a.out):
        with open(a.out, encoding='utf-8') as f:
            done = {(r['file'], r['index'], r['mode']) for r in map(json.loads, f)}
    work = []
    for path in a.files:
        n = count(path)
        for first in range(0, n, CHUNK):
            end = min(n, first + CHUNK)
            if any((os.path.basename(path), i, a.c) not in done for i in range(first, end)):
                work.append((path, first, end))
    with open(a.out, 'a', encoding='utf-8') as f, concurrent.futures.ThreadPoolExecutor(a.j) as pool:
        jobs = [pool.submit(chunk, a.exe, p, a.c, s, e, a.t) for p, s, e in work]
        for job in concurrent.futures.as_completed(jobs):
            for row in job.result():
                if (row['file'], row['index'], row['mode']) not in done:
                    f.write(json.dumps(row) + '\n')
            f.flush()


if __name__ == '__main__':
    main()
