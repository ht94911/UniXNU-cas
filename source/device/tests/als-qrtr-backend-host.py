#!/usr/bin/env python3
"""Qualify the production board QRTR/SSC/frontend adapter, including HID races."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--qrtr-dir', type=Path, required=True,
               help='One reviewed add_client QcomQrtr.h/.c source for all consumers')
args = p.parse_args()
D = Path(__file__).resolve().parents[1]
O = D/'build/als-qrtr-backend-host'
S = O/'sources'
relative_paths = ['package/als/NezhaAlsFrontend.cpp', 'package/als/NezhaAlsBackend.h',
    'package/als/NezhaAlsState.h', 'package/als/NezhaAlsSscClient.c', 'package/als/NezhaAlsSscClient.h',
    'package/als/Tcs3760Sns.c', 'package/als/Tcs3760Sns.h', 'package/als/NezhaAlsQrtrBackend.c',
    'package/als/NezhaAlsQrtrBackend.h', 'tests/als-host-shim.h', 'tests/als-ssc-client.c',
    'tests/als-integration-fixtures.c', 'tests/als-integration-fixtures.h',
    'tests/als-qrtr-backend-host.cpp', 'tests/als-qrtr-backend-host.py']
hashes = {}
for relative in relative_paths:
    original, frozen = D/relative, S/relative
    frozen.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(original, frozen)
    hashes[str(original)] = hashlib.sha256(frozen.read_bytes()).hexdigest()
for name in ['QcomQrtr.h', 'QcomQrtr.c']:
    original, frozen = args.qrtr_dir/name, S/'qrtr'/name
    frozen.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(original, frozen)
    hashes[str(original)] = hashlib.sha256(frozen.read_bytes()).hexdigest()
assert 'qcom_qrtr_add_client' in (S/'qrtr/QcomQrtr.h').read_text(), 'Requires the reviewed unadvertised-client API'
flags = ['-O1', '-g', '-fno-pie', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
includes = ['-I'+str(S/'package/als'), '-I'+str(S/'tests'), '-I'+str(S/'qrtr')]
sources = [S/'package/als/NezhaAlsQrtrBackend.c', S/'package/als/NezhaAlsSscClient.c',
    S/'package/als/Tcs3760Sns.c', S/'qrtr/QcomQrtr.c', S/'tests/als-integration-fixtures.c']
commands, objects, compile_log = [], [], []
for source in sources:
    obj = O/(source.stem+'.o')
    command = ['gcc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-pedantic',
               *flags, *includes, '-c', str(source), '-o', str(obj)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    compile_log.append(result.stdout+result.stderr)
    (O/'compile.log').write_text(''.join(compile_log))
    result.check_returncode(); commands.append(command); objects.append(str(obj))
command = ['g++', '-std=c++17', *flags, '-no-pie', '-pthread', *includes,
    str(S/'tests/als-qrtr-backend-host.cpp'), *objects, '-lm', '-o', str(O/'backend')]
result = subprocess.run(command, capture_output=True, text=True, timeout=60)
compile_log.append(result.stdout+result.stderr)
(O/'compile.log').write_text(''.join(compile_log))
result.check_returncode(); commands.append(command)
scenarios = ['routing', 'receive_flow', 'receive_flow_refusal', 'rejected_wire', 'backpressure', 'send_refusal', 'continuous_queue', 'interval_queue', 'interval_race',
    'endpoint_loss', 'endpoint_alias', 'endpoint_ambiguous', 'channel_loss', 'bye',
    'selection_epoch', 'accepted_stop_loss', 'frontend_rejection', 'final_stop']
env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
outputs = []
for scenario in scenarios:
    result = subprocess.run([str(O/'backend'), scenario], capture_output=True,
                            text=True, env=env, timeout=30)
    outputs.append(result.stdout+result.stderr)
    (O/'run.log').write_text(''.join(outputs))
    result.check_returncode()
for original, digest in hashes.items():
    assert hashlib.sha256(Path(original).read_bytes()).hexdigest() == digest, 'Sources changed during qualification: '+original
report = dict(passed=True, ASan_UBSan=True, scenarios=scenarios, source_sha256=hashes,
    source_snapshot=str(S), frozen_sources_still_current=True, compiler_commands=commands,
    production_qrtr_bridge_client_codec_frontend_compiled=True,
    one_new_qrtr_header_for_all_compiled_consumers=True,
    unique_explicit_remote_endpoint_checked=True, unadvertised_client_locator_coexistence=True,
    definite_unsubmitted_backpressure_retains_request=True, actual_send_refusal_terminal=True,
    bounded_interval_FIFO_checked=True, interval_rejection_preserves_actual_IOReturn=True,
    queue_lock_released_before_gate_clock_send_wake=True,
    frontend_gate_covers_drain_and_decode_poll=True, deterministic_HID_stop_vs_pending_sample_race=True,
    accepted_zero_drained_before_new_received_sample=True,
    positive_interval_reenable_requires_new_valid_input=True,
    epoch_requires_fresh_retained_client_storage=True,
    accepted_stop_survives_owner_loss_before_worker_drain=True,
    source_SSC_ticks_separate_from_Darwin_receipt_ticks=True,
    frontend_bool_and_gate_rejection_visible=True,
    actual_hardware=False, actual_sensor_domain_proved=False,
    existing_owner_and_1056_GLINK_intents_still_unintegrated=True,
    native_PAC_and_package_pending=True, phone_operations=False,
    unsent_host_wire_fixtures_only=True)
(O/'qualified.json').write_text(json.dumps(report, indent=2)+'\n')
print(''.join(outputs), end='')
print('Production QRTR/SSC/frontend adapter: '+str(len(scenarios))+' focused scenarios passed; actual owner/native/hardware pending')
