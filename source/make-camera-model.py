#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Write the single measured main-camera model for the 24A446 source matcher.

The structure follows CMCapture's AVCaptureSession model and HakiOS's sensor
format matching. PixelFormatType is intentionally omitted on 8-bit formats to
match stock 24A446 AVCaptureSession.plist: CMCapture defaults them to '420v'
and _csu_createInMemorySourcesArrayFromOnDiskSourcesArray automatically clones
each '420v' format into a companion '420f' format so both video/third-party
presets ('420v') and Photo preset ('420f') resolve cleanly.
"""
import argparse
import copy
from pathlib import Path
import plistlib


def main_camera_model():
    stream = {'SensorWidth': 4096, 'SensorHeight': 3072,
              'MinFrameRate': 2, 'MaxFrameRate': 30, 'AutoFocusSystem': 1,
              'Binned': True}
    outputs = {
        '12MP': {'Width': 4096, 'Height': 3072, 'CaptureStreamFormat': 'Photo'},
        'UHD30': {'Width': 3840, 'Height': 2160, 'CaptureStreamFormat': 'Photo'},
        '1080p30': {'Width': 1920, 'Height': 1080, 'CaptureStreamFormat': 'Photo'},
        '720p30': {'Width': 1280, 'Height': 720, 'CaptureStreamFormat': 'Photo'},
        '540p30': {'Width': 960, 'Height': 540, 'CaptureStreamFormat': 'Photo'},
        '640x480': {'Width': 640, 'Height': 480, 'CaptureStreamFormat': 'Photo'},
        '480x360': {'Width': 480, 'Height': 360, 'CaptureStreamFormat': 'Photo'},
        '352x288': {'Width': 352, 'Height': 288, 'CaptureStreamFormat': 'Photo'},
        '192x144': {'Width': 192, 'Height': 144, 'CaptureStreamFormat': 'Photo'},
    }
    for value in outputs.values():
        value.update(MaxFrameRateOverride=30,
                     VideoStabilizationSupported=False, IrisSupported=False,
                     HDRSupported=False, SISSupported=False,
                     SushiRawSupported=False, DeepFusionSupported=False,
                     SemanticRenderingSupported=False, ZeroShutterLagSupported=False,
                     DeferredPhotoProcessingSupported=False)
    presets = {
        'Common': {'MaxFrameRate': 30, 'MinFrameRate': 2, 'VideoCodec': 'avc1',
                   'VideoCompressionProperties': {'MaxKeyFrameIntervalDuration': 1}},
        'AVCaptureSessionPresetPhoto': {'DeviceFormat': '12MP', 'MinFrameRate': 2, 'MaxFrameRate': 30},
        'AVCaptureSessionPreset3840x2160': {'DeviceFormat': 'UHD30', 'MinFrameRate': 2, 'MaxFrameRate': 30},
        'AVCaptureSessionPreset1920x1080': {'DeviceFormat': '1080p30', 'MinFrameRate': 2, 'MaxFrameRate': 30},
        'AVCaptureSessionPreset1280x720': {'DeviceFormat': '720p30', 'MinFrameRate': 2, 'MaxFrameRate': 30},
        'AVCaptureSessionPreset640x480': {'DeviceFormat': '640x480'},
        'AVCaptureSessionPreset352x288': {'DeviceFormat': '352x288'},
        'AVCaptureSessionPresetMedium': {
            'DeviceFormat': '480x360',
            'VideoCompressionProperties': {'ProfileLevel': 'H264_Baseline_3_0', 'AverageBitRate': 700000},
        },
        'AVCaptureSessionPresetLow': {
            'DeviceFormat': '192x144', 'MinFrameRate': 2, 'MaxFrameRate': 15,
            'VideoCompressionProperties': {'ProfileLevel': 'H264_Baseline_3_0', 'AverageBitRate': 128000},
        },
        'AVCaptureSessionPresetHigh': 'AVCaptureSessionPreset1920x1080',
        'AVCaptureSessionPresetiFrame1280x720': {
            'DeviceFormat': '720p30', 'MinFrameRate': 2, 'MaxFrameRate': 30,
            'VideoCompressionProperties': {
                'MaxKeyFrameInterval': 1, 'ProfileLevel': 'H264_Baseline_4_1',
                'NumberOfSlices': 4, 'AverageBitRate': 40000000,
            },
        },
        'AVCaptureSessionPresetiFrame960x540': {
            'DeviceFormat': '540p30', 'MinFrameRate': 2, 'MaxFrameRate': 30,
            'VideoCompressionProperties': {
                'MaxKeyFrameInterval': 1, 'ProfileLevel': 'H264_Baseline_4_1',
                'NumberOfSlices': 4, 'AverageBitRate': 30000000,
            },
        },
    }
    return {
        'AVCaptureDeviceCommonSettings': {
            'HEVCPreferred': False, 'faceTrackingSupported': False,
            'BackgroundReplacementSupported': False,
            'SemanticRenderingVersion': 0, 'livePhotoVitalityScoringSupported': False,
        },
        'AVCaptureDevices': [{
            'uniqueName': 'Back Camera', 'mediaType': 'vide',
            'hasAutoFocus': True, 'smoothAutoFocusSupported': True,
            'hasFlash': False, 'hasTorch': False, 'visionDataDeliverySupported': False,
            'MultiStream': {'AVCaptureDeviceFormats': outputs,
                            'FigCaptureStreamFormats': {'Photo': stream},
                            'AVCaptureSessionPresets': presets},
        }],
        'AVH264Settings': {
            'Video': {'MaxWidth': 4096, 'MaxHeight': 4096},
            'MinMacroblocksForHighProfileUpTo30fps': 3600,
            'MinMacroblocksForHighProfileAbove30fps': 1201,
        },
        'AVHEVCSettings': {
            'RelaxAverageBitRateTarget': True,
        },
    }


def capture_model(front=False,light=False):
    model=main_camera_model()
    back=model['AVCaptureDevices'][0]
    if front:
        selfie=copy.deepcopy(back)
        selfie.update(uniqueName='Front Camera',hasAutoFocus=False,smoothAutoFocusSupported=False)
        selfie['MultiStream']['FigCaptureStreamFormats']['Photo']['AutoFocusSystem']=0
        model['AVCaptureDevices'].append(selfie)
    back.update(hasFlash=light,hasTorch=light)
    return model


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--front',action='store_true',help='paired OV50M endpoint present')
    p.add_argument('--light',action='store_true',help='paired PMH0101 endpoint present')
    a = p.parse_args()
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('xb') as f:
        plistlib.dump(capture_model(a.front,a.light), f, fmt=plistlib.FMT_BINARY)
    print(a.out, 'front',a.front,'rear light',a.light,'420v+420f dual-range presets')


if __name__ == '__main__':
    main()
