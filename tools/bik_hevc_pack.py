#!/usr/bin/env python3
"""juiced2-nx: pack Bink 1 (BIKi) movies as RXSFDH01 NAME.bik.hevc for H.265 playback.

Preserves all BIKi headers, offset tables, padding, and audio tracks byte-for-byte;
replaces each frame's video payload with a 10-byte A5 5A C3 tag + zeros (RXSFDH01
segments kind 0/2/1, see sdk/include/rex/filesystem/sfd_hevc.h).

Usage:
  python tools/bik_hevc_pack.py IN.bik OUT.bik.hevc [--fraction 0.22] [--min-kbps 300] [--gop 120]
      [--encoder libx265|hevc_nvenc] [--ffmpeg PATH]
  python tools/bik_hevc_pack.py --check IN.bik OUT.bik.hevc [--psnr-every 30] [--ffmpeg PATH]
"""
import argparse
import os
import shutil
import struct
import subprocess
import tempfile

MAGIC = b'RXSFDH01'
TAG_BYTES = 10
TAG_MAGIC = bytes([0xA5, 0x5A, 0xC3])


def default_ffmpeg():
    for p in (shutil.which('ffmpeg'), r'C:\Program Files\Shotcut\ffmpeg.exe', r'C:\ffmpeg\ffmpeg.exe'):
        if p and os.path.exists(p):
            return p
    return 'ffmpeg'


def make_tag(movie_id, index):
    t = bytearray(TAG_MAGIC)
    for v in (movie_id, index):
        t += bytes([0x80 | ((v >> 14) & 0x7F), 0x80 | ((v >> 7) & 0x7F), 0x80 | (v & 0x7F)])
    t.append(0x80 | (sum(t[3:9]) & 0x7F))
    return bytes(t)


def parse_bink(d):
    if len(d) < 44 or d[:4] != b'BIKi':
        raise SystemExit(f'not a BIKi Bink 1 file (magic={d[:4]!r})')
    magic, sz8, frames, maxf, _, width, height, fps_n, fps_d, vflags, atracks = struct.unpack('<4s10I', d[:44])
    if vflags & 0x100000:
        raise SystemExit('Bink alpha movies are not handled')
    off_pos = 44 + 12 * atracks
    offs_end = off_pos + 4 * (frames + 1)
    if offs_end > len(d):
        raise SystemExit('truncated BIKi offset table')
    offs = struct.unpack(f'<{frames + 1}I', d[off_pos:offs_end])
    vid_ranges = []
    for fi in range(frames):
        f0 = offs[fi] & ~1
        f1 = offs[fi + 1] & ~1
        pos = f0
        for _ in range(atracks):
            if pos + 4 > f1:
                raise SystemExit(f'frame {fi}: truncated audio chunk header')
            asz = struct.unpack('<I', d[pos:pos + 4])[0]
            pos += 4 + asz
        if pos > f1:
            raise SystemExit(f'frame {fi}: audio exceeds frame bounds ({pos} > {f1})')
        vlen = f1 - pos
        if vlen < TAG_BYTES:
            raise SystemExit(f'frame {fi}: video payload too small ({vlen} < {TAG_BYTES})')
        vid_ranges.append((pos, f1))
    fps = fps_n / max(1, fps_d)
    return width, height, fps, vid_ranges


def encode(ffmpeg, src, dst, encoder, bitrate, gop):
    if encoder == 'libx265':
        enc = ['-c:v', 'libx265', '-preset', 'slow', '-b:v', str(bitrate), '-x265-params',
               f'bframes=0:keyint={gop}:min-keyint={gop}:scenecut=0:open-gop=0:repeat-headers=1:aud=1:info=0:'
               f'log-level=error']
    else:
        enc = ['-c:v', 'hevc_nvenc', '-preset', 'p7', '-tune', 'hq', '-rc', 'vbr', '-b:v', str(bitrate), '-maxrate',
               str(bitrate * 2), '-bf', '0', '-g', str(gop), '-forced-idr', '1', '-no-scenecut', '1',
               '-bsf:v', 'hevc_metadata=aud=insert']
    cmd = [ffmpeg, '-hide_banner', '-loglevel', 'error', '-y', '-i', src, '-map', '0:v:0', '-an',
           '-fps_mode', 'passthrough', '-pix_fmt', 'yuv420p', *enc, '-f', 'hevc', dst]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=7200)
    if p.returncode:
        raise SystemExit('ffmpeg failed: ' + p.stderr[-2000:])


