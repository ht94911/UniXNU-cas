// SPDX-License-Identifier: BSD-2-Clause-Patent
// H264H7.videoencoder: registers Apple's built-in VCPHEVC.videocodec software HEVC encoder
// (which natively implements VTTileCompressionSession for HEIC still-image tile encoding)
// via VideoToolbox's native disk plugin slot /System/Library/VideoEncoders/H264H7.videoencoder.
//
// Background (24A446 dyld_shared_cache_arm64e disassembly):
//   - VTLoadVideoEncoders() unconditionally calls loader_helper() on:
//       /System/Library/VideoCodecs/VCPHEVC.videocodec  -> VCPHEVCRegisterEncoder (a 1-insn RET on iPhone14,4)
//       /System/Library/VideoEncoders/H264H7.videoencoder -> H264H7EncoderRegister (not in dyld cache -> loaded from disk)
//   - VCPHEVC.videocodec exports HEVCVideoEncoder_CreateInstance(codecType, allocator, encoderOut)
//     and implements full StartTileSession support for VTTileCompressionSession.
//   - Without this registration, videocodecd has no 'hvc1' encoder at all, causing ImageIO/CMPhoto
//     HEIC saves (WeChat, chronod, Photos, etc.) to fail with -12908 / -12782.
//   - Both entries use VTRating = 0 so any Iris VPU 4.0 hardware video encoder (VTRating = 500)
//     always wins full-frame video encode, while HEIC tile sessions cleanly use VCPHEVC.
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <os/log.h>
#include <stdint.h>
#include <stdlib.h>

#include "H264H7Policy.h"

typedef OSStatus (*VTCreateEncoderInstance)(FourCharCode codecType, CFAllocatorRef allocator, void **encoderOut);
typedef OSStatus (*VTRegisterEncoderWithInfo)(FourCharCode codecType, CFDictionaryRef info, VTCreateEncoderInstance create);

__attribute__((visibility("default"))) void H264H7EncoderRegister(void);

static CFDictionaryRef build_encoder_info(
    CFStringRef impl_id,
    CFStringRef display_name,
    bool hardware_accelerated,
    CFStringRef key_enc_id,
    CFStringRef key_enc_name,
    CFStringRef key_list_enc_name,
    CFStringRef key_codec_name,
    CFStringRef key_vt_hw,
    CFStringRef key_list_hw,
    CFStringRef key_rating,
    CFStringRef key_tiled)
{
    int32_t zero_rating = 0;
    CFNumberRef rating_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &zero_rating);
    if (!rating_num)
        return NULL;

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 10, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) {
        CFRelease(rating_num);
        return NULL;
    }

    CFBooleanRef hw_val = hardware_accelerated ? kCFBooleanTrue : kCFBooleanFalse;
    CFDictionarySetValue(dict, CFSTR("CMClassImplementationID"), impl_id);
    if (key_enc_id)
        CFDictionarySetValue(dict, key_enc_id, impl_id);
    if (key_enc_name)
        CFDictionarySetValue(dict, key_enc_name, display_name);
    if (key_list_enc_name)
        CFDictionarySetValue(dict, key_list_enc_name, display_name);
    if (key_codec_name)
        CFDictionarySetValue(dict, key_codec_name, CFSTR("HEVC"));
    if (key_vt_hw)
        CFDictionarySetValue(dict, key_vt_hw, hw_val);
    if (key_list_hw)
        CFDictionarySetValue(dict, key_list_hw, hw_val);
    if (key_rating)
        CFDictionarySetValue(dict, key_rating, rating_num);
    if (key_tiled)
        CFDictionarySetValue(dict, key_tiled, kCFBooleanTrue);

    CFRelease(rating_num);
    return dict;
}

