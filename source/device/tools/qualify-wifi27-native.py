#!/usr/bin/env python3
"""Audit actual decrypted arm64e outputs and source identities, never a phone image."""
import argparse
from collections import Counter
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess


def sha(p): return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def symbols(path, mode):
    result = subprocess.check_output(['llvm-nm', '--no-demangle', '-g', mode, str(path)], text=True)
    values = []
    for line in result.splitlines():
        parts = line.split()
        if len(parts) >= 2 and len(parts[-2]) == 1:
            values.append((parts[-2], parts[-1]))
    return values


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--artifacts', type=Path, required=True)
    p.add_argument('--framework', type=Path, required=True)
    p.add_argument('--device-revision', required=True)
    p.add_argument('--soc', type=Path, required=True)
    p.add_argument('--baseline-artifacts', type=Path, required=True,
                   help='Fixed accepted078 CPU desktop build; GPU coexistence requires a separate accepted GPU base')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--gpu-baseline', action='store_true',
                   help='Use the exact native016c GPU main build as the preserved source/object baseline')
    p.add_argument('--gpu015-baseline', action='store_true',
                   help='Use the user-selected GPU015/Native033 source, USB, CPU and GPU baseline')
    p.add_argument('--gpu-reference-artifacts', type=Path,
                   help='Require the separately tested persist008/Native023 GPU source and every GPU object')
    p.add_argument('--home-edge-artifacts', type=Path,
                   help='Require the exact GPU002/native017b accepted Home bridge as the only HID source change')
    p.add_argument('--software-aes', action='store_true',
                   help='Explicit iPhone AES dependency: permit only its verified additional archive')
    args = p.parse_args(); artifacts = args.artifacts.resolve()
    root = Path(__file__).resolve().parents[1]
    source_inputs = json.loads((artifacts / 'inputs.json').read_text())
    baseline = args.baseline_artifacts.resolve()
    base_inputs = json.loads((baseline / 'inputs.json').read_text())
    gpu_reference = baseline
    gpu_inputs = base_inputs
    gpu_source_names = set()
    if args.gpu015_baseline:
        assert args.gpu_baseline and not args.gpu_reference_artifacts and not args.home_edge_artifacts
        assert base_inputs['device_revision'] == '154f8a08e6800734408c99f909c28ceeb94caa3c'
        base_run = json.loads((baseline/'manifest.json').read_text())['run']
        assert base_run == {
            'GITHUB_REPOSITORY': 'ht94911/UniXNU-cas',
            'GITHUB_SHA': '1db190b2757accc74b328f21ac7c9a8ead8a4f13',
            'GITHUB_RUN_ID': '42363354270', 'GITHUB_RUN_ATTEMPT': '1'}
        assert base_inputs['gpu']['common_revision'] == '04340ceb5f0ed270b8e3a8a92d606c2eb15678f2'
        assert base_inputs['usb']['source_revision'] == '9bfbf258d8356efcc0fbf03603d1518874829798'
    if args.gpu_reference_artifacts:
        assert args.gpu_baseline
        gpu_reference = args.gpu_reference_artifacts.resolve()
        gpu_inputs = json.loads((gpu_reference/'inputs.json').read_text())
        gpu_manifest = json.loads((gpu_reference/'manifest.json').read_text())
        assert gpu_inputs['device_revision'] == '4e6bfc1623c90d6329731fee14dd1ee96f674711'
        assert gpu_manifest['run'] == {
            'GITHUB_REPOSITORY': 'ht94911/UniXNU-cas',
            'GITHUB_SHA': '32163a09094227222acface2a2662163983ce427',
            'GITHUB_RUN_ID': '42244198792', 'GITHUB_RUN_ATTEMPT': '1'}
        assert gpu_inputs['gpu']['common_revision'] == '30d45abeeb1d1cf5ca46f252434d9c041a72aa24'
        for item in gpu_manifest['files']:
            f = gpu_reference/item['path']
            assert f.stat().st_size == item['bytes'] and sha(f) == item['sha256']
        for name, digest in gpu_inputs['files'].items():
            if name.startswith(('source/adreno/', 'source/device/package/gpu/')) or name == 'source/device/scripts/build-adreno840.py':
                assert source_inputs['files'].get(name) == digest, 'tested GPU source differs: '+name
                if name.startswith('source/device/'):
                    original = subprocess.check_output(['git', '-C', str(root), 'show',
                        args.device_revision+':'+name.removeprefix('source/device/')])
                    assert hashlib.sha256(original).hexdigest() == digest
                    gpu_source_names.add(name)
    home_sources = {
        'source/device/package/nezha27-input/InputEventBridge.cpp': '52ed3de36616fa7d260d529abdd1003320b8cc1dc3212f0b0fdf956a70ed53b2',
        'source/device/package/nezha27-input/NezhaTouchEdge.h': 'd132e77508b3b01d4ac01a13ec8617881ebe816fdd608461de1d7dd34c4b31dd',
    }
    home_object_sha = None
    if args.home_edge_artifacts:
        assert args.gpu_baseline
        home = args.home_edge_artifacts.resolve()
        home_inputs = json.loads((home/'inputs.json').read_text())
        home_manifest = json.loads((home/'manifest.json').read_text())
        assert home_inputs['device_revision'] == '5881bf90456a64e0d5cfb10f3ba0caca85c8e398'
        assert home_manifest['run']['GITHUB_RUN_ID'] == '42086507957'
        assert home_manifest['run']['GITHUB_RUN_ATTEMPT'] == '1'
        assert home_manifest['run']['GITHUB_SHA'] == 'b568542d7bdab28bbdb87cabd56516871f7cce6f'
        assert source_inputs['integration_base']['Home_input_source'] == '430c75e55c1d2cbe368f4c13f3a9a8ec84526bca'
        for name, digest in home_sources.items():
            assert home_inputs['files'][name] == source_inputs['files'][name] == digest
            original = subprocess.check_output(['git', '-C', str(root), 'show',
                args.device_revision+':'+name.removeprefix('source/device/')])
            assert hashlib.sha256(original).hexdigest() == digest
        home_object_sha = '9785f78374c936c6270b7f864605122414b8bcdea87937a0347ac785da008c8b'
        assert sha(home/'archives/nezha27-input/InputEventBridge.o') == home_object_sha
        item = next(x for x in home_manifest['files'] if x['path'] == 'archives/nezha27-input/InputEventBridge.o')
        assert item['sha256'] == home_object_sha
    if args.gpu_baseline:
        if not args.gpu015_baseline:
            assert base_inputs['device_revision'] == '690afc992dbf2bdfa8d84de053c9711f60de5263'
        expected_gpu_source = (gpu_inputs['device_revision'] if args.gpu_reference_artifacts or args.gpu015_baseline else
                               '675500a330010da4f4eed35c07a66f0445177a18')
        assert source_inputs['integration_base']['GPU_main_source'] == expected_gpu_source
        for item in json.loads((baseline/'manifest.json').read_text())['files']:
            f = baseline/item['path']
            assert f.stat().st_size == item['bytes'] and sha(f) == item['sha256']
    else:
        assert base_inputs['device_revision'] == 'c2ea8ea2de281fd806d520621b5ac5c4881d08b5'
    if source_inputs['device_revision'] != args.device_revision:
        raise ValueError('Native artifact uses a different source revision')
    manifest = json.loads((artifacts / 'manifest.json').read_text())
    for item in manifest['files']:
        f = artifacts / item['path']
        if f.stat().st_size != item['bytes'] or sha(f) != item['sha256']:
            raise ValueError('Decrypted artifact no longer matches sealed manifest: ' + item['path'])
    wifi = artifacts / 'archives/nezha27-wifi'
    report = json.loads((wifi / 'build-report.json').read_text())
    archive = wifi / 'libNezha27Wifi.a'
    tracked = subprocess.check_output(['git','-C',str(root),'ls-tree','-r','--name-only',
                                      args.device_revision,'--','package/NezhaWcn7860'],text=True).splitlines()
    source_names = [Path(n).name for n in tracked if n.endswith('.c') and
                    Path(n).parent.name in ('NezhaWcn7860','qcom','adreno')]
    source_names += ['PeachWLAN.cpp','Sm8850Rpmh.c']
    assert report['target'].startswith('arm64e-apple-ios27.') and report['objects'] == len(source_names)
    assert sorted(Path(item['source']).name for item in report['sources']) == sorted(source_names)
    assert report['no_old_objects'] and not report['uses_donor_networking_cpp_abi'] and not report['firmware_included']
    assert sha(archive) == report['archive_sha256']
    os.environ.update(UNIXNU_XNU_ARCH='arm64e', UNIXNU_IOS_VERSION='27.0')
    helper = args.framework.resolve() / 'scripts/kernel_target.py'
    spec = importlib.util.spec_from_file_location('wifi_actual_target', helper)
    target = importlib.util.module_from_spec(spec); spec.loader.exec_module(target)
    checked = []
    for item in report['sources']:
        raw = wifi / Path(item['object']).name
        assert sha(raw) == item['object_sha256']
        target.check_object(raw.read_bytes(), str(raw)); checked.append(raw.name)
        name = Path(item['source']).name
        if name == 'Sm8850Rpmh.c':
            contents = subprocess.check_output(['git', '-C', str(args.soc.resolve()), 'show',
                source_inputs['soc_revision'] + ':Sm8850Rpmh.c'])
            assert hashlib.sha256(contents).hexdigest() == item['source_sha256']
        else:
            relative = 'package/NezhaWcn7860/' + item['source'].split('/NezhaWcn7860/', 1)[1]
            contents = subprocess.check_output(['git', '-C', str(root), 'show', args.device_revision + ':' + relative])
            assert hashlib.sha256(contents).hexdigest() == item['source_sha256']
    defs = symbols(archive, '--defined-only'); undefs = {name for _, name in symbols(archive, '--undefined-only')}
    strong = Counter(name for typ, name in defs if typ.upper() not in ('W', 'V', 'U'))
    assert not {name: n for name, n in strong.items() if n > 1}, 'duplicate strong Wi-Fi definitions'
    all_defs = {name for _, name in defs}
    assert any(n.startswith('_NezhaWifiArmSmmu4K') for n in all_defs)
    assert not any(n.startswith('_ArmSmmu4K') for n in all_defs | undefs)
    kernel = artifacts / 'build/kernel/kernel.macho'; native = kernel.read_bytes()
    magic, cpu, subtype, kind, count = struct.unpack_from('<5I', native)
    assert (magic, cpu, subtype & 255, kind) == (0xfeedfacf, 0x100000c, 2, 2)
    offset, deployment = 32, None
    for _ in range(count):
        command, size = struct.unpack_from('<II', native, offset)
        assert size >= 8 and offset + size <= len(native)
        if command == 0x32: deployment = struct.unpack_from('<II', native, offset + 8)
        elif command == 0x25: deployment = (2, struct.unpack_from('<I', native, offset + 8)[0])
        offset += size
    assert deployment == target.DEPLOYMENT, (deployment, target.DEPLOYMENT)
    kernel_defs = {name for _, name in symbols(kernel, '--defined-only')}
    missing = sorted(undefs - all_defs - kernel_defs)
    assert not missing, 'Wi-Fi imports missing in actual native kernel: ' + repr(missing)
    assert not symbols(kernel, '--undefined-only'), 'native kernel contains undefined symbols'
    required = {'_nezha_wifi_init', '_nezha_wifi_register', '_nezha_wifi_mmio_access', '_nezha_wifi_offline_complete',
                '_peach_wlan_publish', '_peach_net_verify_attached', '_net_init_add', '_qcom_usb_diag_register',
                '_nezha_wifi_auto_prepare', '_nezha_wifi_auto_tick', '_native_wifi27_screen_rows', '_peach_net_network'}
    assert required <= kernel_defs, sorted(required - kernel_defs)
    if 'NezhaWifiDma.c' in source_names:
        dma_required = {'_NezhaWifiStopDma','_NezhaWifiDmaRecycle','_NezhaWifiDmaTake','_peach_apple_join_metadata'}
        assert dma_required <= kernel_defs, 'actual lifecycle/association helpers missing from the native kernel'
    late = wifi / 'PeachWLAN.late.o'
    sections = subprocess.check_output(['llvm-objdump', '--macho', '--section-headers', str(late)], text=True)
    assert '__mod_init_func' not in sections
    assert '__GLOBAL__sub_I_PeachWLAN.cpp' in {name for _, name in symbols(late, '--defined-only')}
    usb = json.loads((artifacts / 'archives/qcom-usb-debug/build-report.json').read_text())
    expected_usb = (json.loads((baseline/'archives/qcom-usb-debug/build-report.json').read_text())['component_revision']
                    if args.gpu_baseline else '19030348ef06896231869795f91662572a3676fe')
    assert usb['component_revision'] == expected_usb
    assert usb['consumer_patch_state']['state_before'] == 'applied' and usb['target_objects_validated']
    control = json.loads((artifacts / 'archives/nezha27-usb-control/build-report.json').read_text())
    expected_control = (json.loads((baseline/'archives/nezha27-usb-control/build-report.json').read_text())['source_sha256']
                        if args.gpu_baseline else '2ef6ed0b19fd7cf9516b394ad1df5ac82c6cae4a3b287099b24dfa350ab3d918')
    assert control['source_sha256'] == expected_control
    hid = json.loads((artifacts / 'archives/nezha27-input/build-report.json').read_text())
    assert hid['compiled_slots'] == 207 and hid['backlight_compiled_PAC_slots'] == 169 and hid['late_no_mod_init']
    display = json.loads((artifacts / 'archives/native-legacy-display/build-report.json').read_text())
    assert display['virtual_entries'] == 379 and display['HID_nezha_input_selected'] and not display['GPU_SM8550_probes_selected']
    for name in ('usb', 'ufs', 'ramblock'):
        assert source_inputs[name]['source_revision'] == base_inputs[name]['source_revision'], name
    allowed = {'source/device/board.toml', 'source/device/configs/nezha_ios27_defconfig',
               'source/device/patches/xnu-12377/series', 'source/device/package/NezhaIOS27Pmgr.cpp',
               'source/device/porting.toml', 'source/device/package/boot-progress/BootProgress.c'}
    if args.gpu_baseline:
        allowed |= {'source/device/package/BootWatchdogPolicy.c',
                    'source/device/scripts/check-adreno840-integration.py',
                    'source/device/dts/nezha.dts'}
        for key in ('framework', 'usb', 'ufs', 'ramblock', 'gop', 'gpu'):
            expected = gpu_inputs[key] if key == 'gpu' else base_inputs[key]
            assert source_inputs[key] == expected, 'fixed dependency differs: ' + key
        allowed |= gpu_source_names
    if args.home_edge_artifacts:
        allowed.add('source/device/package/nezha27-input/InputEventBridge.cpp')
    preserved = []
    for name, digest in base_inputs['files'].items():
        if not name.startswith('source/device/') or name in allowed:
            continue
        assert source_inputs['files'].get(name) == digest, 'protected baseline source changed: ' + name
        preserved.append(name)
    config = (artifacts / 'build/.config').read_text()
    base_config = (baseline / 'build/.config').read_text()
    key = 'CONFIG_XNU_EXTRA_LD_ARCHIVES='
    before = next(line for line in base_config.splitlines() if line.startswith(key))
    after = before[:-1] + ' -Wl,-force_load,{tree}/build/nezha27-wifi/libNezha27Wifi.a"'
    if args.software_aes:
        aes = json.loads((artifacts / 'archives/software-aes/iphone-build-report.json').read_text())
        assert source_inputs['software_aes']['upstream_revision'] == '4a45326da5c2cd6fe6813d79ee43db20805628af'
        assert aes['kernelcache_sha256'] == 'd99b7719ad4b367db264a7682806aecaf6e0621c6761d07325a58337319d4238'
        assert aes['compiled_PAC_slots'] == 181 and aes['compiled_symbols_match'] and aes['late_no_mod_init']
        assert aes['software_keys_only'] and aes['runtime_KAT_required']
        for name, digest in aes['source_sha256'].items():
            assert source_inputs['files']['source/software-aes/' + name] == digest
        assert aes['bootstrap_sha256'] == source_inputs['files']['source/device/package/software-aes/NativeAESBootstrap.cpp']
        assert aes['fixture_sha256'] == source_inputs['files']['source/device/scripts/aes-iphone-24A446.json']
        assert aes['archive_sha256'] == sha(artifacts / 'archives/software-aes/libSoftwareAES.a')
        after = after[:-1] + ' -Wl,-force_load,{tree}/build/software-aes/libSoftwareAES.a"'
    assert config == base_config.replace(before, after), 'unexpected kernel config difference'
    for name in ('OWNER_ROOT_AUDIT', 'OWNER_ROOT_TRUST', 'NATIVE_RAM_BLOCK', 'OWNER_CACHE_MOUNT',
                 'OWNER_CACHE_STARTUP', 'OWNER_BOOT_MANIFEST', 'OWNER_DATA_MOUNT',
                 'OWNER_UNION_SYSTEMOS', 'SOURCE_STORAGE', 'NATIVE_LEGACY_DISPLAY', 'BOOT_PROGRESS'):
        assert 'CONFIG_XNU_' + name + '=y' in config
    # This Kconfig switch selects the generic A740/SM8550 implementation. The
    # fixed nezha GPU main keeps it off and links its separate Adreno840 archive.
    assert 'CONFIG_XNU_NATIVE_ADRENO=n' in config
    for name in ('SOURCE_STORAGE_BOARD_RESET', 'SOURCE_STORAGE_DIAG_EXPORT'):
        assert 'CONFIG_XNU_' + name + '=n' in config
    gpu_objects = []
    if args.gpu_baseline:
        assert {'__ZTV14AGXAccelerator', '_nezha_gpu_fwpack', '_nezha_wifi_auto_radio_complete',
                '_nezha_adreno840_start', '_native_adreno_fences',
                '_native_adreno_gpu_rendering_active'} <= kernel_defs
        current_gpu = artifacts/'archives/adreno840'
        base_gpu = gpu_reference/'archives/adreno840'
        expected = {p.name for p in base_gpu.glob('*.o')}
        assert expected and expected == {p.name for p in current_gpu.glob('*.o')}
        for name in sorted(expected):
            assert sha(current_gpu/name) == sha(base_gpu/name), 'fixed GPU object differs: ' + name
            gpu_objects.append(name)
    assert (artifacts / 'build/owner-data-volume.h').read_bytes() == (baseline / 'build/owner-data-volume.h').read_bytes()
    storage = json.loads((artifacts / 'archives/sheng-source-storage/report.json').read_text())
    base_storage = json.loads((baseline / 'archives/sheng-source-storage/report.json').read_text())
    assert storage['owner_anchor_only'] and storage['runtime_policy_handoff_required']
    assert not storage['board_reset_provider'] and not storage['diagnostic_file_export']
    assert storage['trusted_key_sha256'] == base_storage['trusted_key_sha256']
    assert sha(artifacts / 'archives/sheng-source-storage/libShengSourceStorage.a') == storage['archive_sha256']
    base_hid = json.loads((baseline / 'archives/nezha27-input/build-report.json').read_text())
    assert hid['objects'].keys() == base_hid['objects'].keys()
    for name, item in hid['objects'].items():
        if args.home_edge_artifacts and name == 'InputEventBridge.cpp':
            assert item['source_sha256'] == home_sources['source/device/package/nezha27-input/InputEventBridge.cpp']
            assert item['object_sha256'] == sha(artifacts/'archives/nezha27-input/InputEventBridge.o') == home_object_sha
            headers = json.loads((artifacts/'archives/nezha27-input/InputEventBridge-headers.json').read_text())
            assert [v for k, v in headers.items() if Path(k).name == 'NezhaTouchEdge.h'] == [home_sources['source/device/package/nezha27-input/NezhaTouchEdge.h']]
        else:
            assert item['source_sha256'] == base_hid['objects'][name]['source_sha256'], name
    progress = json.loads((artifacts / 'archives/boot-progress/build-report.json').read_text())
    assert progress['actual_arm64_instructions_checked'] and progress['no_fp_simd'] and progress['absent_providers_reported']
    assert '_native_wifi27_screen_rows' not in progress['unavailable_optional_imports'], 'live Wi-Fi screen provider was removed'
    progress_source = subprocess.check_output(['git', '-C', str(root), 'show',
        args.device_revision + ':package/boot-progress/BootProgress.c'])
    assert progress['sources']['BootProgress.c'] == hashlib.sha256(progress_source).hexdigest()
    assert sha(artifacts / 'archives/boot-progress/libBootProgress.a') == progress['archive_sha256']
    assert not any(name.startswith(('_boot_reset_wdt', '_wdt_thread')) for name in kernel_defs)
    assert display['actual_BootProgress_provider_required'] and not display['original_instructions_modified']
    assert display['kernelcache_sha256'] == 'd99b7719ad4b367db264a7682806aecaf6e0621c6761d07325a58337319d4238'
    result = {'passed': True, 'source_revision': args.device_revision, 'run': manifest['run'],
        'decrypted_files_verified': len(manifest['files']), 'WiFi_raw_objects_target_checked': checked,
        'archive_sha256': sha(archive), 'native_kernel_sha256': sha(kernel), 'unresolved_WiFi_imports': missing,
        'duplicate_strong_WiFi_symbols': {}, 'separate_SMMU_namespace': True, 'late_metaclasses': True,
        'USB_pinned_consumer_and_reset_adapter_preserved': True, 'HID_207_and_backlight_169_slots_checked_by_build': True,
        'historical_CPU_display_379_slots_checked_by_build': True,
        'declared_GPU_main_base_used': args.gpu_baseline,
        'baseline_device_revision': base_inputs['device_revision'],
        'GPU_reference_device_revision': gpu_inputs['device_revision'],
        'separate_tested_GPU008_verified': bool(args.gpu_reference_artifacts),
        'selected_GPU015_Native033_verified': args.gpu015_baseline,
        'baseline_source_inputs_preserved': preserved,
        'unchanged_GPU_objects': gpu_objects,
        'kernel_configuration_difference_only_WiFi_archive': True,
        'USB_UFS_RamBlock_pins_preserved': True, 'root_anchor_and_Data_UUID_header_preserved': True,
        'actual_HID_and_backlight_sources_preserved': not bool(args.home_edge_artifacts),
        'approved_Home_edge_bridge_applied': bool(args.home_edge_artifacts),
        'Home_bridge_matches_hardware_GPU002_object': bool(args.home_edge_artifacts),
        'Home_bridge_object_sha256': home_object_sha,
        'all_other_HID_and_backlight_sources_preserved': True,
        'actual_BootProgress_observer_checked': True, 'phone_persistence_and_fixed_reset_not_added': True,
        'QEMU_lifecycle_done': False, 'phone_operations': False, 'real_networking_proven': False}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open('x') as f: json.dump(result, f, indent=2); f.write('\n')
    print(json.dumps(result, indent=2))


if __name__ == '__main__': main()
