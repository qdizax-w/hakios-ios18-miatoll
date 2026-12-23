#!/usr/bin/env python3
"""Make the register tables of a camera sensor, as the kernel's camera driver reads them
(bsd/dev/board/camera.c, boot-arg cam=2 and up), out of the sensor's module file of Android's camera
stack (/vendor/lib64/camera/com.qti.sensormodule.<name>.bin of the phone: the vendor's, kept in
fw-camera/ and never in the repository; so is what this makes of it).

usage: camsensor.py MODULE.bin OUT.tab     (camsensor.py MODULE.bin -   lists the tables only)

The module file is a "QTI Chromatix Header" / "Parameter Parser V3.0.1" file (or V1.4.0, an older camera stack's, as
an SM7125's: the same things in 64-bit words, LAYOUTS below): after the header a
table of entry points (offset, size) -- the first is a table of symbols, the second the data the
symbols point into. A symbol is { id, name[32], kind, ?, parent, offset, size } (56 bytes); the
sensor driver's data is a C structure at the start of the data, its strings and arrays given by
(count, symbol id). A register setting ("regSetting") is an array of 40-byte elements
{ slave present, slave symbol, address, data count, data symbol, address bytes, data bytes,
operation (0 write), delay present, delay symbol }, the data and the delay values found through
their symbols. The settings come in the order of the sensor driver's XML: the resolutions' own
(each resolution element names its own), then stream on, stream off, group hold on and off (after
"regToRealGain"), the slave mode's (after "slaveSettings"), the initialisation (after
"initSettings"), the test pattern's off and on (after "testPatternData").

OUT.tab: "RWCTAB02", then { slave (8-bit address), address bytes and data bytes of the id read, id
address, id, id mask, lane assignment, number of modes } as 32-bit words; per mode { width, height,
x, y, lanes (trios with C-PHY), C-PHY, settle, output pixel clock, line length, frame length,
frames a second x 1000, data type }; the power sequences "pwrup" and "pwrdn" as name[8], count and
count x { kind u16 (0 MCLK, 1 VANA, 2 VDIG, 3 VIO, 6 and 7 the custom ones, 8 RESET; Android's cam_sensor kinds), value u16
(MCLK in kHz), 0 u32, delay in us u32 }; the number of tables, and each table: name[8], count, then
count x { address u16, data u16, address bytes u8, data bytes u8, operation u8, 0 u8, delay in us
u32 }. The modes' own tables are res0, res1, ...

The listing also gives each mode's colour filter order: the first word of its resolution element,
colorFilterArrangement in CamX's order (0 BGGR, 1 GBRG, 2 GRBG, 3 RGGB, 4 mono; camera.qcom.so's
TranslateColorFilterArrangement makes Android's of it by the table 3, 2, 1, 0, 5). It is not in the
table: the driver's chips[] carries it (bsd/dev/board/camera.c).
"""
import struct
import sys


class V3:
    """Parameter Parser V3.0.1: 32-bit words"""
    WORD, ENTRIES, SYMBOL, RESOLUTION, REGISTER = 4, (0xa4, 0xa8), 0x38, 196, 40
    # the sensor driver's structure, in words from the start of the data: the slave address, the address and data bytes of the
    # id's read, its address, the id, the mask; the power sequences up and down, each a count and a symbol
    DRIVER, IDENTITY, POWER = 0, (7, 8, 9, 10, 11, 12), ((14, 15), (16, 17))
    # a resolution's element, in words: its stream's symbol, line, frame, pixel clock, frames a second (a double), lanes, settle,
    # C-PHY, its register table's symbol
    MODE = {'stream': 2, 'line': 3, 'frame': 4, 'pixel_clock': 7, 'fps': 10, 'lanes': 14, 'settle': 17, 'cphy': 18, 'table': 24}