void H264H7EncoderRegister(void)
{
    const char *process = getprogname();
    const NezhaH264H7Policy policy = nezha_h264h7_policy_for_process(process);
    if (!policy.register_sw && !policy.register_hw_fallback)
        return;

    os_log_t log = os_log_create("com.nezha.iris", "H264H7");

    /* Keep both handles loaded for the process lifetime because VideoToolbox retains
     * the HEVCVideoEncoder_CreateInstance function pointer. */
    void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
    VTCreateEncoderInstance create = codec ? (VTCreateEncoderInstance)dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
    VTRegisterEncoderWithInfo reg = vt ? (VTRegisterEncoderWithInfo)dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;

    const CFStringRef *k_enc_id = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
    const CFStringRef *k_enc_name = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoder_EncoderNameKey") : NULL;
    const CFStringRef *k_list_enc_name = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
    const CFStringRef *k_codec_name = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoder_CodecNameKey") : NULL;
    const CFStringRef *k_vt_hw = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoder_IsHardwareAccelerated") : NULL;
    const CFStringRef *k_list_hw = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;
    const CFStringRef *k_rating = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoder_Rating") : NULL;
    const CFStringRef *k_tiled = vt ? (const CFStringRef *)dlsym(vt, "kVTVideoEncoder_SupportsTiledCompression") : NULL;

    if (!create || !reg || !k_vt_hw || !*k_vt_hw) {
        os_log_error(log, "H264H7: missing symbol in proc=%{public}s (codec=%d vt=%d create=%d reg=%d hw_key=%d)",
                     process ? process : "(null)", codec != NULL, vt != NULL,
                     create != NULL, reg != NULL, (k_vt_hw && *k_vt_hw));
        return;
    }

    const FourCharCode kHvc1 = 0x68766331u; /* 'hvc1' */
    OSStatus sw_status = 0;
    OSStatus hw_status = 0;

    if (policy.register_sw) {
        CFDictionaryRef sw_info = build_encoder_info(
            CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"),
            CFSTR("HEVC (VCPHEVC, software)"),
            false,
            k_enc_id ? *k_enc_id : NULL,
            k_enc_name ? *k_enc_name : NULL,
            k_list_enc_name ? *k_list_enc_name : NULL,
            k_codec_name ? *k_codec_name : NULL,
            *k_vt_hw,
            k_list_hw ? *k_list_hw : NULL,
            k_rating ? *k_rating : NULL,
            k_tiled ? *k_tiled : NULL);
        if (sw_info) {
            sw_status = reg(kHvc1, sw_info, create);
            CFRelease(sw_info);
        } else {
            sw_status = -12786;
        }
    }

    if (policy.register_hw_fallback) {
        CFDictionaryRef hw_info = build_encoder_info(
            CFSTR("com.nezha.videotoolbox.videoencoder.hevc.vcp.hwfallback"),
            CFSTR("HEVC (VCPHEVC, tile fallback)"),
            true,
            k_enc_id ? *k_enc_id : NULL,
            k_enc_name ? *k_enc_name : NULL,
            k_list_enc_name ? *k_list_enc_name : NULL,
            k_codec_name ? *k_codec_name : NULL,
            *k_vt_hw,
            k_list_hw ? *k_list_hw : NULL,
            k_rating ? *k_rating : NULL,
            k_tiled ? *k_tiled : NULL);
        if (hw_info) {
            hw_status = reg(kHvc1, hw_info, create);
            CFRelease(hw_info);
        } else {
            hw_status = -12786;
        }
    }

    if (sw_status != 0 || hw_status != 0) {
        os_log_error(log, "H264H7: proc=%{public}s sw=%d(rc=%d) hw_fb=%d(rc=%d)",
                     process ? process : "(null)",
                     policy.register_sw, (int)sw_status,
                     policy.register_hw_fallback, (int)hw_status);
    } else {
        os_log(log, "H264H7: registered VCPHEVC 'hvc1' in proc=%{public}s sw=%d hw_fb=%d",
               process ? process : "(null)",
               policy.register_sw, policy.register_hw_fallback);
    }
}
