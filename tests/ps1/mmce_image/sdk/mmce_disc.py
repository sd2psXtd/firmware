#!/usr/bin/env python3
"""Single-file disc image (.mmcd) tool, format in doc/ps1-mmce-image.md.

  mmce_disc.py pack GAME.cue [-o GAME.mmcd]   CUE + BIN files (+ .lsd/.sbi beside the CUE)
  mmce_disc.py unpack GAME.mmcd -o DIR        the original CUE/BIN (+ SBI/LSD) byte for byte
  mmce_disc.py verify GAME.mmcd               header, tables, directory, blobs, source hashes
  mmce_disc.py info GAME.mmcd
  mmce_disc.py put GAME.mmcd TAG FILE         add or replace a blob (append + A/B directory)
  mmce_disc.py get GAME.mmcd TAG FILE
  mmce_disc.py compact GAME.mmcd [-o OUT]       drop the space of replaced blobs

The CUE subset and the LBA mapping (LBA 0 is MSF 00:02:00, see
doc/ps1-mmce-disc.md): PREGAP sectors are inserted right before their
track's INDEX 01 and stored as zero bytes.
"""
import argparse
import hashlib
import os
import pathlib
import re
import struct
import sys
import zlib

MAGIC = b'MMCEDISC'
VERSION = 1
DATA_OFFSET = 0x4000
TRACKS_AT, SUBQ_AT, DIR_A, DIR_B = 0x200, 0xa00, 0x2000, 0x3000
MAX_TRACKS, MAX_SUBQ, MAX_BLOBS = 99, 256, 255
ALIGN = 4096
TYPES = {'MODE1/2048': (1, 2048), 'MODE1/2352': (1, 2352), 'MODE2/2352': (2, 2352), 'AUDIO': (0, 2352)}
IGNORED = ('REM', 'CATALOG', 'TITLE', 'PERFORMER', 'SONGWRITER', 'ISRC', 'CDTEXTFILE')
FLAG_BITS = {'PRE': 1, 'DCP': 2, '4CH': 8}


class DiscError(Exception):
    pass


def crc32(b):
    return zlib.crc32(b) & 0xffffffff


def msf(text):
    m = re.fullmatch(r'(\d+):(\d+):(\d+)', text)
    if not m or int(m[2]) > 59 or int(m[3]) > 74:
        raise DiscError('bad MSF %r' % text)
    return (int(m[1]) * 60 + int(m[2])) * 75 + int(m[3])


def parse_cue(text):
    """Files [(name, [tracks])], track = dict(number, type, size, control, index0, index1, pregap)."""
    files, track = [], None
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        word, _, rest = line.partition(' ')
        word = word.upper()
        if word in IGNORED:
            continue
        if word == 'FILE':
            m = re.fullmatch(r'"([^"]+)"\s+BINARY|(\S+)\s+BINARY', rest.strip(), re.I)
            if not m:
                raise DiscError('unsupported FILE line: %s' % line)
            name = (m[1] or m[2]).replace('\\', '/')
            if name.startswith('/') or '..' in name:
                raise DiscError('FILE outside the CUE directory: %s' % name)
            files.append((name, []))
            track = None
        elif word == 'TRACK':
            parts = rest.split()
            if not files or len(parts) != 2 or not parts[0].isdigit():
                raise DiscError('bad TRACK line: %s' % line)
            number, kind = int(parts[0]), parts[1].upper()
            count = sum(len(t) for _, t in files)
            if number != count + 1 or number > MAX_TRACKS:
                raise DiscError('tracks out of order: %s' % line)
            if kind not in TYPES:
                raise DiscError('unsupported track mode %s' % kind)
            typ, size = TYPES[kind]
            if any(t['size'] != size for t in files[-1][1]):
                raise DiscError('mixed sector sizes in one file')
            track = dict(number=number, type=typ, size=size, control=4 if typ else 0,
                         index0=None, index1=None, pregap=0)
            files[-1][1].append(track)
        elif word == 'INDEX':
            parts = rest.split()
            if track is None or len(parts) != 2 or not parts[0].isdigit():
                raise DiscError('bad INDEX line: %s' % line)
            if int(parts[0]) == 0:
                track['index0'] = msf(parts[1])
            elif int(parts[0]) == 1:
                track['index1'] = msf(parts[1])
        elif word == 'PREGAP':
            if track is None or track['index1'] is not None:
                raise DiscError('PREGAP after INDEX 01')
            track['pregap'] = msf(rest.strip())
        elif word == 'FLAGS':
            if track is not None:
                c = 4 if track['type'] else 0
                for f in rest.upper().split():
                    c |= FLAG_BITS.get(f, 0)
                track['control'] = c
        else:
            raise DiscError('unsupported directive %s' % word)
    if not files or not any(t for _, t in files):
        raise DiscError('no tracks')
    return files


