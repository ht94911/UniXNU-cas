"""Exercise the actual two private PHY tables on host without embedding them in Git."""
import json,pathlib,sys,subprocess,tempfile
for phy,file in zip((2,4),sys.argv[1:],strict=True):
    d=json.loads(pathlib.Path(file).read_text())
    assert d['control']==('ctrl_reg_2_4_0' if phy==2 else 'ctrl_reg_2_4_0_1')
    code=['#include "NezhaCameraCsiphy24.h"','#include <assert.h>']
    args=[]
    for k in ('common','reset_enter','reset_exit','dphy','dphy_clock'):
        regs=d[k]['registers']
        rows=','.join('{%d,%d,%d,%d}'%(r['offset'],r['value'],r['delay_us'],r['kind']) for r in regs)
        code.append('static const struct NezhaCameraPhyRegister %s[]={%s};'%(k,rows))
        args.append('{%s,%d}'%(k,len(regs)))
    code.append('static struct NzDphyProfile profile={%s,%d,%d,%d,false};'%(','.join(args),phy,int(phy==4),26 if phy==2 else 36))
    code.append("""
static unsigned mmio[0x1200/4];
static uint32_t read32(void *v,uint32_t o){(void)v;assert(o<0x1200);return mmio[o/4];}
static void write32(void *v,uint32_t o,uint32_t a){(void)v;assert(o<0x1200);mmio[o/4]=a;}
static void wait(void *v,unsigned t){(void)v;assert(t<1001);}
int main(void) {
    struct NezhaCameraCsiphy24Io io={{0,read32,write32,wait},wait};
    struct NezhaCameraCsiphy24State state={0};
    profile.revision^=1;
    assert(!nz_dphy_start(&io,&profile,&state) && !state.reset_owned);
    profile.revision^=1;
    assert(!nz_dphy_start(&io,&profile,&state) && state.reset_owned);
    assert(nz_dphy_stop(&io,&profile,&state));
    mmio[0x1184/4]=128;
    assert(nz_dphy_start(&io,&profile,&state));
    assert(mmio[0x1014/4]==0xd5 && mmio[0x108c/4]==0 && mmio[0xe28/4]==4);
    for(unsigned i=0;i<4;++i) assert(mmio[(0x400*i+8)/4]==profile.settle_count);
    assert(!nz_dphy_start(&io,&profile,&state));
    mmio[0x1014/4]=0xff;
    assert(!nz_dphy_stop(&io,&profile,&state) && mmio[0x1014/4]==0xff);
    mmio[0x1014/4]=0xd5;
    assert(nz_dphy_stop(&io,&profile,&state) && !mmio[0x1014/4]);
}
""")
    with tempfile.TemporaryDirectory() as tmp:
        exe=pathlib.Path(tmp)/'test'
        subprocess.run(['gcc','-Wall','-Wextra','-Werror','-I.','-fsanitize=address,undefined',
            '-fno-sanitize-recover=all','NezhaCameraCsiphy24.c','-x','c','-','-o',exe],
            input='\n'.join(code).encode(),check=True)
        subprocess.run([exe],check=True)
    print('PASS PHY',phy,d['control'])
