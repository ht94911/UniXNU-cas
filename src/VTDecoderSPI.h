// SPDX-License-Identifier: BSD-2-Clause-Patent
// VideoToolbox's decoder plug-in interface (exported by VideoToolbox and CoreMedia, not in the SDK headers).
// PAC discriminators and layouts verified directly against iPhone14,4 iOS 27 (24A446)
// /System/Library/VideoDecoders/AVD.videodecoder and /System/Library/Frameworks/VideoToolbox.framework/VideoToolbox.
#ifndef VT_DECODER_SPI_H
#define VT_DECODER_SPI_H
#include <stddef.h>
#include <stdint.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#if defined(__arm64e__)
#include <ptrauth.h>
#define NEZHA_VT_IA(disc) __ptrauth(ptrauth_key_asia, 1, disc)
#define NEZHA_VT_DA(disc) __ptrauth(ptrauth_key_asda, 1, disc)
#else
#define NEZHA_VT_IA(disc)
#define NEZHA_VT_DA(disc)
#endif

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef struct OpaqueCMBaseClass *CMBaseClassID;
typedef struct OpaqueVTVideoDecoderSession *VTVideoDecoderSession;
typedef struct OpaqueVTVideoDecoderFrame *VTVideoDecoderFrame;
typedef CMBaseObjectRef VTVideoDecoderRef;
typedef struct OpaqueVTTileDecoderSession *VTTileDecoderSession;

typedef struct {
    uint64_t version;
    size_t derivedStorageSize;
    Boolean (*equal)(CMBaseObjectRef, CMBaseObjectRef);
    OSStatus (* NEZHA_VT_IA(0x3af8) invalidate)(CMBaseObjectRef);
    void (* NEZHA_VT_IA(0x5680) finalize)(CMBaseObjectRef);
    CFStringRef (* NEZHA_VT_IA(0xf18e) copyDebugDescription)(CMBaseObjectRef);
    OSStatus (* NEZHA_VT_IA(0x9725) copyProperty)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
    OSStatus (* NEZHA_VT_IA(0x2724) setProperty)(CMBaseObjectRef, CFStringRef, CFTypeRef);
    OSStatus (*notificationBarrier)(CMBaseObjectRef);
    const void *protocolTable;
    uint64_t reserved[2];
} VTPluginBaseClass;

