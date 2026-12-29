// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "../src/H264H7Policy.h"

int main(void)
{
    /* Camera processes must stay 100% untouched. */
    NezhaH264H7Policy p = nezha_h264h7_policy_for_process("cameracaptured");
    assert(!p.register_sw && !p.register_hw_fallback);
    p = nezha_h264h7_policy_for_process("Camera");
    assert(!p.register_sw && !p.register_hw_fallback);

    /* videocodecd, WeChat, chronod, Photos, SpringBoard get both SW and HW-fallback slots. */
    const char *both_procs[] = {
        "videocodecd", "WeChat", "chronod", "MobileSlideShow",
        "assetsd", "photolibraryd", "SpringBoard", "QuickLookUIService"
    };
    for (size_t i = 0; i < sizeof(both_procs) / sizeof(both_procs[0]); ++i) {
        p = nezha_h264h7_policy_for_process(both_procs[i]);
        assert(p.register_sw && p.register_hw_fallback);
    }

    /* Real-time video recording / streaming processes get SW only (no HW fallback spoof). */
    const char *sw_only_procs[] = {
        "mediaserverd", "mediaplaybackd", "replayd", "avconferenced",
        "MobileSafari", "SafariViewService",
        "com.apple.WebKit.WebContent", "com.apple.WebKit.GPU"
    };
    for (size_t i = 0; i < sizeof(sw_only_procs) / sizeof(sw_only_procs[0]); ++i) {
        p = nezha_h264h7_policy_for_process(sw_only_procs[i]);
        assert(p.register_sw && !p.register_hw_fallback);
    }

    /* Null / empty proc name safely gets SW only, no HW fallback. */
    p = nezha_h264h7_policy_for_process(NULL);
    assert(p.register_sw && !p.register_hw_fallback);
    p = nezha_h264h7_policy_for_process("");
    assert(p.register_sw && !p.register_hw_fallback);

    printf("test_h264h7_policy: ALL PASS\n");
    return 0;
}
