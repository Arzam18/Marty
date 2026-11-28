import struct

dump = open('/home/idiot/.gemini/antigravity-cli/brain/2d60057e-1cff-43bb-a8c5-5cb103a309dc/scratch/mc8_work/DUMPF.BIN', 'rb').read()
dgrp = 0x64910 - 0x2000
zob = dump[0x5bea0 - 0x2000 : 0x5bea0 - 0x2000 + 0x1500]
dgroup_init = dump[dgrp : dgrp + 0x3600]

with open('tables.h', 'w') as h:
    h.write('#ifndef TABLES_H\n#define TABLES_H\n#include <stdint.h>\n\n')
    h.write('extern const uint8_t zobrist_table[0x1500];\n')
    h.write('extern const uint16_t sq_to_zob_off[120];\n')
    h.write('extern const uint16_t castling_zob[4][3];\n')
    h.write('extern const uint16_t ep_zob[8][3];\n')
    h.write('extern const uint8_t board_file[120];\n')
    h.write('extern const uint8_t board_rank[120];\n')
    h.write('extern const int16_t piece_val[16];\n')
    h.write('extern const int16_t promo_delta[16];\n')
    h.write('extern const uint8_t tb_tri[64];\n')
    h.write('extern const int8_t wp_psqt[120];\n')
    h.write('extern const int8_t bp_psqt[120];\n')
    h.write('extern const uint8_t dgroup_rom[0x3600];\n')
    h.write('#endif\n')

with open('tables.c', 'w') as c:
    c.write('#include "tables.h"\n\n')
    def write_u8(name, arr):
        c.write(f'const uint8_t {name}[{len(arr)}] = {{\n')
        for i in range(0, len(arr), 16):
            c.write('  ' + ', '.join(f'0x{b:02x}' for b in arr[i:i+16]) + ',\n')
        c.write('};\n\n')
    def write_i8(name, arr):
        c.write(f'const int8_t {name}[{len(arr)}] = {{\n')
        for i in range(0, len(arr), 16):
            c.write('  ' + ', '.join(str(struct.unpack('b', bytes([b]))[0]) for b in arr[i:i+16]) + ',\n')
        c.write('};\n\n')
    def write_u16(name, arr):
        c.write(f'const uint16_t {name}[{len(arr)}] = {{\n')
        for i in range(0, len(arr), 12):
            c.write('  ' + ', '.join(f'0x{w:04x}' for w in arr[i:i+12]) + ',\n')
        c.write('};\n\n')
    def write_i16(name, arr):
        c.write(f'const int16_t {name}[{len(arr)}] = {{\n')
        for i in range(0, len(arr), 12):
            c.write('  ' + ', '.join(str(w) for w in arr[i:i+12]) + ',\n')
        c.write('};\n\n')

    write_u8('zobrist_table', zob)
    write_u16('sq_to_zob_off', struct.unpack('<120H', dgroup_init[0x06c0:0x06c0+240]))
    c.write('const uint16_t castling_zob[4][3] = {\n')
    for i in range(4):
        w = struct.unpack('<3H', dgroup_init[0x2a76 + i*6 : 0x2a76 + i*6 + 6])
        c.write(f'  {{ 0x{w[0]:04x}, 0x{w[1]:04x}, 0x{w[2]:04x} }},\n')
    c.write('};\n\n')
    c.write('const uint16_t ep_zob[8][3] = {\n')
    for i in range(8):
        w = struct.unpack('<3H', dgroup_init[0x2a8e + i*6 : 0x2a8e + i*6 + 6])
        c.write(f'  {{ 0x{w[0]:04x}, 0x{w[1]:04x}, 0x{w[2]:04x} }},\n')
    c.write('};\n\n')
    write_u8('board_file', dgroup_init[0x100a:0x100a+120])
    write_u8('board_rank', dgroup_init[0x1078:0x1078+120])
    write_i16('piece_val', struct.unpack('<16h', dgroup_init[0x1498:0x1498+32]))
    write_i16('promo_delta', struct.unpack('<16h', dgroup_init[0x14b4:0x14b4+32]))
    write_u8('tb_tri', dgroup_init[0x237e:0x237e+64])
    write_i8('wp_psqt', dgroup_init[0x0e16:0x0e16+120])
    write_i8('bp_psqt', dgroup_init[0x0e0c:0x0e0c+120])
    write_u8('dgroup_rom', dgroup_init)

print('Generated tables.h and tables.c')