typedef struct {
    uint64_t version;
    OSStatus (* NEZHA_VT_IA(0x7be9) startSession)(VTVideoDecoderRef, VTVideoDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (* NEZHA_VT_IA(0xaf83) decodeFrame)(VTVideoDecoderRef, VTVideoDecoderFrame, CMSampleBufferRef, VTDecodeFrameFlags,
                                                 VTDecodeInfoFlags *);
    OSStatus (* NEZHA_VT_IA(0x50eb) copySupportedPropertyDictionary)(VTVideoDecoderRef, CFDictionaryRef *);
    OSStatus (* NEZHA_VT_IA(0x2568) setProperties)(VTVideoDecoderRef, CFDictionaryRef);
    OSStatus (* NEZHA_VT_IA(0xb0f8) copySerializableProperties)(VTVideoDecoderRef, CFAllocatorRef, CFDictionaryRef *);
    Boolean  (* NEZHA_VT_IA(0x3f3c) canAcceptFormatDescription)(VTVideoDecoderRef, CMVideoFormatDescriptionRef);
    OSStatus (* NEZHA_VT_IA(0xbfc3) finishDelayedFrames)(VTVideoDecoderRef);
    OSStatus (* NEZHA_VT_IA(0x9605) startTileSession)(VTVideoDecoderRef, VTTileDecoderSession, CMVideoFormatDescriptionRef);
    OSStatus (* NEZHA_VT_IA(0xba86) decodeTile)(VTVideoDecoderRef, int64_t frameID, CMSampleBufferRef, VTInt32Point tile, VTInt32Size size,
                                                CVPixelBufferRef destination, VTInt32Point offset, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (* NEZHA_VT_IA(0xecdb) finishDelayedTiles)(VTVideoDecoderRef);
    OSStatus (* NEZHA_VT_IA(0x7cd3) reservedV4)(VTVideoDecoderRef);
} VTPluginDecoderClass;

typedef struct {
    const void *reserved;
    const VTPluginBaseClass * NEZHA_VT_DA(0xb911) baseClass;
    const VTPluginDecoderClass * NEZHA_VT_DA(0x2356) decoderClass;
} VTPluginDecoderVTable;

_Static_assert(sizeof(VTPluginBaseClass) == 0x60, "24A446 CMBaseClass size");
_Static_assert(offsetof(VTPluginBaseClass, derivedStorageSize) == 0x8, "CMBaseClass");
_Static_assert(offsetof(VTPluginBaseClass, invalidate) == 0x18, "CMBaseClass");
_Static_assert(offsetof(VTPluginBaseClass, finalize) == 0x20, "CMBaseClass");
_Static_assert(offsetof(VTPluginBaseClass, copyProperty) == 0x30, "CMBaseClass");
_Static_assert(offsetof(VTPluginBaseClass, setProperty) == 0x38, "CMBaseClass");
_Static_assert(sizeof(VTPluginDecoderClass) == 0x60, "24A446 VTVideoDecoderClass size");
_Static_assert(offsetof(VTPluginDecoderClass, startSession) == 0x08, "VTVideoDecoderClass");
_Static_assert(offsetof(VTPluginDecoderClass, decodeFrame) == 0x10, "VTVideoDecoderClass");
_Static_assert(offsetof(VTPluginDecoderClass, canAcceptFormatDescription) == 0x30, "VTVideoDecoderClass");
_Static_assert(offsetof(VTPluginDecoderClass, finishDelayedFrames) == 0x38, "VTVideoDecoderClass");
_Static_assert(offsetof(VTPluginDecoderClass, startTileSession) == 0x40, "VTVideoDecoderClass v3");
_Static_assert(offsetof(VTPluginDecoderClass, decodeTile) == 0x48, "VTVideoDecoderClass v3");
_Static_assert(offsetof(VTPluginDecoderClass, finishDelayedTiles) == 0x50, "VTVideoDecoderClass v3");
_Static_assert(offsetof(VTPluginDecoderClass, reservedV4) == 0x58, "VTVideoDecoderClass v4");
_Static_assert(sizeof(VTPluginDecoderVTable) == 0x18, "24A446 VTPluginDecoderVTable size");
_Static_assert(sizeof(VTInt32Point) == 8 && sizeof(VTInt32Size) == 8, "VTBase.h's, one register each by value");

typedef OSStatus (*VTDecoderCreateInstance)(FourCharCode codecType, CFAllocatorRef allocator, VTVideoDecoderRef *out);

extern OSStatus VTRegisterVideoDecoder(FourCharCode codecType, VTDecoderCreateInstance create);
extern CMBaseClassID VTVideoDecoderGetClassID(void);
extern OSStatus CMDerivedObjectCreate(CFAllocatorRef allocator, const void *vtable, CMBaseClassID classID,
                                      CMBaseObjectRef *out);
extern void *CMBaseObjectGetDerivedStorage(CMBaseObjectRef object);
extern const void *CMBaseObjectGetVTable(CMBaseObjectRef object);
extern CMBaseObjectRef VTVideoDecoderGetCMBaseObject(VTVideoDecoderRef decoder);

extern const CFStringRef kVTVideoDecoder_IsHardwareAccelerated;
extern const CFStringRef kVTVideoDecoderInfo_Rating;
extern OSStatus VTRegisterVideoDecoderWithInfo(FourCharCode codecType, CFDictionaryRef info,
                                               VTDecoderCreateInstance create);
extern OSStatus VTSelectAndCreateVideoDecoderInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                                      CFDictionaryRef specification, VTVideoDecoderRef *out);

extern OSStatus VTDecoderSessionSetPixelBufferAttributes(VTVideoDecoderSession session, CFDictionaryRef attributes);
extern OSStatus VTDecoderSessionCreatePixelBuffer(VTVideoDecoderSession session, VTVideoDecoderFrame frame,
                                                  CVPixelBufferRef *out);
extern OSStatus VTDecoderSessionEmitDecodedFrame(VTVideoDecoderSession session, VTVideoDecoderFrame frame,
                                                 OSStatus status, VTDecodeInfoFlags infoFlags,
                                                 CVImageBufferRef imageBuffer);

#undef NEZHA_VT_IA
#undef NEZHA_VT_DA
#endif
