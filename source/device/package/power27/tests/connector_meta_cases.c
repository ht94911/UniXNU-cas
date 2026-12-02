/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The actual OS4 PD getters request one byte for CID/plugin, not TYPEC mode.
 * Exercise the real broker's request, reply and source invalidation path. */
#include "NezhaPowerControl.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void old_fields_fresh(NpPowerControl *c,uint64_t now)
{
    for(unsigned i=0;i<NP_META_SNAPSHOT_COUNT;++i)
        c->meta[i]=(NpMeta){.valid=1,.at_ms=now};
}
static void setup(NpPowerControl *c,int enabled)
{
    np_control_init(c,5);np_control_link(c,19,1);
    np_control_connector_policy_enable(c,enabled);
    old_fields_fresh(c,1000);
}
static NpAuxCommand cid_read(NpPowerControl *c,uint64_t now)
{
    NpAuxCommand cmd={0};old_fields_fresh(c,now);
    assert(np_control_next(c,now,&cmd)==1);
    assert(!cmd.write&&!cmd.control&&cmd.index==NP_META_CID);
    assert(cmd.property==0x21022&&cmd.reply_bytes==1);
    return cmd;
}
static void passed(const char *name){printf("PASS %s\n",name);}
int main(void)
{
    NpPowerControl c;NpAuxCommand cmd;uint8_t no=0,yes=1,bad=2;
    setup(&c,1);cmd=cid_read(&c,1000);
    assert(!np_control_complete(&c,&cmd,0,&no,1,1010));
    assert(c.meta[NP_META_CID].valid&&c.meta[NP_META_CID].value==0&&
        c.meta[NP_META_CID].at_ms==1010&&!c.meta[NP_META_CID].error);
    old_fields_fresh(&c,1050);
    assert(np_control_next(&c,1050,&cmd)==1);
    assert(!cmd.write&&!cmd.control&&cmd.index==NP_META_OTG_PLUGIN&&
        cmd.property==0x21023&&cmd.reply_bytes==1);
    assert(!np_control_complete(&c,&cmd,0,&yes,1,1060));
    assert(c.meta[NP_META_OTG_PLUGIN].valid&&c.meta[NP_META_OTG_PLUGIN].value==1);
    passed("distinct-one-byte-CID-and-plugin-reads");

    setup(&c,1);cmd=cid_read(&c,1000);
    assert(np_control_complete(&c,&cmd,0,0,0,1010)<0);
    assert(!c.meta[NP_META_CID].valid&&c.meta[NP_META_CID].error==-3);
    passed("empty-reply-does-not-publish-valid-false");

    setup(&c,1);cmd=cid_read(&c,1000);
    assert(np_control_complete(&c,&cmd,0,&bad,1,1010)<0);
    assert(!c.meta[NP_META_CID].valid&&c.meta[NP_META_CID].value==2&&
        c.meta[NP_META_CID].error==-4);
    passed("nonboolean-byte-retains-error");

    setup(&c,1);cmd=cid_read(&c,1000);np_control_source_event(&c);
    assert(np_control_complete(&c,&cmd,0,&no,1,1010)<0);
    assert(!c.meta[NP_META_CID].valid&&!c.meta[NP_META_CID].retry_ms);
    passed("old-source-false-cannot-enter-new-source");

    setup(&c,1);cmd=cid_read(&c,1000);
    assert(!np_control_complete(&c,&cmd,0,&no,1,1010));
    c.meta[NP_META_OTG_PLUGIN]=(NpMeta){.valid=1,.value=0,.at_ms=1010};
    np_control_link(&c,20,1);
    assert(!c.meta[NP_META_CID].valid&&!c.meta[NP_META_OTG_PLUGIN].valid&&
        !c.source_online_valid&&!c.source_online_at_ms);
    passed("link-epoch-invalidates-both-independent-inputs");

    setup(&c,0);assert(!c.connector_policy_enabled);
    assert(!np_control_next(&c,1000,&cmd));
    np_control_init(&c,2);np_control_link(&c,19,1);
    np_control_connector_policy_enable(&c,1);old_fields_fresh(&c,1000);
    assert(!c.connector_policy_enabled&&!np_control_next(&c,1000,&cmd));
    passed("unchanged-modes-keep-fourteen-read-slots");

    setup(&c,1);cmd=cid_read(&c,1000);
    assert(!np_control_complete(&c,&cmd,0,&no,1,1010));
    c.meta[NP_META_OTG_PLUGIN]=(NpMeta){.valid=1,.at_ms=2100};
    cmd=cid_read(&c,2100);
    assert(!np_control_complete(&c,&cmd,0,&yes,1,2110));
    assert(c.meta[NP_META_CID].value==1&&c.meta[NP_META_CID].at_ms==2110);
    passed("connector-input-uses-one-second-refresh");

    setup(&c,1);assert(np_control_usb_type(&c,1,3,1100)>=0);
    assert(c.source_online_valid&&c.source_online==1&&c.source_online_at_ms==1100);
    NpSnapshot s={0};NpPump pump={0};
    np_control_sample(&c,&s,&pump,0,1200);
    assert(c.source_online_at_ms==1100);
    s.valid=NP_BIT(NP_EXTERNAL);s.external=0;
    np_control_sample(&c,&s,&pump,0,1300);
    assert(c.source_online_valid&&!c.source_online&&c.source_online_at_ms==1300);
    passed("USB-online-time-requires-an-actual-online-reading");
    puts("CONNECTOR_META_CASES=8");return 0;
}
