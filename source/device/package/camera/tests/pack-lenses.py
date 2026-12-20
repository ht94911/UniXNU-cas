#!/usr/bin/env python3
"""Build private NZL1 packs locally. Never add generated packs to Git."""
from pathlib import Path
import argparse
import runpy
import struct


def variants(m, lens):
    if lens != 4:
        groups = [g for g in m.initialization() if g['header_value'] == 0]
        assert len(groups) == 1
        yield 0, groups[0]['settings']
        return
    # HPE has a counted variant array instead of a single optional one.
    # The scalar is a selector, not a delay. Never choose an entry by size.
    count, index = struct.unpack_from('<II', m.data, 0x20 + 159*4)
    assert count == 3 and len(m.symbol(index)) == 24*count
    for i, entry in enumerate(struct.iter_unpack('<6I', m.symbol(index))):
        size, variant, reserved, _, present, ref = entry
        assert (size, variant, reserved, present) == (20, i, 0, 1)
        shape, n, table = struct.unpack('<III', m.symbol(ref))
        assert shape == 8 and n == (494, 494, 136)[i]
        yield i, list(m.settings(table))


def generate(m, lens, mode, bits, chip, width, out):
    board, recipe = m.board(), m.modes()[mode]
    assert board['expected_id'] == chip and board['address_bytes'] == 2
    assert (board['slave_7bit'], board['id_register']) == {1:(16,0x300b),3:(61,0),4:(45,0)}[lens]
    assert (recipe['lanes'],recipe['c_phy'],recipe['mipi_flags']) == ((3,True,0) if lens==4 else (4,False,0))
    assert (recipe['settle_ns'],recipe['data_rate_bps']) == {
        1:(26,2500000000),3:(36,2496000000),4:(36,6741504000)}[lens]
    image = recipe['streams'][0]
    assert [image[k] for k in ('width','height','data_type','vc','bits')] == [width,3072,43,0,10]
    for variant, init in variants(m,lens):
        commands = list(init)
        for key in ('pre_resolution_settings_symbol','settings_symbol','post_resolution_settings_symbol'):
            if recipe[key] is not None:
                commands.extend(m.settings(recipe[key]))
        wire = bytearray(struct.pack('>4sBBBB4H',b'NZL1',lens,mode,bits,variant,chip,width,3072,len(commands)))
        for cmd in commands:
            assert cmd['operation'] in ('WRITE','WRITE_SEQUENTIAL')
            assert cmd['address_bytes']==2 and cmd['data_bytes']==bits and 1<=len(cmd['values'])<=128
            assert cmd['operation']=='WRITE_SEQUENTIAL' or len(cmd['values'])==1
            msg = cmd['register'].to_bytes(2,'big') + b''.join(v.to_bytes(bits,'big') for v in cmd['values'])
            wire.extend(struct.pack('>HH',len(msg),cmd['delay_us'])+msg)
        assert len(wire)<=256*1024
        path=out/f'lens-{lens}-{variant}.bin'
        path.write_bytes(wire)
        print(path.name, len(commands), len(wire))


if __name__ == '__main__':
    ap=argparse.ArgumentParser()
    for arg in ('parser','front','ultra','tele','out'):
        ap.add_argument('--'+arg,type=Path,required=True)
    a=ap.parse_args()
    if not __debug__:
        raise RuntimeError('Assertions required')
    module=runpy.run_path(str(a.parser))['StockModule']
    a.out.mkdir(parents=True,exist_ok=True)
    generate(module(a.front),1,1,1,0x504d,4096,a.out)
    generate(module(a.ultra),3,1,2,0x38e5,4096,a.out)
    generate(module(a.tele),4,4,2,0x1b7e,4080,a.out)
