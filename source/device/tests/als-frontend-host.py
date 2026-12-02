#!/usr/bin/env python3
"""Compile the actual ALS front-end class against a kernel interface model."""
from pathlib import Path
import hashlib
import json
import os
import subprocess

D = Path(__file__).resolve().parents[1]
O = D/'build/als-frontend-host'
O.mkdir(parents=True, exist_ok=True)
scenarios = ['gating', 'coalescing', 'invalid', 'stale', 'loss_epoch',
    'interval_resume', 'interval_failure', 'interval_control', 'no_control',
    'allocation', 'copy_invalidation', 'stop', 'prepare_abi', 'prepare_failure', 'concurrency',
    'diagnostic_blocked_callback', 'continuous_control']
command = ['g++', '-std=c++17', '-O1', '-g', '-fno-pie', '-no-pie',
    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-pthread',
    '-I'+str(D/'tests'), '-I'+str(D/'package/als'),
    str(D/'tests/als-frontend-host.cpp'), '-o', str(O/'model')]
subprocess.run(command, check=True, timeout=60)
env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
           UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
for scenario in scenarios:
    subprocess.run([str(O/'model'), scenario], check=True, env=env, timeout=30)
paths = ['package/als/NezhaAlsFrontend.cpp', 'package/als/NezhaAlsBackend.h',
    'package/als/NezhaAlsState.h', 'tests/als-host-shim.h', 'tests/als-frontend-host.cpp']
report = dict(passed=True, ASan_UBSan=True, actual_frontend_class_compiled=True,
    source_SHA256={p: hashlib.sha256((D/p).read_bytes()).hexdigest() for p in paths},
    scenarios=scenarios, scenario_count=len(scenarios),
    backend_unready_does_not_publish_or_dispatch=True, ready_without_sample_does_not_publish=True,
    real_dark_zero_is_distinct_from_seed=True, pending_samples_coalesce_to_latest=True,
    invalid_stale_epoch_timestamp_and_range_checked=True, restart_needs_new_valid_sample=True,
    interval_zero_invalidates_copy_and_pending=True, positive_interval_allowed_while_sample_unready=True,
    resume_does_not_restore_old_sample=True, accepted_interval_survives_registry_publish_failure=True,
    actual_interval_callback_errors_retained=True, stopped_service_does_not_resume=True,
    allocation_failure_does_not_publish_or_generate_retry=True, copy_invalidation_race_checked=True,
    concurrent_copy_and_delivery_state_checked=True,
    native_219_slot_PAC_and_allocation_pending=True, actual_hardware=False,
    phone_operations=False, no_true_tone_or_auto_capability_override=True)
(O/'qualified.json').write_text(json.dumps(report, indent=2)+'\n')
print(json.dumps(dict(passed=True, scenario_count=len(scenarios), ASan_UBSan=True,
    native_PAC_pending=True, hardware=False), indent=2))
