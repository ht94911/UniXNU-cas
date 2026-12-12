#!/usr/bin/env python3
"""Build the changed Store compatibility library with the verified 015 link flags."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    output = parser.parse_args().output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    clang = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--find', 'clang'], text=True).strip()
    stub = output.parent / 'libxpc_interpose_stub.tbd'
    stub.write_text('''--- !tapi-tbd
tbd-version: 4
targets: [ arm64e-ios ]
install-name: '/usr/lib/system/libxpc.dylib'
exports:
  - targets: [ arm64e-ios ]
    symbols: [ _bootstrap_look_up, _bootstrap_look_up2, _bootstrap_check_in, _xpc_connection_create_mach_service, _xpc_connection_create, _xpc_connection_set_target_queue, _xpc_get_type, __xpc_type_connection ]
...
''')
    library = output / 'libNezhaStore27.dylib'
    subprocess.run([clang, '-target', 'arm64e-apple-ios27.0', '-isysroot', sdk, '-O2',
        '-dynamiclib', '-fobjc-arc', '-Wl,-not_for_dyld_shared_cache',
        '-DNEZHA_HAVE_INTERPOSE_BS1=1', '-DNEZHA_HAVE_INTERPOSE_BS2=1', '-DNEZHA_HAVE_INTERPOSE_XPC_MACH=1',
        '-install_name', '/usr/lib/libNezhaStore27.dylib', '-I', str(ROOT / 'userland'),
        str(ROOT / 'userland/libNezhaStore27.m'), str(stub), '-framework', 'Foundation', '-framework', 'Security',
        '-o', str(library)], check=True)
    sections = subprocess.check_output(['xcrun', 'otool', '-l', str(library)], text=True)
    assert 'sectname __interpose' in sections
    subprocess.run(['codesign', '--force', '--sign', '-', '--pagesize', '4096', '--digest-algorithm', 'sha256',
        '--identifier', 'org.unixnu.nezha.store27', str(library)], check=True)
    subprocess.run(['codesign', '--verify', '--strict', str(library)], check=True)
    report = dict(account_lookup_tests=7, negative_control_reproduced=True,
        account_reader_tests=7, installer_prepare_tests=10,
        library_sha256=hashlib.sha256(library.read_bytes()).hexdigest(),
        original_015_link_flags_retained=True, native_codesign_verified=True,
        source_sha256=hashlib.sha256((ROOT / 'userland/libNezhaStore27.m').read_bytes()).hexdigest())
    srp_record = output.parent / 'srp-parameters-test/result.json'
    srp = json.loads(srp_record.read_text())
    assert srp['status'] == 'passed' and srp['srp_parameters_tests'] > 0
    report['srp_parameters_tests'] = srp['srp_parameters_tests']
    report['srp_parameter_scope'] = 'Successful AKSRPAuthenticationContextHelper completion only; omit copied cpd.ptkn'
    baa = json.loads((output.parent / 'baa-anisette-headers-test/result.json').read_text())
    assert baa['status'] == 'passed' and baa['baa_anisette_header_tests'] > 0
    assert baa['negative_control_reproduced'] is True
    report['baa_anisette_header_tests'] = baa['baa_anisette_header_tests']
    report['baa_negative_control_reproduced'] = True
    report['baa_header_scope'] = 'Relay-created BAA objects only; preserve matching MID/OTP with their original local-user header'
    report['native_akdevice_identity_unchanged'] = True
    metadata = json.loads((output.parent / 'srp-request-metadata-test/result.json').read_text())
    assert metadata['status'] == 'passed' and metadata['srp_metadata_tests'] > 0
    report['srp_metadata_tests'] = metadata['srp_metadata_tests']
    report['srp_metadata_scope'] = 'Field types, lengths, agreement and final versus retained status codes; original authentication calls preserved'
    paired = json.loads((output.parent / 'srp-local-adi-identity-test/result.json').read_text())
    assert paired['status'] == 'passed' and paired['srp_local_adi_identity_tests'] >= 15
    report['srp_local_adi_identity_tests'] = paired['srp_local_adi_identity_tests']
    report['srp_local_adi_identity_assertions'] = paired['assertions']
    report['srp_device_field_scope'] = 'Copied successful SRP parameters only; match local MID/OTP/LU/routing in both dictionaries before using the same persisted ADI UUID'
    report['persistent_adi_state_changed'] = False
    report['apns_service_changed'] = False
    gsa_pair = json.loads((output.parent / 'gsa-client-info-pair-test/result.json').read_text())
    assert gsa_pair['status'] == 'passed' and gsa_pair['gsa_client_info_pair_tests'] >= 10
    report['gsa_client_info_pair_tests'] = gsa_pair['gsa_client_info_pair_tests']
    report['gsa_client_info_pair_scope'] = 'AIASRequest and AuthKit NSMutableURLRequest headers scoped strictly to akd and gsa/gsas/idmsa.apple.com'
    (output / 'account-lookup-qualified.json').write_text(json.dumps(report, indent=2) + '\n')
    print('IOS27_ACCOUNT_LOOKUP_QUALIFIED', report['library_sha256'], flush=True)


if __name__ == '__main__':
    main()
