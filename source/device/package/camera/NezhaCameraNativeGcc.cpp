/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaCameraNativeGcc.h"
#include "Sm8850ResourcesNative.h"

namespace {
bool camera_gate(uint32_t offset)
{
    return offset == 0x26004 || offset == 0x2603c || offset == 0xa0004 ||
        offset == 0x26014 || offset == 0x26028;
}

uint32_t read(void *cookie, uint32_t offset)
{
    if (!camera_gate(offset) || sm8850_apps_config_lock()) {
        return UINT32_MAX;
    }
    auto *common = static_cast<Sm8850Resources *>(cookie);
    uint32_t word;
    const int error = common->io.read32(common->io.context, Sm8850Gcc, offset, &word);
    sm8850_apps_config_unlock();
    return error == 0 ? word : UINT32_MAX;
}

bool update(void *cookie, uint32_t offset, bool enabled)
{
    if (!camera_gate(offset) || sm8850_apps_config_lock()) {
        return false;
    }
    auto *common = static_cast<Sm8850Resources *>(cookie);
    const int result = sm8850_gcc_update(common, offset, 1, 1, enabled ? 1u : 0u);
    sm8850_apps_config_unlock();
    return result == Sm8850Okay;
}
}

bool nezha_camera_native_gcc(NezhaCameraGccIo *io)
{
    if (!io) {
        return false;
    }
    auto *common = sm8850_native_resources();
    if (!common) {
        return false;
    }
    *io = {common, read, update};
    return true;
}

namespace {
constexpr unsigned QupVote=0x52010;
bool qup_set(void *cookie,unsigned mask,unsigned *owned)
{
    if (!owned || (mask!=0x1f && mask!=0x2f) || sm8850_apps_config_lock()) return false;
    auto *c=static_cast<Sm8850Resources *>(cookie);
    uint32_t prev=0;
    bool ok=!c->io.read32(c->io.context,Sm8850Gcc,QupVote,&prev) && prev!=UINT32_MAX;
    if (ok) {
        *owned=mask&~prev;
        if (*owned) ok=sm8850_gcc_update(c,QupVote,mask,*owned,*owned)==Sm8850Okay;
    }
    sm8850_apps_config_unlock();
    return ok;
}
bool qup_clear(void *cookie,unsigned bits)
{
    if (!bits || (bits&~0x3fu) || sm8850_apps_config_lock()) return false;
    auto *c=static_cast<Sm8850Resources *>(cookie);
    uint32_t now=0;
    bool ok=!c->io.read32(c->io.context,Sm8850Gcc,QupVote,&now) && now!=UINT32_MAX;
    /* If a new consumer voted another engine, leave the shared wrapper on. */
    if (ok) {
        if (now&~bits&0xff0u) bits&=~0xfu;
        if (bits) ok=sm8850_gcc_update(c,QupVote,bits,bits,0)==Sm8850Okay;
    }
    sm8850_apps_config_unlock();
    return ok;
}
uint32_t qup_read(void *cookie,unsigned off)
{
    auto clock_field=[](unsigned r) {
        return r==4 || r==0x14 || (r>=0x1c && r<=0x38 && !(r&3u));
    };
    if (!clock_field(off-0x1e014u) && !clock_field(off-0x1e150u) &&
        off!=0x232a0 && off!=0x2329c && off!=0x23298 && off!=0x232b4 &&
        off!=0x1e140 && off!=0x1e004) return UINT32_MAX;
    if (sm8850_apps_config_lock()) return UINT32_MAX;
    auto *c=static_cast<Sm8850Resources *>(cookie);
    uint32_t v=0;
    int rc=c->io.read32(c->io.context,Sm8850Gcc,off,&v);
    sm8850_apps_config_unlock();
    return rc?UINT32_MAX:v;
}
}
bool nz_native_qup(NzQupVote *io,void (*wait_ms)(void *,unsigned))
{
    auto *c=sm8850_native_resources();
    if (!io || !wait_ms || !c) return false;
    *io={c,qup_set,qup_clear,qup_read,wait_ms};
    return true;
}
