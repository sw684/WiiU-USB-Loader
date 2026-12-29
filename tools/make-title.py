#!/usr/bin/env python3
"""Makes the loader's title folder, for the Wii U Menu to list it from the SD card (needs the Stroopwafel plugin).

    make-title.py WiiUUSBLoader.rpx icon.png OUTPUT [title.pack]

Creates OUTPUT/wiiu/title/00050000/55534c44 with code, content and meta. Copy OUTPUT's contents to the SD card.
title.pack is the same folder in one file, for the Stroopwafel plugin to carry and write to the SD card itself.
"""
import os, re, shutil, struct, sys, zlib

TITLE_ID = 0x0005000055534C44  # "USLD"; not a retail id. Also in source/title_id.h
NAME, AUTHOR = 'WiiU USB Loader', 'sw684'


def png(path):
    """Width, height and RGBA rows of an 8-bit RGB or RGBA PNG."""
    d = open(path, 'rb').read()
    assert d[:8] == b'\x89PNG\r\n\x1a\n', 'not a PNG'
    at, data = 8, b''
    while at < len(d):
        n, kind = struct.unpack('>I4s', d[at:at + 8])
        body = d[at + 8:at + 8 + n]
        if kind == b'IHDR':
            w, h, bits, color, _, _, interlace = struct.unpack('>IIBBBBB', body)
            assert bits == 8 and color in (2, 6) and not interlace, 'only plain 8-bit RGB or RGBA PNGs'
        elif kind == b'IDAT':
            data += body
        at += 12 + n
    px = 4 if color == 6 else 3
    raw, rows, prev, at = zlib.decompress(data), [], bytearray(w * px), 0
    for _ in range(h):
        kind, row = raw[at], bytearray(raw[at + 1:at + 1 + w * px])
        at += 1 + w * px
        for i in range(len(row)):
            a = row[i - px] if i >= px else 0
            b, c = prev[i], prev[i - px] if i >= px else 0
            if kind == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                add = a if pa <= pb and pa <= pc else b if pb <= pc else c
            else:
                add = (0, a, b, (a + b) // 2)[kind]
            row[i] = (row[i] + add) & 255
        prev = row
        rows.append([tuple(row[i:i + px]) + ((255,) if px == 3 else ()) for i in range(0, len(row), px)])
    return w, h, rows


def tga(path, w, h, bits, pixel):
    """Uncompressed, bottom row first, as the menu wants them."""
    with open(path, 'wb') as f:
        f.write(struct.pack('<BBB5xHHHHBB', 0, 0, 2, 0, 0, w, h, bits, 8 if bits == 32 else 0))
        for y in reversed(range(h)):
            row = bytearray()
            for x in range(w):
                r, g, b, a = pixel(x, y)
                row += bytes((b, g, r, a) if bits == 32 else (b, g, r))
            f.write(row)
        f.write(bytes(8) + b'TRUEVISION-XFILE.\0')  # without this the menu shows the title as ??? and won't start it


def field(name, kind, length, value):
    return f'  <{name} type="{kind}" length="{length}">{value}</{name}>\n'


def xml(path, root, fields):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('<?xml version="1.0" encoding="utf-8"?>\n' f'<{root} type="complex" access="777">\n' + ''.join(fields) + f'</{root}>\n')


def num(name, value=0): return field(name, 'unsignedInt', 4, value)
def hexa(name, length, value=0): return field(name, 'hexBinary', length, f'{value:0{length * 2}X}')
def text(name, length, value=''): return field(name, 'string', length, value)


def pack(path, base, names):
    """One file from many (big endian): magic, files, parts, size; per file: name[28], size, first part, parts; per part:
    length, offset. An offset from FFFFFF00 on isn't one: its last byte, repeated. That's most of the boot images and the sound."""
    files, parts, blob, seen = [], [], bytearray(), {}
    for name in names:
        d = open(os.path.join(base, name), 'rb').read()
        first, at = len(parts), 0

        def data(piece):
            if piece:
                if piece not in seen:
                    seen[piece] = len(blob)
                    blob.extend(piece)
                parts.append((len(piece), seen[piece]))
        for run in re.finditer(rb'(.)\1{63,}', d, re.S):
            data(d[at:run.start()])
            parts.append((run.end() - run.start(), 0xFFFFFF00 | d[run.start()]))
            at = run.end()
        data(d[at:])
        assert len(name) < 28
        files.append((name.encode(), len(d), first, len(parts) - first))
    start = 16 + 40 * len(files) + 8 * len(parts)
    out = struct.pack('>4sIII', b'USLT', len(files), len(parts), start + len(blob))
    out += b''.join(struct.pack('>28sIII', *f) for f in files)
    out += b''.join(struct.pack('>II', n, at if at >= 0xFFFFFF00 else at + start) for n, at in parts)
    with open(path, 'wb') as f:
        f.write(out + blob)
    print(f'{path}: {sum(f[1] for f in files)} bytes in {start + len(blob)}')


def main():
    if len(sys.argv) not in (4, 5):
        sys.exit(__doc__)
    rpx, icon, out = sys.argv[1:4]
    base = os.path.join(out, 'wiiu', 'title', f'{TITLE_ID >> 32:08x}', f'{TITLE_ID & 0xFFFFFFFF:08x}')
    code, content, meta = (os.path.join(base, d) for d in ('code', 'content', 'meta'))
    for d in (code, content, meta):
        os.makedirs(d, exist_ok=True)
    name = 'WiiUUSBLoader.rpx'
    shutil.copyfile(rpx, os.path.join(code, name))

    # The type of a system app: then the menu shows its own white screen with the icon while the title starts, like for
    # Aroma's .wuhb files. A game (80000000) gets bootTvTex and bootDrcTex instead
    xml(os.path.join(code, 'app.xml'), 'app', [
        num('version', 16), hexa('os_version', 8, 0x000500101000400A), hexa('title_id', 8, TITLE_ID), hexa('title_version', 2),
        num('sdk_version', 21204), hexa('app_type', 4, 0x90000020), hexa('group_id', 4, 0x400), hexa('os_mask', 32), hexa('common_id', 8)])
    # Full access to every permission group: the loader needs the raw drives and MCP's devices. The groups of other homebrew
    # titles, and 25 like Mocha adds. Never 0: that's an unused place, and with it first the title got no permissions at all
    groups = [1, 3, 9, 12, 11, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 25]
    permissions = '  <permissions type="complex" access="777">\n' + ''.join(
        f'    <p{i} type="complex" access="777">\n      <group type="unsignedInt" length="4">{g}</group>\n'
        f'      <mask type="hexBinary" length="8">FFFFFFFFFFFFFFFF</mask>\n    </p{i}>\n' for i, g in enumerate(groups)) + '  </permissions>\n'
    xml(os.path.join(code, 'cos.xml'), 'app', [
        num('version', 18), num('cmdFlags'), text('argstr', 4096, name), hexa('avail_size', 4), hexa('codegen_size', 4),
        hexa('codegen_core', 4, 1), hexa('max_size', 4, 0x40000000), hexa('max_codesize', 4, 0x02000000),
        hexa('default_stack0_size', 4), hexa('default_stack1_size', 4), hexa('default_stack2_size', 4),
        hexa('default_redzone0_size', 4), hexa('default_redzone1_size', 4), hexa('default_redzone2_size', 4),
        hexa('exception_stack0_size', 4, 0x1000), hexa('exception_stack1_size', 4, 0x1000), hexa('exception_stack2_size', 4, 0x1000),
        permissions])

    languages = 'ja en fr de it es zhs ko nl pt ru zht'.split()
    ages = 'cero esrb bbfc usk pegi_gen pegi_fin pegi_prt pegi_bbfc cob grb cgsrr oflc reserved0 reserved1 reserved2 reserved3'.split()
    xml(os.path.join(meta, 'meta.xml'), 'menu', [
        num('version', 33), text('product_code', 32, 'WUP-N-USLD'), text('content_platform', 32, 'WUP'), text('company_code', 8, '0001'),
        text('mastering_date', 32), num('logo_type'), hexa('app_launch_type', 4), hexa('invisible_flag', 4), hexa('no_managed_flag', 4),
        hexa('no_event_log', 4), hexa('no_icon_database', 4), hexa('launching_flag', 4, 4), hexa('install_flag', 4), num('closing_msg'),
        num('title_version'), hexa('title_id', 8, TITLE_ID), hexa('group_id', 4, 0x400), hexa('boss_id', 8),
        hexa('os_version', 8, 0x000500101000400A), hexa('app_size', 8), hexa('common_save_size', 8), hexa('account_save_size', 8),
        hexa('common_boss_size', 8), hexa('account_boss_size', 8), num('save_no_rollback'), hexa('join_game_id', 4),
        hexa('join_game_mode_mask', 8), num('bg_daemon_enable'), num('olv_accesskey'), num('wood_tin'), num('e_manual'),
        num('e_manual_version'), hexa('region', 4, 0xFFFFFFFF)] +
        [num('pc_' + a, 128) for a in ages] +
        [num('ext_dev_nunchaku', 1), num('ext_dev_classic', 1), num('ext_dev_urcc', 1), num('ext_dev_board'), num('ext_dev_usb_keyboard'),
         num('ext_dev_etc'), text('ext_dev_etc_name', 512), num('eula_version'), num('drc_use', 1), num('network_use', 1),
         num('online_account_use'), num('direct_boot')] +
        [hexa(f'reserved_flag{i}', 4, {0: 0x00010001, 6: 3}.get(i, 0)) for i in range(8)] +
        [text('longname_' + l, 512, NAME) for l in languages] + [text('shortname_' + l, 256, NAME) for l in languages] +
        [text('publisher_' + l, 256, AUTHOR) for l in languages] + [hexa(f'add_on_unique_id{i}', 4) for i in range(32)])

    w, h, rows = png(icon)
    assert (w, h) == (128, 128), 'the icon has to be 128x128'
    def splash(w, h):  # white with the icon in the middle
        left, top = (w - 128) // 2, (h - 128) // 2

        def pixel(x, y):
            if not (0 <= x - left < 128 and 0 <= y - top < 128):
                return 255, 255, 255, 255
            r, g, b, a = rows[y - top][x - left]
            return tuple((c * a + 255 * (255 - a)) // 255 for c in (r, g, b)) + (255,)
        return pixel
    tga(os.path.join(meta, 'iconTex.tga'), 128, 128, 32, lambda x, y: rows[y][x])
    tga(os.path.join(meta, 'bootTvTex.tga'), 1280, 720, 24, splash(1280, 720))
    tga(os.path.join(meta, 'bootDrcTex.tga'), 854, 480, 24, splash(854, 480))
    # The menu crashes without a start sound, and refuses the title without a start movie.
    # Sound: played on both screens, end of the loop (the end: no loop), 48 kHz 16 bit stereo. One second of silence
    with open(os.path.join(meta, 'bootSound.btsnd'), 'wb') as f:
        f.write(struct.pack('>II', 2, 48000) + bytes(48000 * 4))
    # The movie and the "homebrew" logo are the ones of Aroma's homebrew_on_menu plugin (github.com/wiiu-env, GPL-3.0)
    for n in ('bootMovie.h264', 'bootLogoTex.tga'):
        shutil.copyfile(os.path.join(os.path.dirname(os.path.abspath(__file__)), n), os.path.join(meta, n))
    # In the order the plugin writes them. It writes them all again if one is missing or readme.txt differs, so that one has
    # to change with every other file. Without app.xml there's no title, so what's only half written isn't listed
    names = ['meta/' + n for n in sorted(os.listdir(meta))] + ['code/' + name, 'code/cos.xml', 'code/app.xml']
    build = 0
    for n in names:
        build = zlib.crc32(open(os.path.join(base, n), 'rb').read(), build)
    with open(os.path.join(content, 'readme.txt'), 'w', newline='\n') as f:
        f.write(f'WiiU USB Loader. This folder is needed for the title to start.\nBuild {build:08X}. Written by 5usbldr.ipx: changes here are undone.\n')
    if len(sys.argv) == 5:
        pack(sys.argv[4], base, names + ['content/readme.txt'])
    print(base)


main()
