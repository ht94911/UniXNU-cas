/* SPDX-License-Identifier: MIT */
#include "NezhaCameraRpmh.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    struct NezhaCameraRpmh o={.capture_resources=true,.cphy_address=0x44060};
    o.rail[4].address=o.cphy_address;
    assert(nz_select_phy_supply(&o,0) && nz_select_phy_supply(&o,3));
    assert(!nz_select_phy_supply(&o,2) && o.rail[4].address==o.cphy_address);
    o.dphy_address=0x44080;
    o.phy[1].enabled=true;
    assert(!nz_select_phy_supply(&o,4));
    o.phy[1].enabled=false;
    o.phy[1].millivolts=880;
    assert(nz_select_phy_supply(&o,2) && !o.phy[1].millivolts && o.rail[4].address==o.dphy_address);
    o.phy[1].mode_changed=true;
    assert(!nz_select_phy_supply(&o,3));
    o.phy[1].mode_changed=false;
    assert(nz_select_phy_supply(&o,4) && o.rail[4].address==o.dphy_address);
    o.phy[1].millivolts=920;
    assert(!nezha_camera_rpmh_acquire_phy(&o,NezhaCameraPhy0p9));
    assert(!nz_select_phy_supply(&o,5));
    assert(nz_select_phy_supply(&o,0) && o.rail[4].address==o.cphy_address);
    puts("PASS L3I/L3D separation, active vote guard and D-PHY voltage ceiling");
}
