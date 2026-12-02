#!/usr/bin/env python3
"""Qualify production SSC/codec/front-end integration with the existing shim."""
from pathlib import Path
import argparse
import hashlib
import json
import os
import shutil
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--qrtr-dir', required=True, type=Path)
args = p.parse_args()
D = Path(__file__).resolve().parents[1]
O = D/'build/als-integration-host'
O.mkdir(parents=True, exist_ok=True)
relative_paths = ['package/als/NezhaAlsFrontend.cpp', 'package/als/NezhaAlsBackend.h',
    'package/als/NezhaAlsState.h', 'package/als/NezhaAlsSscClient.c', 'package/als/NezhaAlsSscClient.h',
    'package/als/Tcs3760Sns.c', 'package/als/Tcs3760Sns.h', 'tests/als-host-shim.h',
    'tests/als-ssc-client.c', 'tests/als-integration-fixtures.c', 'tests/als-integration-fixtures.h',
    'tests/als-integration-host.cpp']
S = O/'sources'
hashes = {}
for relative in relative_paths:
    original, frozen = D/relative, S/relative
    frozen.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(original, frozen)
    hashes[str(original)] = hashlib.sha256(frozen.read_bytes()).hexdigest()
for name in ['QcomQrtr.c', 'QcomQrtr.h']:
    original, frozen = args.qrtr_dir/name, S/'qrtr'/name
    frozen.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(original, frozen)
    hashes[str(original)] = hashlib.sha256(frozen.read_bytes()).hexdigest()
flags = ['-O1', '-g', '-fno-pie', '-fsanitize=address,undefined', '-fno-omit-frame-pointer']
includes = ['-I'+str(S/'package/als'), '-I'+str(S/'tests'), '-I'+str(S/'qrtr')]
sources = [S/'package/als/NezhaAlsSscClient.c', S/'package/als/Tcs3760Sns.c',
           S/'qrtr/QcomQrtr.c', S/'tests/als-integration-fixtures.c']
commands, objects = [], []
for source in sources:
    obj = O/(source.stem+'.o')
    command = ['gcc', '-std=c11', *flags, *includes, '-c', str(source), '-o', str(obj)]
    subprocess.run(command, check=True, timeout=60)
    commands.append(command); objects.append(str(obj))
command = ['g++', '-std=c++17', *flags, '-no-pie', '-pthread', *includes,
    str(S/'tests/als-integration-host.cpp'), *objects, '-lm', '-o', str(O/'integration')]
subprocess.run(command, check=True, timeout=60)
commands.append(command)
env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
result = subprocess.run([str(O/'integration')], check=True, env=env,
                         capture_output=True, text=True, timeout=30)
(O/'run.log').write_text(result.stdout+result.stderr)
for original, digest in hashes.items():
    assert hashlib.sha256(Path(original).read_bytes()).hexdigest() == digest, 'Source changed during combined qualification: '+original
report = dict(passed=True, ASan_UBSan=True, production_client_codec_frontend_compiled=True,
    source_sha256=hashes, source_snapshot=str(S), frozen_sources_still_current=True,
    commands=commands, reused_existing_wire_fixture_builders=True, initial_zero_interval_refused=True,
    no_publication_before_ack_and_valid_sample=True, receiver_ticks_not_SSC_epoch=True,
    integer_lux_from_actual_binary32_converter=True, copied_and_dispatched_type12_fields_checked=True,
    cadence_preserves_latest_actual_input=True, frontend_interval_changes_cross_owner_queue=True,
    interval_zero_invalidates_copy_and_disables=True, positive_interval_while_unready_can_resume=True,
    no_old_sample_replay_after_reenable=True, invalid_accuracy_invalidates_without_fake_zero=True,
    frontend_bool_receipts_mapped_to_int_acceptance=True, SNS_error_code_zero_keeps_ready_and_copy=True,
    new_epoch_fresh_sample_and_sequence_reset_checked=True, one_service_registration=True,
    native_PAC_and_hardware_pending=True, unsent_host_fixtures_only=True, phone_operations=False)
(O/'qualified.json').write_text(json.dumps(report, indent=2)+'\n')
print(result.stdout, end='')
print(json.dumps(dict(passed=True, ASan_UBSan=True, native_and_hardware_pending=True), indent=2))