class V1:
    """Parameter Parser V1.4.0: 64-bit words, and the structures of its day"""
    WORD, ENTRIES, SYMBOL, RESOLUTION, REGISTER = 8, (0x9c, 0xa0), 0x48, 256, 80
    DRIVER, IDENTITY, POWER = 40, (5, 6, 7, 8, 9, 10), ((12, 13), (14, 15))
    MODE = {'stream': 2, 'line': 3, 'frame': 4, 'pixel_clock': 7, 'fps': 10, 'lanes': 11, 'settle': 14, 'cphy': 15, 'table': 19}


LAYOUTS = {b'Parameter Parser V3.0.1': V3, b'Parameter Parser V1.4.0': V1}


def words_of(kind, raw, at=0, count=None):
    """So many of the layout's words, from so many bytes into RAW on"""
    count = (len(raw) - at) // kind.WORD if count is None else count
    return struct.unpack_from('<%d%s' % (count, 'I' if kind.WORD == 4 else 'Q'), raw, at)


def symbols(kind, data):
    count = struct.unpack_from('<I', data, kind.ENTRIES[0])[0]
    entries = [words_of(kind, data, kind.ENTRIES[1] + 3 * kind.WORD * i, 3) for i in range(count)]
    table, pool = entries[0][1], entries[1][1]
    syms, order, at = {}, [], table
    # (the symbols go up to the data; the older file says how long they are, and has something of its own between)
    while at + kind.SYMBOL <= (pool if kind is V3 else table + entries[0][2]):
        sid = words_of(kind, data, at, 1)[0]
        name = data[at + kind.WORD:at + kind.WORD + 32].split(b'\0')[0].decode('latin1')
        ref, size = words_of(kind, data, at + kind.SYMBOL - 2 * kind.WORD, 2)
        syms[sid] = (name, ref, size)
        order.append(sid)
        at += kind.SYMBOL
    return syms, order, pool


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], 'rb').read()
    kind = next((k for text, k in LAYOUTS.items() if text in data[:0x60]), None)
    if not data.startswith(b'QTI Chromatix Header') or kind is None:
        sys.exit('camsensor.py: not a module file of the kind known here')
    syms, order, pool = symbols(kind, data)

    def value(sid):
        _, ref, size = syms[sid]
        return data[pool + ref:pool + ref + size]

    def words(sid):
        return words_of(kind, value(sid))

    # the sensor driver's structure
    driver = words_of(kind, data, pool + kind.DRIVER, 20)
    slave, address_bytes, data_bytes, id_address, chip_id, id_mask = (driver[i] for i in kind.IDENTITY)
    power = {}
    for name, (count, sid) in (('pwrup', kind.POWER[0]), ('pwrdn', kind.POWER[1])):
        w = words(driver[sid])
        power[name] = [w[i:i + 3] for i in range(0, min(len(w), 3 * driver[count]), 3)]
    # the resolutions: an element each
    res_sid = next(s for s in order if syms[s][0] == 'resolutionData')
    raw = value(res_sid)
    modes, mode_tables, cfa, mode_sids = [], [], [], set()
    for k in range(len(raw) // kind.RESOLUTION):
        w = words_of(kind, raw, kind.RESOLUTION * k, kind.RESOLUTION // kind.WORD)
        m = {key: w[at] for key, at in kind.MODE.items()}
        fps = struct.unpack_from('<d', raw, kind.RESOLUTION * k + kind.WORD * kind.MODE['fps'])[0]
        data_type, x, y, width, height = words_of(kind, value(m['stream']), 0, 8)[1:6]
        modes.append((width, height, x, y, m['lanes'], m['cphy'], m['settle'], m['pixel_clock'], m['line'], m['frame'],
                      int(fps * 1000), data_type))
        cfa.append(CFA.get(w[0], str(w[0])))
        mode_tables.append(('res%d' % k, regsetting(kind, data, pool, syms, value, m['table'])))
        mode_sids.add(m['table'])
    lane_sid = next((s for s in order if syms[s][0] == 'laneAssign'), None)
    lane_assign = int.from_bytes(value(lane_sid), 'little') & 0xffff if lane_sid is not None and syms[lane_sid][2] in (2, 8) else 0

    roles = {'regToRealGain': ['on', 'off', 'holdon', 'holdoff'], 'initSettings': ['init'], 'testPatternData': ['tpgoff', 'tpgon']}
    tables, after, used = [], '', {}
    for sid in order:
        name = syms[sid][0]
        if name != 'regSetting':
            if name not in ('slaveAddr', 'registerData', 'delayUs'):
                after = name
            continue
        if sid in mode_sids:
            continue
        names = roles.get(after, [])
        n = used.get(after, 0)
        used[after] = n + 1
        if n < len(names):
            tables.append((names[n], regsetting(kind, data, pool, syms, value, sid)))
    tables = mode_tables + tables

    print(f'camsensor.py: slave {slave:#x}, id {chip_id:#x} at {id_address:#x} ({address_bytes}/{data_bytes} bytes, mask {id_mask:#x}), '
          f'lane assignment {lane_assign:#x}')
    for name in ('pwrup', 'pwrdn'):
        print(f'  {name}: ' + ' '.join(f'{TYPES.get(t, t)}={v}+{d}ms' for t, v, d in power[name]))
    for k, m in enumerate(modes):
        print(f'  mode {k}: {m[0]}x{m[1]} at {m[2]},{m[3]} dt {m[11]:#x}, {m[4]} {"trio(s), C-PHY" if m[5] else "lane(s), D-PHY"}, '
              f'settle {m[6]}, pixel clock {m[7]}, line {m[8]}, frame {m[9]}, {m[10] / 1000:.2f} fps, {cfa[k]}')
    for name, writes in tables:
        print(f'  {name}: {len(writes)} writes: ' + ' '.join(f'{a:x}={v:x}' + (f'+{d}us' if d else '') for a, v, _, _, _, d in writes[:10]) +
              (' ...' if len(writes) > 10 else ''))
    if sys.argv[2] == '-':
        return
    out = bytearray(b'RWCTAB02')
    out += struct.pack('<8I', slave, address_bytes, data_bytes, id_address, chip_id, id_mask, lane_assign, len(modes))
    for m in modes:
        out += struct.pack('<12I', *m)
    for name in ('pwrup', 'pwrdn'):
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(power[name]))
        for t, v, d in power[name]:
            out += struct.pack('<HHBBBBI', t, v // 1000 if t == 0 else v, 0, 0, 0, 0, d * 1000)
    out += struct.pack('<I', len(tables))
    for name, writes in tables:
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(writes))
        for a, v, ab, db, op, d in writes:
            out += struct.pack('<HHBBBBI', a, v, ab, db, op, 0, d)
    open(sys.argv[2], 'wb').write(out)
    print(f'camsensor.py: {sys.argv[2]}: {len(out)} bytes')


TYPES = {0: 'MCLK', 1: 'VANA', 2: 'VDIG', 3: 'VIO', 4: 'VAF', 6: 'CUSTOM1', 7: 'CUSTOM2', 8: 'RESET', 9: 'STANDBY'}
CFA = {0: 'BGGR', 1: 'GBRG', 2: 'GRBG', 3: 'RGGB', 4: 'mono'}


def regsetting(kind, data, pool, syms, value, sid):
    """An array of register settings: (address, data, address bytes, data bytes, operation, delay in us) each."""
    _, ref, size = syms[sid]
    writes = []
    for k in range(size // kind.REGISTER):
        (has_slave, slave_sid, address, count, data_sid, address_bytes, data_bytes, operation, has_delay,
         delay_sid) = words_of(kind, data, pool + ref + kind.REGISTER * k, 10)
        values = words_of(kind, value(data_sid))
        delay = words_of(kind, value(delay_sid), 0, 1)[0] if has_delay else 0
        for v in values[:max(count, 1)]:
            writes.append((address, v, address_bytes, data_bytes, operation, delay))
    return writes


main()
