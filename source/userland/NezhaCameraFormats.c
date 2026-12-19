/* SPDX-License-Identifier: MIT */
#include "NezhaCameraFormats.h"
#include <CoreMedia/CoreMedia.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* FormatDescription and scaler keys follow HakiOS f128f1d camera_device.c.
 * Actual dimensions/rate/CFA/binning are nezha's stock sensor modes. The
 * 24A446 source parser's crop keys were checked in the selected cache. */
static bool put_number(CFMutableDictionaryRef d, CFStringRef key, double value)
{
    CFNumberRef n=CFNumberCreate(NULL,kCFNumberDoubleType,&value);
    if (!n) return false;
    CFDictionarySetValue(d,key,n);
    CFRelease(n);
    return true;
}

static CFMutableDictionaryRef dictionary(void)
{
    return CFDictionaryCreateMutable(NULL,0,&kCFTypeDictionaryKeyCallBacks,
        &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef output_format(uint32_t width, uint32_t height)
{
    CFMutableDictionaryRef d=dictionary();
    if (!d) return NULL;
    const double codes[]={0x42475241,0x34323066,0x34323076};
    CFNumberRef n[3]={NULL,NULL,NULL};
    bool complete=true;
    for (unsigned i=0;i<3;++i) {
        n[i]=CFNumberCreate(NULL,kCFNumberDoubleType,&codes[i]);
        complete=complete && n[i]!=NULL;
    }
    CFArrayRef formats=complete ?
        CFArrayCreate(NULL,(const void **)n,3,&kCFTypeArrayCallBacks) : NULL;
    for (unsigned i=0;i<3;++i) if (n[i]) CFRelease(n[i]);
    if (!formats) { CFRelease(d);return NULL; }
    CFDictionarySetValue(d,CFSTR("SupportedPixelFormats"),formats);
    CFRelease(formats);
    if (!put_number(d,CFSTR("NativeWidth"),(double)width) ||
        !put_number(d,CFSTR("NativeHeight"),(double)height) ||
        !put_number(d,CFSTR("MaxDownscaleFactor"),32) ||
        !put_number(d,CFSTR("MaxScaleFactor"),1) ||
        !put_number(d,CFSTR("MinScaleFactor"),1.0/32) ||
        !put_number(d,CFSTR("OutputWidthAlignmentRequirement"),2)) {
        CFRelease(d);return NULL;
    }
    return d;
}

CFArrayRef nezha_camera_formats_for_size(uint32_t width, uint32_t height, double fov)
{
    CFMutableDictionaryRef d=dictionary(),outputs=dictionary();
    CMVideoFormatDescriptionRef description=NULL;
    CFDictionaryRef output=output_format(width,height);
    CFArrayRef result=NULL;
    if (!d || !outputs || !output ||
        CMVideoFormatDescriptionCreate(NULL,0x34323066,(int32_t)width,(int32_t)height,NULL,&description) || !description)
        goto done;
    CFDictionarySetValue(d,CFSTR("FormatDescription"),description);
    {
        char name_buf[64];
        snprintf(name_buf,sizeof(name_buf),"nezha-sensor-%ux%u-30",width,height);
        CFStringRef name=CFStringCreateWithCString(NULL,name_buf,kCFStringEncodingUTF8);
        if (!name) goto done;
        CFDictionarySetValue(d,CFSTR("Name"),name);
        CFRelease(name);
    }
    CFDictionarySetValue(d,CFSTR("VideoIsBinned"),kCFBooleanTrue);
    static const char *const dimensions[]={"SensorWidth","SensorHeight","VideoMaxWidth","VideoMaxHeight",
        "SensorCropWidth","SensorCropHeight","PreGDCSensorCropWidth","PreGDCSensorCropHeight",
        "PostGDCCropWidth","PostGDCCropHeight","GeometricDistortionCorrectedNativeWidth",
        "GeometricDistortionCorrectedNativeHeight"};
    for (unsigned i=0;i<sizeof(dimensions)/sizeof(dimensions[0]);++i) {
        CFStringRef key=CFStringCreateWithCString(NULL,dimensions[i],kCFStringEncodingUTF8);
        if (!key) goto done;
        const bool ok=put_number(d,key,(i&1) ? (double)height:(double)width);
        CFRelease(key);
        if (!ok) goto done;
    }
    if (!put_number(d,CFSTR("VideoMinFrameRate"),2) ||
        !put_number(d,CFSTR("VideoMaxFrameRate"),30) ||
        !put_number(d,CFSTR("VideoMinIntegrationTime"),100) ||
        !put_number(d,CFSTR("VideoMaxIntegrationTime"),66666) ||
        !put_number(d,CFSTR("ISOBase"),32) ||
        !put_number(d,CFSTR("DefaultAEMaxGain"),64) ||
        !put_number(d,CFSTR("VideoRawBitDepth"),10) ||
        !put_number(d,CFSTR("VideoBinningFactorHorizontal"),2) ||
        !put_number(d,CFSTR("VideoBinningFactorVertical"),2) ||
        !put_number(d,CFSTR("VideoFieldOfView"),fov)) goto done;
    CFDictionarySetValue(d,CFSTR("Experimental"),kCFBooleanFalse);
    CFDictionarySetValue(outputs,CFSTR("PrimaryScaler"),output);
    CFDictionarySetValue(outputs,CFSTR("SecondaryScaler"),output);
    CFDictionarySetValue(outputs,CFSTR("StillImage"),output);
    CFDictionarySetValue(d,CFSTR("SupportedOutputs"),outputs);
    result=CFArrayCreate(NULL,(const void **)&d,1,&kCFTypeArrayCallBacks);
done:
    if (description) CFRelease(description);
    if (output) CFRelease(output);
    if (outputs) CFRelease(outputs);
    if (d) CFRelease(d);
    return result;
}

CFArrayRef nezha_camera_main_formats(void)
{
    return nezha_camera_formats_for_size(4096u,3072u,72.8);
}
