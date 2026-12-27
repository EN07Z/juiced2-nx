#!/usr/bin/env python3
"""juiced2-nx: pack a copy of Juiced 2 (545107D5) with H.265 movies, Opus XMA (.xmop), and LZ4 blocks.

Never modifies --src; refuses symlink/junction sources or packing in place. Unchanged files are
hardlinked (when on the same volume) or copied into --dst so --dst is directly runnable by PC
and Switch builds.

Usage:
  python tools/pack_game_root.py C:/.../juiced2/game C:/.../juiced2/game_packed [--reuse]
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ZXCB = os.path.join(ROOT, 'out', 'zxcb_pack.exe')
BIK_PACK = os.path.join(ROOT, 'tools', 'bik_hevc_pack.py')
XWB_PACK = os.path.join(ROOT, 'tools', 'xwb_xmop_pack.py')

LZ4_EXTS = {'.bdl', '.zdf', '.dlt', '.bol', '.cld', '.shi', '.fxl', '.fxltex', '.btf', '.o'}
MIN_PACK_SIZE = 65536


def link_or_copy(src, dst):
    if os.path.exists(dst):
        return
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def is_link_tree(p):
    cur = os.path.abspath(p)
    while True:
        if os.path.islink(cur):
            return True
        parent = os.path.dirname(cur)
        if parent == cur:
            return False
        cur = parent


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--reuse', action='store_true', help='keep existing stand-ins in dst')
    ap.add_argument('--bitrate', type=int, default=48000)
    ap.add_argument('--check', action='store_true', help='run --check on generated .xmop files')
    a = ap.parse_args()

    src = os.path.abspath(a.src)
    dst = os.path.abspath(a.dst)
    if src == dst or is_link_tree(src):
        raise SystemExit('refusing to pack in place or from a symlinked folder')
    if not os.path.exists(ZXCB):
        raise SystemExit(f'missing {ZXCB}: compile tools/zxcb_pack.cpp first')

    env = os.environ.copy()
    msys_bin = os.path.join(os.path.expanduser('~'), 'msys64', 'ucrt64', 'bin')
    if os.path.isdir(msys_bin):
        env['PATH'] = msys_bin + os.pathsep + env.get('PATH', '')

    all_files = []
    for r, _, fs in os.walk(src):
        for fn in sorted(fs):
            sp = os.path.join(r, fn)
            rel = os.path.relpath(sp, src).replace('\\', '/')
            if rel.startswith('$SystemUpdate/') or fn.lower().endswith('.iso'):
                continue
            all_files.append((rel, sp, os.path.getsize(sp)))

    totals = {
        'bik': [0, 0, 0],
        'xwb': [0, 0, 0],
        'lz4': [0, 0, 0],
        'asis': [0, 0, 0],
    }

    xwb_idx = 0
    for rel, sp, sz in all_files:
        dp = os.path.join(dst, rel.replace('/', os.sep))
        os.makedirs(os.path.dirname(dp), exist_ok=True)
        low = rel.lower()
        ext = os.path.splitext(low)[1]

        if low.startswith('movies/') and ext == '.bik':
            out_lz4b = dp + '.hevc.lz4b'
            if not (a.reuse and os.path.exists(out_lz4b)):
                tmp_hevc = dp + '.hevc'
                subprocess.run([sys.executable, BIK_PACK, sp, tmp_hevc, '--min-kbps', '500'], check=True, env=env)
                subprocess.run([ZXCB, tmp_hevc, out_lz4b], check=True, env=env)
                os.remove(tmp_hevc)
            if os.path.exists(dp):
                os.remove(dp)
            totals['bik'][0] += 1
            totals['bik'][1] += sz
            totals['bik'][2] += os.path.getsize(out_lz4b)
        elif ext == '.xwb':
            bid = xwb_idx
            xwb_idx += 1
            out_xmop = dp + '.xmop'
            if not (a.reuse and os.path.exists(out_xmop)):
                subprocess.run([sys.executable, XWB_PACK, sp, out_xmop, '--bank-id', str(bid),
                                '--bitrate', str(a.bitrate)], check=True, env=env)
                if a.check:
                    subprocess.run([sys.executable, XWB_PACK, '--check', sp, out_xmop], check=True, env=env)
            # If no entries converted (0 bytes saved), drop .xmop and keep plain
            out_sz = os.path.getsize(out_xmop)
            if out_sz >= sz:
                os.remove(out_xmop)
                link_or_copy(sp, dp)
                totals['xwb'][0] += 1
                totals['xwb'][1] += sz
                totals['xwb'][2] += sz
            else:
                if os.path.exists(dp):
                    os.remove(dp)
                totals['xwb'][0] += 1
                totals['xwb'][1] += sz
                totals['xwb'][2] += out_sz
        elif ext in LZ4_EXTS and sz >= MIN_PACK_SIZE:
            out_lz4b = dp + '.lz4b'
            if not (a.reuse and os.path.exists(out_lz4b)):
                subprocess.run([ZXCB, sp, out_lz4b, '9', '256', '--lz4'], check=True, env=env,
                               stdout=subprocess.DEVNULL)
            out_sz = os.path.getsize(out_lz4b)
            if out_sz >= int(sz * 0.95):
                os.remove(out_lz4b)
                link_or_copy(sp, dp)
                totals['asis'][0] += 1
                totals['asis'][1] += sz
                totals['asis'][2] += sz
            else:
                if os.path.exists(dp):
                    os.remove(dp)
                totals['lz4'][0] += 1
                totals['lz4'][1] += sz
                totals['lz4'][2] += out_sz
        else:
            link_or_copy(sp, dp)
            totals['asis'][0] += 1
            totals['asis'][1] += sz
            totals['asis'][2] += sz

    b_tot = sum(v[1] for v in totals.values())
    a_tot = sum(v[2] for v in totals.values())
    print('\n=== Pack Summary ===', flush=True)
    for k, (cnt, b, af) in totals.items():
        print(f'  {k:5s}: {cnt:4d} files, {b/1e6:8.2f} MB -> {af/1e6:8.2f} MB ({100*af/max(1,b):5.1f}%)', flush=True)
    print(f'  TOTAL: {b_tot/1e6:8.2f} MB ({b_tot/1048576:.2f} MiB) -> {a_tot/1e6:8.2f} MB ({a_tot/1048576:.2f} MiB) '
          f'({100*a_tot/max(1,b_tot):.1f}%, saved {(b_tot-a_tot)/1e6:.2f} MB)', flush=True)


if __name__ == '__main__':
    main()
