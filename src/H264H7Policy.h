// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure registration policy & helper for H264H7.videoencoder (testable on host with ASan/UBSan).
#ifndef NEZHA_H264H7_LOGIC_H
#define NEZHA_H264H7_LOGIC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    bool register_sw;
    bool register_hw_fallback;
} NezhaH264H7Policy;

static inline bool nezha_h264h7_is_camera_process(const char *process)
{
    if (!process || !process[0])
        return false;
    return strcmp(process, "cameracaptured") == 0 || strcmp(process, "Camera") == 0;
}

static inline bool nezha_h264h7_skips_hw_fallback(const char *process)
{
    static const char *const kExact[] = {
        "cameracaptured",
        "Camera",
        "mediaserverd",
        "mediaplaybackd",
        "replayd",
        "avconferenced",
        "MobileSafari",
        "SafariViewService",
    };
    if (!process || !process[0])
        return true;
    for (size_t i = 0; i < sizeof(kExact) / sizeof(kExact[0]); ++i) {
        if (strcmp(process, kExact[i]) == 0)
            return true;
    }
    return strncmp(process, "com.apple.WebKit.", 17) == 0;
}

static inline NezhaH264H7Policy nezha_h264h7_policy_for_process(const char *process)
{
    NezhaH264H7Policy p = {false, false};
    /* Camera 186 already registers its own software HEVC encoder inside cameracaptured
     * via NezhaCameraPhotoCodec.h and relies on JPEG/camera-specific codec selection. */
    if (nezha_h264h7_is_camera_process(process))
        return p;
    p.register_sw = true;
    p.register_hw_fallback = !nezha_h264h7_skips_hw_fallback(process);
    return p;
}

#endif