def layout(files, sizes):
    """Disc layout from the parsed CUE and the file byte sizes (device rules).

    Returns (tracks, runs, leadout): runs = [(lba, file index or None, first file
    sector, count)] covering LBA 0..leadout-1 in order (None: PREGAP zeros)."""
    running, tracks, runs = 0, [], []
    for f, ((name, ftracks), size) in enumerate(zip(files, sizes)):
        if not ftracks:
            raise DiscError('FILE without tracks: %s' % name)
        ssize = ftracks[0]['size']
        if not size or size % ssize:
            raise DiscError('%s: size %d is not a multiple of %d' % (name, size, ssize))
        sectors = size // ssize
        synthetic, at = 0, 0
        for t in ftracks:
            i1, i0 = t['index1'], t['index0']
            if i1 is None or i1 >= sectors or (i0 is not None and i0 > i1):
                raise DiscError('track %d: bad INDEX positions' % t['number'])
            if i1 > at:
                runs.append((running + synthetic + at, f, at, i1 - at))
                at = i1
            if t['pregap']:
                runs.append((running + synthetic + at, None, 0, t['pregap']))
            synthetic += t['pregap']
            idx1 = running + synthetic + i1
            first = idx1 - (i1 - i0 if i0 is not None else 0) - t['pregap']
            if tracks and first < tracks[-1]['lba1']:
                raise DiscError('track %d overlaps the previous one' % t['number'])
            tracks.append(dict(t, lba0=first, lba1=idx1))   # lba0: first LBA of the track (pregap included)
        runs.append((running + synthetic + at, f, at, sectors - at))
        running += sectors + synthetic
    return tracks, runs, running


def read_subq(cue_path):
    """Device rules: <stem>.lsd, else <stem>.sbi; type-1 SBI entries only."""
    for ext, lsd in (('.lsd', True), ('.sbi', False)):
        p = cue_path.with_suffix(ext)
        if not p.exists():
            continue
        b = p.read_bytes()
        pos, out = (0 if lsd else 4), []
        if not lsd and b[:4] != b'SBI\0':
            raise DiscError('%s: no SBI header' % p.name)
        while pos < len(b):
            e = b[pos:pos + 3]
            bcd = [(v >> 4) * 10 + (v & 15) for v in e]
            frames = (bcd[0] * 60 + bcd[1]) * 75 + bcd[2] if len(e) == 3 else 0
            if len(e) != 3 or frames < 150 or len(out) == MAX_SUBQ:
                raise DiscError('%s: malformed entry at %d' % (p.name, pos))
            pos += 3
            if not lsd:
                if b[pos:pos + 1] != b'\x01':
                    raise DiscError('%s: unsupported entry type at %d' % (p.name, pos))
                pos += 1
            q = b[pos:pos + 10]
            pos += 10 + (2 if lsd else 0)
            if len(q) != 10 or pos > len(b):
                raise DiscError('%s: truncated' % p.name)
            out.append((frames - 150, q, 1 if lsd else 0))
        out.sort(key=lambda x: x[0])
        if any(a[0] == b[0] for a, b in zip(out, out[1:])):
            raise DiscError('%s: two entries for one sector' % p.name)   # GET_SUBQ_AT searches by LBA
        return out, p
    return [], None


def user_data(sector, size, typ):
    if size == 2048:
        return sector
    return sector[24:2072] if typ == 2 else sector[16:2064]


