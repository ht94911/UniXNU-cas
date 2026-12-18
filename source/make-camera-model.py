#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Write the Xiaomi 17 Ultra (nezha) multi-camera model for the 24A446 source matcher.

Publishes all 4 physical sensors (Back Wide OVX10500U with Flash/Torch/AF,
Front OV50M, Back Ultra Wide S5KJN5 with AF, Back Telephoto S5KHPE 75-100mm
continuous optical zoom + AF).

PixelFormatType is intentionally omitted on 8-bit formats to match stock 24A446
AVCaptureSession.plist: CMCapture defaults them to '420v' and automatically clones
each '420v' format into a companion '420f' format so both video/third-party
presets ('420v') and Photo preset ('420f') resolve cleanly.
"""
import argparse
from pathlib import Path
import plistlib


def _make_outputs(sensor_w: int, sensor_h: int):
    outputs = {
        '12MP': {'Width': sensor_w, 'Height': sensor_h, 'CaptureStreamFormat': 'Photo'},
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
        value.update(
            MaxFrameRateOverride=30,
            VideoStabilizationSupported=False, IrisSupported=False,
            HDRSupported=False, SISSupported=False,
            SushiRawSupported=False, DeepFusionSupported=False,
            SemanticRenderingSupported=False, ZeroShutterLagSupported=False,
            DeferredPhotoProcessingSupported=False,
        )
    return outputs


def _make_presets():
    return {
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


def _make_device(unique_name: str, sensor_w: int, sensor_h: int,
                 has_af: bool, has_flash: bool, has_torch: bool):
    stream = {
        'SensorWidth': sensor_w, 'SensorHeight': sensor_h,
        'MinFrameRate': 2, 'MaxFrameRate': 30,
        'AutoFocusSystem': 1 if has_af else 0,
        'Binned': True,
    }
    return {
        'uniqueName': unique_name,
        'mediaType': 'vide',
        'hasAutoFocus': has_af,
        'smoothAutoFocusSupported': has_af,
        'hasFlash': has_flash,
        'hasTorch': has_torch,
        'visionDataDeliverySupported': False,
        'MultiStream': {
            'AVCaptureDeviceFormats': _make_outputs(sensor_w, sensor_h),
            'FigCaptureStreamFormats': {'Photo': stream},
            'AVCaptureSessionPresets': _make_presets(),
        },
    }


def main_camera_model(multi_camera: bool = True):
    devices = [
        _make_device('Back Camera', 4096, 3072, has_af=True, has_flash=True, has_torch=True),
    ]
    if multi_camera:
        devices.extend([
            _make_device('Front Camera', 4096, 3072, has_af=False, has_flash=False, has_torch=False),
            _make_device('Back Ultra Wide Camera', 4096, 3072, has_af=True, has_flash=False, has_torch=False),
            _make_device('Back Telephoto Camera', 4080, 3072, has_af=True, has_flash=False, has_torch=False),
        ])
    return {
        'AVCaptureDeviceCommonSettings': {
            'HEVCPreferred': False, 'faceTrackingSupported': False,
            'BackgroundReplacementSupported': False,
            'SemanticRenderingVersion': 0, 'livePhotoVitalityScoringSupported': False,
        },
        'AVCaptureDevices': devices,
        'AVH264Settings': {
            'Video': {'MaxWidth': 4096, 'MaxHeight': 4096},
            'MinMacroblocksForHighProfileUpTo30fps': 3600,
            'MinMacroblocksForHighProfileAbove30fps': 1201,
        },
        'AVHEVCSettings': {
            'RelaxAverageBitRateTarget': True,
        },
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--single-wide', action='store_true', help='Emit legacy single rear wide model')
    a = p.parse_args()
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('xb') as f:
        plistlib.dump(main_camera_model(multi_camera=not a.single_wide), f, fmt=plistlib.FMT_BINARY)
    mode = 'single rear wide' if a.single_wide else '4 cameras (Wide+Torch, Front, Ultra, Tele 75-100mm)'
    print(a.out, mode, 'RAW10 2..30fps, 420v+420f dual-range presets')


if __name__ == '__main__':
    main()
