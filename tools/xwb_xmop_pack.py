#!/usr/bin/env python3
"""juiced2-nx: pack XACT3 wave banks (DNBW .xwb) to RXXMAPK1 (.xmop) Opus stand-ins.

Reads big-endian XACT3 DNBW wave banks (all XMA mono/stereo streams with 2048-byte packets),
decodes XMA entries via ffmpeg (-f xma2), re-encodes as 48 kHz Opus (declared rate=48000,
opus_rate=48000 in .xmop so DecodeXmoFrame skips resampling overhead while XACT keeps the
bank's exact sample rate & loop metadata untouched), and checks all synthesized packet tags.

Sounds whose Opus payload + tables do not shrink under keep-ratio (default 0.92), or where
any packet starting a frame lacks 72 XmoTagBits, stay stored byte-for-byte as original XMA.

Usage:
  python tools/xwb_xmop_pack.py IN.xwb OUT.xmop --bank-id 0 [--bitrate 48000] [--keep-ratio 0.92] [--ffmpeg PATH]
  python tools/xwb_xmop_pack.py --check IN.xwb OUT.xmop
"""
import argparse
import concurrent.futures
import os
import shutil
import struct
import subprocess
import tempfile

PACK_MAGIC = b'RXXMAPK1'
PACKET_BYTES = 2048
PACKET_BITS = PACKET_BYTES * 8
HEADER_BITS = 32
FRAME_HEADER_BITS = 15
MAX_FRAME_LEN = 0x7FFF
XMO_TAG_MAGIC = 0xA55C
XMO_TAG_BITS = 72


def default_ffmpeg():
    for p in (shutil.which('ffmpeg'), r'C:\Program Files\Shotcut\ffmpeg.exe', r'C:\ffmpeg\ffmpeg.exe'):
        if p and os.path.exists(p):
            return p
    return 'ffmpeg'


def get_bit(data, bit_pos):
    return (data[bit_pos >> 3] >> (7 - (bit_pos & 7))) & 1