def access_units(stream):
    nals = []
    p = stream.find(b'\x00\x00\x01')
    while p >= 0:
        start = p - 1 if p > 0 and stream[p - 1] == 0 else p
        nals.append((start, (stream[p + 3] >> 1) & 0x3F))
        p = stream.find(b'\x00\x00\x01', p + 3)
    aus, cur_start, key = [], None, False
    for start, typ in nals:
        if typ == 35:  # AUD
            if cur_start is not None:
                aus.append((cur_start, start, key))
            cur_start, key = start, False
        if 16 <= typ <= 21:
            key = True
    if cur_start is not None:
        aus.append((cur_start, len(stream), key))
    return [(stream[a:b], k) for a, b, k in aus]


def build(d, vid_ranges, frames, width, height, fps):
    n = len(d)
    segs, stored = [], bytearray()
    cur = 0
    for k, (v0, v1) in enumerate(vid_ranges):
        if v0 > cur:
            segs.append((cur, v0 - cur, 0, 0, len(stored)))
            stored += d[cur:v0]
        segs.append((v0, TAG_BYTES, 2, k, 0))
        if v1 > v0 + TAG_BYTES:
            segs.append((v0 + TAG_BYTES, v1 - (v0 + TAG_BYTES), 1, 0, 0))
        cur = v1
    if cur < n:
        segs.append((cur, n - cur, 0, 0, len(stored)))
        stored += d[cur:n]
    hdr = 96
    npics = len(vid_ranges)
    seg_off = hdr
    stored_off = seg_off + 32 * len(segs)
    pic_off = stored_off + len(stored)
    frame_tab = pic_off + 4 * npics
    data_off = frame_tab + 16 * len(frames)
    out = bytearray()
    out += MAGIC + struct.pack('<IIQQQQIIQIIIIQQ', 1, len(segs), n, seg_off, stored_off, len(stored), npics, 0,
                               pic_off, width, height, len(frames), int(round(fps * 1000)), frame_tab, 0)
    assert len(out) == hdr
    for s in segs:
        out += struct.pack('<QQIIQ', *s)
    out += stored
    out += b''.join(struct.pack('<I', i) for i in range(npics))
    pos = data_off
    for f, key in frames:
        out += struct.pack('<QII', pos, len(f), 1 if key else 0)
        pos += len(f)
    for f, _ in frames:
        out += f
    return bytes(out), segs


def parse_hevc(blob):
    if blob[:8] != MAGIC:
        raise SystemExit('not a .hevc movie')
    (ver, nseg, size, seg_off, stored_off, stored_len, npic, _, pic_off, w, h, nfr, fps, frame_tab,
     _) = struct.unpack('<IIQQQQIIQIIIIQQ', blob[8:96])
    segs = [struct.unpack('<QQIIQ', blob[seg_off + 32 * i:seg_off + 32 * i + 32]) for i in range(nseg)]
    pics = struct.unpack(f'<{npic}I', blob[pic_off:pic_off + 4 * npic])
    frames = []
    for i in range(nfr):
        o, sz, fl = struct.unpack('<QII', blob[frame_tab + 16 * i:frame_tab + 16 * i + 16])
        frames.append((blob[o:o + sz], bool(fl & 1)))
    return dict(size=size, segs=segs, stored=blob[stored_off:stored_off + stored_len], pics=pics, w=w, h=h,
                frames=frames, fps=fps / 1000.0)


def synthesize(o, movie_id=1):
    out = bytearray(o['size'])
    for off, ln, kd, pic, src in o['segs']:
        if kd == 0:
            out[off:off + ln] = o['stored'][src:src + ln]
        elif kd == 2:
            out[off:off + ln] = make_tag(movie_id, o['pics'][pic])[src:src + ln]
    return bytes(out)