def game_id(read_sector, typ, size):
    """BOOT file name from SYSTEM.CNF (ISO 9660 root directory), or None."""
    try:
        pvd = user_data(read_sector(16), size, typ)
        if pvd[1:6] != b'CD001':
            return None
        root = pvd[156:190]
        lba, length = struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0]
        for s in range((length + 2047) // 2048):
            d = user_data(read_sector(lba + s), size, typ)
            pos = 0
            while pos < 2048 and d[pos]:
                n = d[pos]
                name = d[pos + 33:pos + 33 + d[pos + 32]].split(b';')[0].upper()
                if name == b'SYSTEM.CNF':
                    flba, flen = struct.unpack_from('<I', d, pos + 2)[0], struct.unpack_from('<I', d, pos + 10)[0]
                    text = user_data(read_sector(flba), size, typ)[:min(flen, 2048)].decode('latin-1')
                    m = re.search(r'BOOT\s*=\s*cdrom:\\?([^;\s]+)', text, re.I)
                    return m[1].split('\\')[-1].upper() if m else None
                pos += n
    except (struct.error, IndexError):
        return None
    return None


def directory_bytes(gen, blobs):
    body = b''.join(struct.pack('<4sIII', tag, off, size, crc) for tag, off, size, crc in blobs)
    head = struct.pack('<IIII', gen, len(blobs), 0, 0)
    c = crc32(head + body)
    return struct.pack('<IIII', gen, len(blobs), c, 0) + body


def read_directory(f):
    best = None
    for at in (DIR_A, DIR_B):
        f.seek(at)
        b = f.read(0x1000)
        gen, count, c, _ = struct.unpack_from('<IIII', b)
        if count > MAX_BLOBS:
            continue
        body = b[16:16 + 16 * count]
        if crc32(struct.pack('<IIII', gen, count, 0, 0) + body) != c:
            continue
        blobs = [struct.unpack_from('<4sIII', body, 16 * k) for k in range(count)]
        if best is None or gen > best[0]:
            best = (gen, at, blobs)
    if best is None:
        raise DiscError('no valid blob directory')
    return best


def write_header(f, sector_size, sector_count, tracks, subq, sha1):
    head = bytearray(0x2000)
    struct.pack_into('<8sHHIIIBBHI', head, 0, MAGIC, VERSION, 0, DATA_OFFSET, sector_size, sector_count,
                     tracks[0]['number'], tracks[-1]['number'], len(subq), 0)
    head[32:52] = sha1
    for t in tracks:
        struct.pack_into('<BBBBIII', head, TRACKS_AT + 16 * (t['number'] - 1), t['number'], t['type'],
                         t['control'], 0, t['lba0'], t['lba1'], 0)
    for k, (lba, q, flags) in enumerate(subq):
        struct.pack_into('<I10sBB', head, SUBQ_AT + 16 * k, lba, q, flags, 0)
    struct.pack_into('<I', head, 508, crc32(head))
    f.seek(0)
    f.write(head)


def read_header(f):
    f.seek(0)
    head = f.read(0x2000)
    if len(head) < 0x2000 or head[:8] != MAGIC:
        raise DiscError('not an .mmcd image')
    magic, version, required, data_offset, sector_size, sector_count, first, last, nsubq, optional = \
        struct.unpack_from('<8sHHIIIBBHI', head)
    stored = struct.unpack_from('<I', head, 508)[0]
    if crc32(head[:508] + b'\0' * 4 + head[512:]) != stored:
        raise DiscError('header CRC mismatch')
    if version != VERSION or required:
        raise DiscError('unsupported version %d / required flags %#x' % (version, required))
    if sector_size not in (2048, 2352) or data_offset % ALIGN or not 1 <= first <= last <= MAX_TRACKS \
            or nsubq > MAX_SUBQ:
        raise DiscError('bad header fields')
    tracks = []
    for n in range(first, last + 1):
        num, typ, control, _, lba0, lba1, _ = struct.unpack_from('<BBBBIII', head, TRACKS_AT + 16 * (n - 1))
        if num != n or typ > 2 or lba0 > lba1 or lba1 >= sector_count:
            raise DiscError('bad track %d' % n)
        tracks.append(dict(number=n, type=typ, control=control, lba0=lba0, lba1=lba1))
    subq = [struct.unpack_from('<I10sB', head, SUBQ_AT + 16 * k) for k in range(nsubq)]
    if any(a[0] >= b[0] for a, b in zip(subq, subq[1:])):
        raise DiscError('Q table not strictly ascending by LBA')
    return dict(data_offset=data_offset, sector_size=sector_size, sector_count=sector_count,
                tracks=tracks, subq=subq, sha1=head[32:52])


def put_blob(f, tag, data):
    tag = tag.encode('ascii').ljust(4)[:4]
    gen, at, blobs = read_directory(f)
    f.seek(0, 2)
    end = f.tell()
    off = (end + ALIGN - 1) // ALIGN * ALIGN
    f.write(b'\0' * (off - end))
    f.write(data)
    blobs = [b for b in blobs if b[0] != tag] + [(tag, off, len(data), crc32(data))]
    if len(blobs) > MAX_BLOBS:
        raise DiscError('blob directory full')
    f.flush()
    os.fsync(f.fileno())
    f.seek(DIR_B if at == DIR_A else DIR_A)
    f.write(directory_bytes(gen + 1, blobs).ljust(0x1000, b'\0'))
    f.flush()
    os.fsync(f.fileno())


def get_blob(f, tag):
    tag = tag.encode('ascii').ljust(4)[:4] if isinstance(tag, str) else tag
    for t, off, size, c in read_directory(f)[2]:
        if t == tag:
            f.seek(off)
            data = f.read(size)
            if len(data) != size or crc32(data) != c:
                raise DiscError('blob %r damaged' % tag)
            return data
    return None


def pack(cue, out):
    cue = pathlib.Path(cue)
    cue_text = cue.read_bytes()
    files = parse_cue(cue_text.decode('latin-1'))
    paths = [cue.parent / name for name, _ in files]
    for p in paths:
        if not p.exists():
            raise DiscError('missing %s' % p)
    sizes = [p.stat().st_size for p in paths]
    tracks, runs, leadout = layout(files, sizes)
    ssizes = {t['size'] for _, ft in files for t in ft}
    if len(ssizes) != 1:
        raise DiscError('mixed 2048/2352-byte files are not supported in version 1')
    ssize = ssizes.pop()
    if ssize == 2048 and len(tracks) != 1:
        raise DiscError('2048-byte images must have a single MODE1 track')
    subq, subq_path = read_subq(cue)
    out = pathlib.Path(out)
    total = hashlib.sha1()
    srcf = []
    with open(out, 'w+b') as f:
        f.write(b'\0' * DATA_OFFSET)
        handles = [open(p, 'rb') for p in paths]
        try:
            hashes = [hashlib.sha1() for _ in paths]
            for lba, fi, first, count in runs:
                f.seek(DATA_OFFSET + lba * ssize)
                if fi is None:
                    f.write(b'\0' * (count * ssize))
                    continue
                h = handles[fi]
                h.seek(first * ssize)
                left = count * ssize
                while left:
                    chunk = h.read(min(left, 1 << 20))
                    if not chunk:
                        raise DiscError('%s shrank while reading' % paths[fi])
                    hashes[fi].update(chunk)
                    f.write(chunk)
                    left -= len(chunk)
            for p, size, h in zip(paths, sizes, hashes):
                srcf.append((p.name, size, h.digest()))
            for _, _, d in srcf:
                total.update(d)
        finally:
            for h in handles:
                h.close()
        data_end = DATA_OFFSET + leadout * ssize
        f.truncate(data_end)
        write_header(f, ssize, leadout, tracks, subq, total.digest())
        f.seek(DIR_A)
        f.write(directory_bytes(1, []).ljust(0x1000, b'\0'))
        f.seek(DIR_B)
        f.write(b'\0' * 0x1000)

        def sector(lba):
            f.seek(DATA_OFFSET + lba * ssize)
            return f.read(ssize)
        data_track = next((t for t in tracks if t['type']), None)
        gid = game_id(sector, data_track['type'], ssize) if data_track else None
        put_blob(f, 'CUE ', cue_text)
        put_blob(f, 'SRCF', b''.join(struct.pack('<H', len(n.encode())) + n.encode() + struct.pack('<Q', s) + d
                                     for n, s, d in srcf))
        put_blob(f, 'NAME', cue.stem.encode('utf-8'))
        if gid:
            put_blob(f, 'GMID', gid.encode('ascii'))
        if subq_path:
            put_blob(f, 'LSD ' if subq_path.suffix.lower() == '.lsd' else 'SBI ', subq_path.read_bytes())
    return out


def parse_srcf(b):
    out, pos = [], 0
    while pos < len(b):
        n = struct.unpack_from('<H', b, pos)[0]
        name = b[pos + 2:pos + 2 + n].decode()
        size = struct.unpack_from('<Q', b, pos + 2 + n)[0]
        out.append((name, size, b[pos + 10 + n:pos + 30 + n]))
        pos += 30 + n
    return out


def unpack(image, outdir):
    outdir = pathlib.Path(outdir)
    outdir.mkdir(parents=True, exist_ok=True)
    with open(image, 'rb') as f:
        h = read_header(f)
        cue_text, srcf = get_blob(f, 'CUE '), get_blob(f, 'SRCF')
        if cue_text is None or srcf is None:
            raise DiscError('image has no CUE/SRCF blob: cannot rebuild the source files')
        src = parse_srcf(srcf)
        files = parse_cue(cue_text.decode('latin-1'))
        if [pathlib.PurePath(n).name for n, _ in files] != [s[0] for s in src]:
            raise DiscError('SRCF does not match the CUE')
        _, runs, leadout = layout(files, [s[1] for s in src])
        ssize = h['sector_size']
        if leadout != h['sector_count']:
            raise DiscError('layout does not match the header')
        outs = [open(outdir / name, 'wb') for name, _ in files]
        try:
            for lba, fi, first, count in runs:
                if fi is None:
                    continue
                f.seek(h['data_offset'] + lba * ssize)
                outs[fi].seek(first * ssize)
                left = count * ssize
                while left:
                    chunk = f.read(min(left, 1 << 20))
                    outs[fi].write(chunk)
                    left -= len(chunk)
        finally:
            for o in outs:
                o.close()
        for (name, _), (_, size, digest) in zip(files, src):
            p = outdir / name
            if p.stat().st_size != size or hashlib.sha1(p.read_bytes()).digest() != digest:
                raise DiscError('%s does not match its recorded SHA-1' % name)
        stem = pathlib.Path(image).stem
        (outdir / (stem + '.cue')).write_bytes(cue_text)
        for tag, ext in ((b'SBI ', '.sbi'), (b'LSD ', '.lsd')):
            b = get_blob(f, tag)
            if b is not None:
                (outdir / (stem + ext)).write_bytes(b)


def verify(image):
    with open(image, 'rb') as f:
        h = read_header(f)
        size = os.fstat(f.fileno()).st_size
        if size < h['data_offset'] + h['sector_count'] * h['sector_size']:
            raise DiscError('image shorter than its sector data')
        gen, _, blobs = read_directory(f)
        data_end = h['data_offset'] + h['sector_count'] * h['sector_size']
        for tag, off, n, c in blobs:
            if off < data_end or off % ALIGN or off + n > size:
                raise DiscError('blob %r outside the blob area' % tag)
            get_blob(f, tag)
        src = get_blob(f, 'SRCF')
        cue_text = get_blob(f, 'CUE ')
        if src is not None and cue_text is not None:
            files = parse_cue(cue_text.decode('latin-1'))
            entries = parse_srcf(src)
            _, runs, leadout = layout(files, [s[1] for s in entries])
            if leadout != h['sector_count']:
                raise DiscError('layout does not match the header')
            hashes = [hashlib.sha1() for _ in entries]
            pieces = sorted((fi, first, lba, count) for lba, fi, first, count in runs if fi is not None)
            for fi, first, lba, count in pieces:
                f.seek(h['data_offset'] + lba * h['sector_size'])
                left = count * h['sector_size']
                while left:
                    chunk = f.read(min(left, 1 << 20))
                    hashes[fi].update(chunk)
                    left -= len(chunk)
            for (name, _, digest), hh in zip(entries, hashes):
                if hh.digest() != digest:
                    raise DiscError('%s: data does not match its recorded SHA-1' % name)
            total = hashlib.sha1()
            for _, _, d in entries:
                total.update(d)
            if total.digest() != h['sha1']:
                raise DiscError('header SHA-1 does not match SRCF')
        return h, gen, blobs


def compact(image, out=None):
    """Rewrite IMAGE (or write OUT) with only the live blobs, packed after the
    sector data. Replacing a blob appends the new copy and leaves the old one
    in place (section 2.5), so an image that a client rewrites keeps growing;
    this reclaims that space. The whole image is verified first and the result
    is verified before it replaces anything (it is written to a temporary file
    beside the target, so that needs room for one more copy). Returns the
    number of bytes reclaimed."""
    image = pathlib.Path(image)
    target = pathlib.Path(out) if out else image
    h, gen, blobs = verify(image)
    data_end = h['data_offset'] + h['sector_count'] * h['sector_size']
    entries, off = [], (data_end + ALIGN - 1) // ALIGN * ALIGN
    placed = {}
    for tag, old, n, c in sorted(blobs, key=lambda b: b[1]):
        placed[tag] = off
        off = (off + n + ALIGN - 1) // ALIGN * ALIGN
    entries = [(tag, placed[tag], n, c) for tag, _, n, c in blobs]
    new_size = max([o + n for _, o, n, _ in entries], default=data_end)
    old_size = image.stat().st_size
    if out is None and new_size >= old_size:
        return 0
    tmp = target.with_name(target.name + '.compact-tmp')
    try:
        with open(image, 'rb') as src, open(tmp, 'wb') as dst:
            dst.write(src.read(DIR_A))                       # header and tables, unchanged
            dst.write(directory_bytes(gen + 1, entries).ljust(0x1000, b'\0'))
            dst.write(b'\0' * 0x1000)                         # copy B: invalid until the next write
            src.seek(DIR_B + 0x1000)
            left = data_end - (DIR_B + 0x1000)
            while left:
                chunk = src.read(min(left, 1 << 20))
                if not chunk:
                    raise DiscError('image shorter than its sector data')
                dst.write(chunk)
                left -= len(chunk)
            for tag, o, n, _ in sorted(entries, key=lambda e: e[1]):
                dst.write(b'\0' * (o - dst.tell()))
                dst.write(get_blob(src, tag))
            dst.flush()
            os.fsync(dst.fileno())
        _, _, check = verify(tmp)
        with open(image, 'rb') as a, open(tmp, 'rb') as b:
            if sorted(t for t, *_ in check) != sorted(t for t, *_ in blobs) or \
                    any(get_blob(a, t) != get_blob(b, t) for t, *_ in blobs):
                raise DiscError('compacted blobs differ from the original')
        os.replace(tmp, target)
    finally:
        if tmp.exists():
            tmp.unlink()
    return old_size - new_size


def info(image):
    h, gen, blobs = verify(image)
    print('sectors %d x %d, lead-out LBA %d, %d subchannel Q entries' % (
        h['sector_count'], h['sector_size'], h['sector_count'], len(h['subq'])))
    for t in h['tracks']:
        print('  track %02d %-5s INDEX 00 %7d  INDEX 01 %7d' % (t['number'], ('AUDIO', 'MODE1', 'MODE2')[t['type']],
                                                              t['lba0'], t['lba1']))
    print('directory generation %d' % gen)
    with open(image, 'rb') as f:
        for tag, off, n, c in blobs:
            extra = ''
            if tag in (b'GMID', b'NAME'):
                extra = ' ' + get_blob(f, tag).decode('utf-8', 'replace')
            print('  blob %r at %#x, %d bytes%s' % (tag.decode('ascii'), off, n, extra))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    p = sub.add_parser('pack'); p.add_argument('cue'); p.add_argument('-o', '--out')
    p = sub.add_parser('unpack'); p.add_argument('image'); p.add_argument('-o', '--out', required=True)
    p = sub.add_parser('verify'); p.add_argument('image')
    p = sub.add_parser('info'); p.add_argument('image')
    p = sub.add_parser('put'); p.add_argument('image'); p.add_argument('tag'); p.add_argument('file')
    p = sub.add_parser('get'); p.add_argument('image'); p.add_argument('tag'); p.add_argument('file')
    p = sub.add_parser('compact'); p.add_argument('image'); p.add_argument('-o', '--out')
    a = ap.parse_args(argv)
    try:
        if a.cmd == 'pack':
            print(pack(a.cue, a.out or pathlib.Path(a.cue).with_suffix('.mmcd')))
        elif a.cmd == 'unpack':
            unpack(a.image, a.out)
        elif a.cmd == 'verify':
            verify(a.image)
            print('ok')
        elif a.cmd == 'info':
            info(a.image)
        elif a.cmd == 'put':
            if len(a.tag) > 4:
                raise DiscError('tags have at most 4 characters')
            with open(a.image, 'r+b') as f:
                read_header(f)
                put_blob(f, a.tag, pathlib.Path(a.file).read_bytes())
        elif a.cmd == 'compact':
            print('reclaimed %d bytes' % compact(a.image, a.out))
        elif a.cmd == 'get':
            with open(a.image, 'rb') as f:
                b = get_blob(f, a.tag)
            if b is None:
                raise DiscError('no blob %r' % a.tag)
            pathlib.Path(a.file).write_bytes(b)
    except DiscError as e:
        print('mmce_disc: %s' % e, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