def xma_walk_packets(xma_bytes):
    """Walk all frames in a single-stream 2048-byte XMA packet buffer, returning (headers_4n, frames[(pos, len, last)]).
    Matches sdk/src/filesystem/xmo.cpp XmoTagBits & PacketMaker::FrameBit exactly."""
    n_pkts = len(xma_bytes) // PACKET_BYTES
    if n_pkts == 0 or len(xma_bytes) % PACKET_BYTES != 0:
        return None, None
    headers = bytearray(n_pkts * 4)
    for p in range(n_pkts):
        headers[p * 4:p * 4 + 4] = xma_bytes[p * PACKET_BYTES:p * PACKET_BYTES + 4]

    def read_bits(pk, bit_in_pkt, count):
        val = 0
        cur_pk = pk
        b = bit_in_pkt
        for _ in range(count):
            while b >= PACKET_BITS:
                b -= PACKET_BITS
                skip = headers[cur_pk * 4 + 3] if cur_pk < n_pkts else 0
                cur_pk += (0 if skip == 0xFF else skip) + 1
                b += HEADER_BITS
                if cur_pk >= n_pkts:
                    return None, cur_pk, b
            val = (val << 1) | get_bit(xma_bytes, cur_pk * PACKET_BITS + b)
            b += 1
        return val, cur_pk, b

    def advance_bits(pk, bit_in_pkt, count):
        cur_pk = pk
        b = bit_in_pkt + count
        while b >= PACKET_BITS:
            b -= PACKET_BITS
            skip = headers[cur_pk * 4 + 3] if cur_pk < n_pkts else 0
            cur_pk += (0 if skip == 0xFF else skip) + 1
            b += HEADER_BITS
        return cur_pk, b

    frames = []
    # Walk packet chains via first_frame_bit_off in packets (matching XMA stream ordering).
    pk = 0
    while pk < n_pkts:
        hdr = headers[pk * 4:pk * 4 + 4]
        if hdr[3] == 0xFF:
            pk += 1
            continue
        first = (((hdr[0] & 3) << 13) | (hdr[1] << 5) | (hdr[2] >> 3)) + HEADER_BITS
        if first >= PACKET_BITS:
            pk += 1
            continue
        b = first
        cur_pk = pk
        # If previous frame already crossed past this offset in cur_pk, skip duplicate start.
        abs_bit = cur_pk * PACKET_BITS + b
        if frames and abs_bit <= frames[-1][0]:
            pk += 1
            continue
        while cur_pk < n_pkts:
            abs_pos = cur_pk * PACKET_BITS + b
            if cur_pk * PACKET_BITS + PACKET_BITS - b < FRAME_HEADER_BITS:
                break
            flen, end_pk, end_b = read_bits(cur_pk, b, FRAME_HEADER_BITS)
            if flen is None or flen <= FRAME_HEADER_BITS or flen >= MAX_FRAME_LEN:
                break
            last_pk, last_b = advance_bits(cur_pk, b, flen - 1)
            if last_pk >= n_pkts:
                break
            last = get_bit(xma_bytes, last_pk * PACKET_BITS + last_b)
            if frames and abs_pos <= frames[-1][0]:
                return None, None
            frames.append((abs_pos, flen, last))
            next_pk, next_b = advance_bits(last_pk, last_b, 1)
            if not last:
                # Chain ended inside next_pk (or before); next packet picks up if skip!=0xFF.
                pk = max(pk + 1, next_pk if next_b > HEADER_BITS else next_pk)
                # Actually if next_b is inside same cur_pk or last_pk, advance to last_pk + 1
                pk = last_pk + 1
                break
            cur_pk, b = next_pk, next_b
        else:
            break
        if cur_pk >= n_pkts:
            break
    if not frames:
        return None, None
    # Verify XmoTagBits >= 72 on every packet where at least one frame starts (xmo.cpp rule).
    pkt_starts = [False] * n_pkts
    for pos, _, _ in frames:
        pkt_starts[pos // PACKET_BITS] = True
    # Synthesize and check using the exact PacketMaker + XmoTagBits rules
    synth = synthesize_packets_for_sound(0x12345678, n_pkts, bytes(headers), frames)
    for p in range(n_pkts):
        if pkt_starts[p]:
            ok, tid, tidx = read_tag_bits(synth[p * PACKET_BYTES:(p + 1) * PACKET_BYTES])
            if not ok or tid != 0x12345678 or tidx != p:
                return None, None
    return bytes(headers), frames


def xmo_tag_bits(pkt):
    if pkt[3] == 0xFF:
        return []
    first = (((pkt[0] & 3) << 13) | (pkt[1] << 5) | (pkt[2] >> 3)) + HEADER_BITS
    bits = []
    off = first
    while off < PACKET_BITS and len(bits) < XMO_TAG_BITS:
        if PACKET_BITS - off < FRAME_HEADER_BITS:
            break
        flen = 0
        for k in range(FRAME_HEADER_BITS):
            flen = (flen << 1) | get_bit(pkt, off + k)
        if flen == 0 or flen == MAX_FRAME_LEN:
            break
        end = min(off + flen - 1, PACKET_BITS)
        for b in range(off + FRAME_HEADER_BITS, end):
            bits.append(b)
            if len(bits) >= XMO_TAG_BITS:
                break
        if off + flen > PACKET_BITS:
            break
        last = get_bit(pkt, off + flen - 1)
        off += flen
        if not last:
            break
    b = HEADER_BITS + FRAME_HEADER_BITS
    limit = min(first, PACKET_BITS)
    while b + 1 < limit and len(bits) < XMO_TAG_BITS:
        bits.append(b)
        b += 1
    return bits


def read_tag_bits(pkt):
    bits = xmo_tag_bits(pkt)
    if len(bits) < XMO_TAG_BITS:
        return False, 0, 0
    magic = 0
    for k in range(16):
        magic = (magic << 1) | get_bit(pkt, bits[k])
    if magic != XMO_TAG_MAGIC:
        return False, 0, 0
    sid = 0
    for k in range(16, 48):
        sid = (sid << 1) | get_bit(pkt, bits[k])
    pidx = 0
    for k in range(48, 72):
        pidx = (pidx << 1) | get_bit(pkt, bits[k])
    return True, sid, pidx


def synthesize_packets_for_sound(sound_id, n_pkts, headers, frames):
    import bisect
    pos_list = [f[0] for f in frames]
    out = bytearray(n_pkts * PACKET_BYTES)

    def frame_bit(pos, j):
        pk = pos // PACKET_BITS
        b = (pos % PACKET_BITS) + j
        while b >= PACKET_BITS:
            b -= PACKET_BITS
            skip = headers[pk * 4 + 3] if pk < n_pkts else 0
            pk += (0 if skip == 0xFF else skip) + 1
            b += HEADER_BITS
        return pk, b

    for p in range(n_pkts):
        pkt = bytearray(PACKET_BYTES)
        pkt[:4] = headers[p * 4:p * 4 + 4]
        from_bit = (p - 2) * PACKET_BITS if p >= 2 else 0
        to_bit = (p + 1) * PACKET_BITS
        idx = bisect.bisect_left(pos_list, from_bit)
        starts = False
        while idx < len(frames) and frames[idx][0] < to_bit:
            fpos, flen, flast = frames[idx]
            for k in range(FRAME_HEADER_BITS):
                if (flen >> (FRAME_HEADER_BITS - 1 - k)) & 1:
                    pk, b = frame_bit(fpos, k)
                    if pk == p:
                        pkt[b >> 3] |= 0x80 >> (b & 7)
            if flast:
                pk, b = frame_bit(fpos, flen - 1)
                if pk == p:
                    pkt[b >> 3] |= 0x80 >> (b & 7)
            if fpos >= p * PACKET_BITS:
                starts = True
            idx += 1
        if starts:
            bits = xmo_tag_bits(pkt)
            if len(bits) >= XMO_TAG_BITS:
                for k in range(XMO_TAG_BITS):
                    if k < 16:
                        bit = (XMO_TAG_MAGIC >> (15 - k)) & 1
                    elif k < 48:
                        bit = (sound_id >> (47 - k)) & 1
                    else:
                        bit = (p >> (71 - k)) & 1
                    if bit:
                        b = bits[k]
                        pkt[b >> 3] |= 0x80 >> (b & 7)
        out[p * PACKET_BYTES:(p + 1) * PACKET_BYTES] = pkt
    return bytes(out)


def parse_ogg_opus(ogg_bytes):
    pos = 0
    n = len(ogg_bytes)
    pre_skip = 0
    packets = []
    cur_pkt = bytearray()
    page_idx = 0
    while pos + 27 <= n:
        if ogg_bytes[pos:pos + 4] != b'OggS':
            raise ValueError('invalid OggS page')
        nseg = ogg_bytes[pos + 26]
        segs = ogg_bytes[pos + 27:pos + 27 + nseg]
        body_off = pos + 27 + nseg
        body_len = sum(segs)
        p = body_off
        for sl in segs:
            cur_pkt += ogg_bytes[p:p + sl]
            p += sl
            if sl < 255:
                pkt = bytes(cur_pkt)
                cur_pkt.clear()
                if page_idx == 0 and pkt.startswith(b'OpusHead'):
                    pre_skip = struct.unpack('<H', pkt[10:12])[0]
                elif page_idx == 1 and pkt.startswith(b'OpusTags'):
                    pass
                else:
                    if len(pkt) > 65535:
                        raise ValueError('Opus packet > 65535 bytes')
                    packets.append(pkt)
        pos = body_off + body_len
        page_idx += 1
    return pre_skip, packets


def make_riff_xma2(ch, rate, n_frames, xma_bytes):
    samples = n_frames * 512
    mask = 4 if ch == 1 else 3
    fmt = struct.pack('<HHIIHHH', 0x166, ch, rate, max(1, (len(xma_bytes) * rate) // max(1, samples)), ch * 2, 16, 34)
    fmt += struct.pack('<HIIIIIIIBBH', 1, mask, samples, 65536, 0, samples, 0, 0, 0, 4, max(1, len(xma_bytes) // 65536))
    return b'RIFF' + struct.pack('<I', 4 + 8 + len(fmt) + 8 + len(xma_bytes)) + b'WAVE' + b'fmt ' + struct.pack('<I', len(fmt)) + fmt + b'data' + struct.pack('<I', len(xma_bytes)) + xma_bytes


def convert_sound(args):
    idx, sound_id, ch, orig_rate, play_off, xma_bytes, ffmpeg, bitrate, keep_ratio = args
    headers, frames = xma_walk_packets(xma_bytes)
    if headers is None:
        return idx, None
    riff = make_riff_xma2(ch, orig_rate, len(frames), xma_bytes)
    with tempfile.NamedTemporaryFile(suffix='.xma', delete=False) as tf:
        tf.write(riff)
        tmp_xma = tf.name
    try:
        r1 = subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y', '-i', tmp_xma,
                             '-f', 'f32le', '-acodec', 'pcm_f32le', '-ac', str(ch), '-'],
                            capture_output=True, timeout=120)
        if r1.returncode != 0 or len(r1.stdout) == 0:
            return idx, None
        pcm = r1.stdout
        # Pad with zero samples to frame_count * 512 + one extra Opus frame so trailing frame is complete
        need_samples = len(frames) * 512 + 960
        need_bytes = need_samples * ch * 4
        if len(pcm) < need_bytes:
            pcm = pcm + bytes(need_bytes - len(pcm))
        # Scale target bitrate if orig_rate differs from 48000 since we pack 1:1 samples as 48 kHz Opus
        enc_bps = max(16000, int(round(bitrate * (48000.0 / max(8000, orig_rate)))))
        r2 = subprocess.run([ffmpeg, '-hide_banner', '-loglevel', 'error', '-y',
                             '-f', 'f32le', '-ar', '48000', '-ac', str(ch), '-i', '-',
                             '-c:a', 'libopus', '-b:a', str(enc_bps), '-vbr', 'on',
                             '-application', 'audio', '-frame_duration', '20', '-compression_level', '10',
                             '-f', 'ogg', '-'],
                            input=pcm, capture_output=True, timeout=120)
        if r2.returncode != 0 or not r2.stdout:
            return idx, None
        pre_skip, opus_pkts = parse_ogg_opus(r2.stdout)
    finally:
        if os.path.exists(tmp_xma):
            os.unlink(tmp_xma)

    # Check if enough Opus samples were coded for all frames
    total_opus_samples = len(opus_pkts) * 960 - pre_skip
    if total_opus_samples < len(frames) * 512:
        return idx, None

    n_pkts = len(xma_bytes) // PACKET_BYTES
    opus_blob = b''.join(opus_pkts)
    xmop_cost = 64 + len(headers) + len(frames) * 8 + len(opus_pkts) * 2 + len(opus_blob)
    if xmop_cost >= len(xma_bytes) * keep_ratio:
        return idx, None

    return idx, dict(
        id=sound_id,
        packets=n_pkts,
        frames=frames,
        rate=48000,
        opus_rate=48000,
        channels=ch,
        pre_skip=pre_skip,
        headers=headers,
        opus_pkts=opus_pkts,
        opus_blob=opus_blob,
    )


def parse_xwb(d):
    if d[:4] != b'DNBW':
        raise SystemExit('not a DNBW wave bank')
    ver, hver = struct.unpack('>II', d[4:12])
    if ver < 42:
        raise SystemExit(f'unsupported XWB version {ver}')
    bank_off, bank_len, meta_off, meta_len, _, _, _, _, data_off, data_len = struct.unpack('>10I', d[12:52])
    flags, n_entries = struct.unpack('>II', d[bank_off:bank_off + 8])
    if flags & 2:
        raise SystemExit('compact XWB not supported')
    stride = meta_len // n_entries
    entries = []
    for i in range(n_entries):
        fd, fmt, po, pl, lo, ll = struct.unpack('>6I', d[meta_off + i * stride:meta_off + i * stride + 24])
        tag = fmt & 3
        ch = (fmt >> 2) & 7
        rate = (fmt >> 5) & 0x3FFFF
        entries.append((i, tag, ch, rate, po, pl))
    return data_off, data_len, entries


def build_xmop(d, data_off, entries, converted):
    n = len(d)
    # Sort converted play regions in file offset order
    conv_sorted = sorted(
        [(data_off + po, data_off + po + pl, snd_idx, converted[idx])
         for snd_idx, (idx, _, _, _, po, pl) in enumerate(
             sorted([e for e in entries if e[0] in converted], key=lambda x: x[4]))],
        key=lambda x: x[0]
    )
    # Wait: preserve exact order for sound table! Build file ranges mapped to sound table index.
    snd_list = []
    sound_index_for_entry = {}
    for e in sorted(entries, key=lambda x: x[4]):
        idx = e[0]
        if idx in converted:
            sound_index_for_entry[idx] = len(snd_list)
            snd_list.append(converted[idx])

    regions = []
    for e in entries:
        idx, _, _, _, po, pl = e
        if idx in converted:
            regions.append((data_off + po, data_off + po + pl, sound_index_for_entry[idx]))
    regions.sort()
    for a, b in zip(regions, regions[1:]):
        if a[1] > b[0]:
            raise SystemExit(f'overlapping play regions {a} vs {b}')

    segs, stored = [], bytearray()
    cur = 0
    for f0, f1, s_idx in regions:
        if f0 > cur:
            segs.append((cur, f0 - cur, 0, 0, len(stored)))
            stored += d[cur:f0]
        segs.append((f0, f1 - f0, 2, s_idx, 0))
        cur = f1
    if cur < n:
        segs.append((cur, n - cur, 0, 0, len(stored)))
        stored += d[cur:n]

    hdr_sz = 64
    seg_off = hdr_sz
    stored_off = seg_off + 32 * len(segs)
    sounds_off = stored_off + len(stored)
    tables_pos = sounds_off + 64 * len(snd_list)

    sound_tables = bytearray()
    sound_records = bytearray()
    pos = tables_pos
    for s in snd_list:
        h_off = pos
        pos += len(s['headers'])
        ft_off = pos
        pos += len(s['frames']) * 8
        op_off = pos
        pos += len(s['opus_pkts']) * 2 + len(s['opus_blob'])

        sound_records += struct.pack('<IIIIHHIIIQQQQ',
                                     s['id'], s['packets'], len(s['frames']), s['rate'],
                                     s['channels'], s['pre_skip'], len(s['opus_pkts']), s['opus_rate'], 0,
                                     h_off, ft_off, op_off, 0)
        sound_tables += s['headers']
        for fpos, flen, flast in s['frames']:
            sound_tables += struct.pack('<IHBB', fpos, flen, flast, 0)
        for p in s['opus_pkts']:
            sound_tables += struct.pack('<H', len(p))
        sound_tables += s['opus_blob']

    out = bytearray()
    out += PACK_MAGIC + struct.pack('<IIQQQQIIQ', 1, len(segs), n, seg_off, stored_off, len(stored),
                                    len(snd_list), 0, sounds_off)
    assert len(out) == 64
    for s in segs:
        out += struct.pack('<QQIIQ', *s)
    out += stored
    out += sound_records
    out += sound_tables
    return bytes(out), snd_list


def check_xmop(xwb_bytes, xmop_bytes):
    if xmop_bytes[:8] != PACK_MAGIC:
        raise SystemExit('not an RXXMAPK1 file')
    ver, nseg, size, seg_off, stored_off, stored_len, nsnd, _, sounds_off = struct.unpack('<IIQQQQIIQ', xmop_bytes[8:64])
    if ver != 1 or size != len(xwb_bytes):
        raise SystemExit(f'header mismatch: ver={ver} size={size} vs {len(xwb_bytes)}')
    segs = [struct.unpack('<QQIIQ', xmop_bytes[seg_off + 32 * i:seg_off + 32 * i + 32]) for i in range(nseg)]
    sounds = []
    for i in range(nsnd):
        o = sounds_off + 64 * i
        sid, pkts, nfr, rate, ch, pre, nop, orate, _, ho, fto, opo, _ = struct.unpack('<IIIIHHIIIQQQQ', xmop_bytes[o:o + 64])
        headers = xmop_bytes[ho:ho + pkts * 4]
        frames = [struct.unpack('<IHB', xmop_bytes[fto + 8 * j:fto + 8 * j + 7]) for j in range(nfr)]
        sounds.append((sid, pkts, headers, frames))

    expect = 0
    for off, ln, kd, s_idx, src in segs:
        if off != expect or ln == 0:
            raise SystemExit(f'segment gap at {off} != {expect}')
        if kd == 0:
            if xmop_bytes[stored_off + src:stored_off + src + ln] != xwb_bytes[off:off + ln]:
                raise SystemExit(f'stored bytes mismatch at {off}')
        elif kd == 2:
            sid, pkts, headers, frames = sounds[s_idx]
            if ln != pkts * PACKET_BYTES:
                raise SystemExit(f'sound {sid:08X} size mismatch')
            synth = synthesize_packets_for_sound(sid, pkts, headers, frames)
            # Re-verify every packet where a frame starts reads back exact (sid, pkt_idx)
            pkt_starts = [False] * pkts
            for pos, _, _ in frames:
                pkt_starts[pos // PACKET_BITS] = True
            for p in range(pkts):
                if pkt_starts[p]:
                    ok, r_sid, r_idx = read_tag_bits(synth[p * PACKET_BYTES:(p + 1) * PACKET_BYTES])
                    if not ok or r_sid != sid or r_idx != p:
                        raise SystemExit(f'sound {sid:08X} pkt {p}: tag check failed ({ok}, {r_sid:08X}, {r_idx})')
        else:
            raise SystemExit(f'unexpected segment kind {kd}')
        expect += ln
    if expect != size:
        raise SystemExit(f'segments end at {expect} != {size}')
    print(f'CHECK OK: {nsnd} sounds in Opus, {nseg} segments, {len(xwb_bytes)/1e6:.2f} MB -> {len(xmop_bytes)/1e6:.2f} MB '
          f'({100*len(xmop_bytes)/len(xwb_bytes):.1f}%)', flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('src')
    ap.add_argument('dst')
    ap.add_argument('--bank-id', type=int, default=0)
    ap.add_argument('--bitrate', type=int, default=48000)
    ap.add_argument('--keep-ratio', type=float, default=0.92)
    ap.add_argument('--jobs', type=int, default=12)
    ap.add_argument('--ffmpeg', default=default_ffmpeg())
    ap.add_argument('--check', action='store_true')
    a = ap.parse_args()

    d = open(a.src, 'rb').read()
    if a.check:
        check_xmop(d, open(a.dst, 'rb').read())
        return
    data_off, data_len, entries = parse_xwb(d)
    jobs = []
    for idx, tag, ch, rate, po, pl in entries:
        if tag != 1 or ch not in (1, 2) or pl < PACKET_BYTES or (pl % PACKET_BYTES) != 0:
            continue
        sid = 0x4A000000 | ((a.bank_id & 0xFFF) << 12) | (idx & 0xFFF)
        xma_bytes = d[data_off + po:data_off + po + pl]
        jobs.append((idx, sid, ch, rate, po, xma_bytes, a.ffmpeg, a.bitrate, a.keep_ratio))

    converted = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as ex:
        for idx, res in ex.map(convert_sound, jobs):
            if res is not None:
                converted[idx] = res

    blob, snd_list = build_xmop(d, data_off, entries, converted)
    os.makedirs(os.path.dirname(os.path.abspath(a.dst)), exist_ok=True)
    part = a.dst + '.part'
    open(part, 'wb').write(blob)
    os.replace(part, a.dst)
    print(f'{os.path.basename(a.src)}: {len(snd_list)}/{len(entries)} entries to Opus ({a.bitrate//1000} kbps), '
          f'{len(d)/1e6:.2f} MB -> {len(blob)/1e6:.2f} MB ({100*len(blob)/len(d):.1f}%)', flush=True)


if __name__ == '__main__':
    main()
