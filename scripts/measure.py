import json
import os
import random
import re
import shutil
import statistics
import subprocess
import sys
import time

import psutil

KIT = r'C:\sfbench'
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DLL = os.path.join(KIT, 'dll', 'measure', 'spicefast.dll')
LOCAL = os.path.join(KIT, 'local', 'measure')
OUT = os.path.join(KIT, 'results', 'measure')
COMMON = ['-cfgpath', os.path.join(KIT, 'cfg', 'spicetools.xml'), '-url', 'http://127.0.0.1:8083', '-api', '13390',
          '-patchcfgpath', os.path.join(KIT, 'cfg', 'patches.json')]
GAMES = {
    'iidx': {
        'dir': r'D:\Games\Zinrai',
        'flags': ['-wasapishared', '-inputfocus', 'never'],
        'rows': ['monitor', 'logo', 'charts', 'clear', 'waits', 'files', 'fonts', 'outline', 'checks', 'lz', 'serial', 'glyphs',
                 'hooks', 'tsc', 'memcpy', 'hid', 'audio', 'pace', 'asio', 'd3d'],
    },
    'gd': {
        'dir': r'D:\Games\GITADORA',
        'flags': ['-e', 'prop/ea3-config-gf.xml', '-a', 'prop/app-config-jc.xml', '-v', 'prop/avs-config-jc.xml', '-w', '-inputfocus', 'never',
                  '-nicspoof', 'offline', '-icmphook', '-k', os.path.join(KIT, 'addrfix', 'addrfix.dll')],
        'rows': ['logo', 'steps', 'title', 'xml', 'files', 'lz', 'glyphs', 'fonts', 'banks', 'd3d', 'checks', 'serial', 'asio', 'hooks', 'tsc',
                 'memcpy', 'hid'],
    },
}
FINISHED = re.compile(rb'\[spicefast\] \[[0-9.]+s\] boot finished at ([0-9.]+)s')
ENDED = re.compile(rb'\[spicefast\] \[[0-9.]+s\] (boot ended at [0-9.]+s: [^\r\n]*|[^\r\n]*raised error[^\r\n]*|[^\r\n]*showing an error[^\r\n]*)')


def spice_running():
    return [p for p in psutil.process_iter(['name']) if (p.info['name'] or '').lower() in ('spice64.exe', 'spice.exe')]


def stop_all():
    for p in spice_running():
        subprocess.run(['taskkill', '/F', '/T', '/PID', str(p.pid)], capture_output=True)
    end = time.time() + 20
    while spice_running() and time.time() < end:
        time.sleep(0.2)


def boot(game, off, label, limit):
    g = GAMES[game]
    if spice_running():
        raise SystemExit('spice is already running')
    log = os.path.join(g['dir'], 'log.txt')
    if os.path.exists(log):
        os.remove(log)
    env = dict(os.environ)
    env['LOCALAPPDATA'] = LOCAL
    env['SPICEFAST_OFF'] = ','.join(['giveup'] + off)
    args = [os.path.join(g['dir'], 'spice64.exe')] + COMMON + g['flags'] + ['-z', DLL]
    proc = subprocess.Popen(args, cwd=g['dir'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    start = time.time()
    result, reason = None, 'timeout'
    while time.time() - start < limit:
        if proc.poll() is not None:
            reason = 'exited %s' % proc.returncode
            break
        try:
            data = open(log, 'rb').read()
        except OSError:
            data = b''
        m = FINISHED.search(data)
        e = ENDED.search(data)
        if e:
            reason = e.group(1).decode(errors='replace')
            break
        if m:
            result, reason = float(m.group(1)), 'finished'
            break
        time.sleep(0.05)
    time.sleep(4)
    stop_all()
    time.sleep(1)
    dest = os.path.join(OUT, game)
    os.makedirs(dest, exist_ok=True)
    try:
        shutil.copy(log, os.path.join(dest, '%s.txt' % label))
    except OSError:
        pass
    time.sleep(2)
    return result, reason


def record(game, entry):
    with open(os.path.join(OUT, '%s.jsonl' % game), 'a') as f:
        f.write(json.dumps(entry) + '\n')


def run(game, rounds, rows, limit):
    os.makedirs(OUT, exist_ok=True)
    for r in range(rounds):
        order = ['all'] + random.sample(rows, len(rows))
        for row in order:
            off = [] if row == 'all' else GAMES[game]['rows'] if row == 'none' else row.split('+')
            label = '%s-r%d-%s' % (time.strftime('%H%M%S'), r, row.replace('+', '_'))
            t, why = boot(game, off, label, limit)
            entry = {'round': r, 'row': row, 'time': t, 'reason': why, 'label': label}
            record(game, entry)
            print(json.dumps(entry), flush=True)


def summary(game):
    by = {}
    for line in open(os.path.join(OUT, '%s.jsonl' % game)):
        e = json.loads(line)
        by.setdefault(e['row'], []).append(e)
    base = [e['time'] for e in by.get('all', []) if e['time'] is not None]
    b = statistics.median(base) if base else None
    print('%-24s %5s %8s %8s %s' % ('row', 'n', 'median', 'saved', 'times'))
    for row, es in sorted(by.items(), key=lambda kv: kv[0] != 'all'):
        ts = [e['time'] for e in es if e['time'] is not None]
        bad = [e['reason'] for e in es if e['time'] is None]
        med = statistics.median(ts) if ts else None
        saved = med - b if med is not None and b is not None and row != 'all' else None
        print('%-24s %5d %8s %8s %s %s' % (row, len(es), '%.3f' % med if med is not None else '-', '%+.3f' % saved if saved is not None else '',
                                            ' '.join('%.2f' % t for t in sorted(ts)), bad if bad else ''))


if __name__ == '__main__':
    cmd = sys.argv[1]
    game = sys.argv[2]
    if cmd == 'summary':
        summary(game)
    else:
        rounds = int(sys.argv[3])
        rows = sys.argv[4].split(',') if len(sys.argv) > 4 and sys.argv[4] != 'rows' else GAMES[game]['rows']
        limit = float(sys.argv[5]) if len(sys.argv) > 5 else 150
        os.makedirs(os.path.dirname(DLL), exist_ok=True)
        shutil.copy(os.path.join(REPO, 'out', 'spicefast.dll'), DLL)
        if not os.path.exists(os.path.join(LOCAL, 'spicefast')):
            shutil.copytree(os.path.join(os.environ['LOCALAPPDATA'], 'spicefast'), os.path.join(LOCAL, 'spicefast'))
        run(game, rounds, rows, limit)