def check(args, orig_bytes, width, height, vid_ranges):
    o = parse_hevc(open(args.dst, 'rb').read())
    if o['size'] != len(orig_bytes):
        raise SystemExit(f"size mismatch: {o['size']} != {len(orig_bytes)}")
    if len(o['frames']) != len(vid_ranges):
        raise SystemExit(f"frame count mismatch: {len(o['frames'])} != {len(vid_ranges)}")
    syn = synthesize(o, movie_id=1)
    exp = bytearray(orig_bytes)
    for i, (v0, v1) in enumerate(vid_ranges):
        exp[v0:v0 + TAG_BYTES] = make_tag(1, i)
        if v1 > v0 + TAG_BYTES:
            exp[v0 + TAG_BYTES:v1] = b'\x00' * (v1 - v0 - TAG_BYTES)
    if syn != bytes(exp):
        for k in range(len(syn)):
            if syn[k] != exp[k]:
                raise SystemExit(f'synthesized byte mismatch at offset {k}: {syn[k]:02X} != {exp[k]:02X}')
    with tempfile.TemporaryDirectory() as tmp:
        hevc_path = os.path.join(tmp, 's.hevc')
        with open(hevc_path, 'wb') as f:
            for fr, _ in o['frames']:
                f.write(fr)
        cmd = [args.ffmpeg, '-hide_banner', '-loglevel', 'info', '-r', f'{o["fps"]:.6f}', '-f', 'hevc', '-i', hevc_path,
               '-i', args.src, '-lavfi', '[0:v][1:v]psnr', '-f', 'null', '-']
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
        if r.returncode:
            raise SystemExit('ffmpeg psnr failed: ' + r.stderr[-1000:])
        psnr_line = [ln for ln in r.stderr.splitlines() if 'PSNR ' in ln][-1]
    print(f'CHECK OK {os.path.basename(args.dst)}: {len(orig_bytes)/1e6:.2f} MB -> {os.path.getsize(args.dst)/1e6:.2f} MB, '
          f'{len(vid_ranges)} frames byte-exact tags/headers, {psnr_line.strip()}', flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--fraction', type=float, default=0.22)
    ap.add_argument('--min-kbps', type=int, default=300)
    ap.add_argument('--gop', type=int, default=120)
    ap.add_argument('--encoder', default='libx265', choices=['libx265', 'hevc_nvenc'])
    ap.add_argument('--ffmpeg', default=default_ffmpeg())
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--psnr-every', type=int, default=30)
    a = ap.parse_args()
    d = open(a.src, 'rb').read()
    width, height, fps, vid_ranges = parse_bink(d)
    if a.check:
        check(a, d, width, height, vid_ranges)
        return
    video_bytes = sum(b - p for p, b in vid_ranges)
    seconds = len(vid_ranges) / fps
    bitrate = max(a.min_kbps * 1000, int(video_bytes * 8 / seconds * a.fraction))
    with tempfile.TemporaryDirectory() as tmp:
        h265 = os.path.join(tmp, 'v.hevc')
        encode(a.ffmpeg, a.src, h265, a.encoder, bitrate, a.gop)
        frames = access_units(open(h265, 'rb').read())
    if len(frames) != len(vid_ranges):
        raise SystemExit(f'{len(frames)} H.265 frames for {len(vid_ranges)} Bink frames')
    if not frames[0][1]:
        raise SystemExit('the first H.265 frame is not a keyframe')
    blob, segs = build(d, vid_ranges, frames, width, height, fps)
    os.makedirs(os.path.dirname(os.path.abspath(a.dst)), exist_ok=True)
    part = a.dst + '.part'
    open(part, 'wb').write(blob)
    os.replace(part, a.dst)
    h265_bytes = sum(len(f) for f, _ in frames)
    print(f'{os.path.basename(a.src)}: {width}x{height} {fps:.2f} fps, {len(vid_ranges)} frames, Bink vid '
          f'{video_bytes/1e6:.2f} MB ({video_bytes*8/seconds/1e6:.2f} Mbit/s) -> H.265 {h265_bytes/1e6:.2f} MB '
          f'({h265_bytes*8/seconds/1e6:.2f} Mbit/s, {a.encoder}); {len(d)/1e6:.2f} MB -> {len(blob)/1e6:.2f} MB, '
          f'{len(segs)} segments', flush=True)


if __name__ == '__main__':
    main()
