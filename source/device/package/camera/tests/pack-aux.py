"""Create per-lens private NZP1 slots after source-only kernel compilation."""
import argparse
import hashlib
import json
from pathlib import Path
import struct


def slot(lens,variant,root,table):
    phy,width,chip,bayer,settle,revision={
        1:(2,4096,0x504d,0,26,'ctrl_reg_2_4_0'),
        3:(4,4096,0x38e5,1,36,'ctrl_reg_2_4_0_1'),
        4:(3,4080,0x1b7e,3,36,'ctrl_reg_2_4_0_1')
    }[lens]
    j=json.loads(table.read_text())
    assert j['source_sha256']=='4ca5c4f33f14193cd6a8505a0be4e287a8ca80b45452af5230c415710ed18881'
    assert j['control']==revision
    if lens==4:
        assert j['requested_data_rate']==6741504000 and j['selected']['max_data_rate']>=6741504000
        assert variant in (0,1,2)
    else:
        assert variant==0
    program=(root/f'lens-{lens}-{variant}.bin').read_bytes()
    assert program[:4]==b'NZL1' and program[4]==lens and program[7]==variant
    count=[]
    binary=bytearray()
    for name in ('common','reset_enter','reset_exit',*(['cphy','selected'] if lens==4 else ['dphy','dphy_clock'])):
        t=j[name]
        raw=b''.join(struct.pack('<4I',*(row[k] for k in ('offset','value','delay_us','kind'))) for row in t['registers'])
        assert hashlib.sha256(raw).hexdigest()==t['sha256']
        count.append(len(t['registers']))
        binary.extend(raw)
    header=struct.pack('<4s15I',b'NZP1',lens,variant,phy,settle,width,3072,chip,bayer,*count,len(program),64+len(binary))
    data=header+binary+program
    assert len(data)<=65536
    return data.ljust(65536,b'\0')


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('--profiles',required=True,type=Path)
    ap.add_argument('--front',type=Path)
    ap.add_argument('--ultra',type=Path)
    ap.add_argument('--tele',type=Path)
    ap.add_argument('--verified-tele-variant',type=int,choices=[0,1,2])
    ap.add_argument('--out',required=True,type=Path)
    args=ap.parse_args()
    if not __debug__ or bool(args.tele)!=(args.verified_tele_variant is not None):
        raise RuntimeError('HPE requires an explicit hardware-matched variant')
    data=b''.join(slot(i,v,args.profiles,t) if t else bytes(65536) for i,v,t in
        [(1,0,args.front),(3,0,args.ultra),(4,args.verified_tele_variant,args.tele)])
    args.out.write_bytes(data)
    print(len(data),hashlib.sha256(data).hexdigest())
