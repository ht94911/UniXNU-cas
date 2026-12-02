#!/usr/bin/env python3
"""Explicit FAKE file-API tests; never creates a serial owner or phone request."""
import binascii
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import tempfile


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
    return module


device = Path(__file__).resolve().parents[2]
tool = load('wifi27_export_under_test', device/'tools/export-wifi27-rddm.py')
legacy = ('I:/Code/UniXNU-nezha/tools/wifi-rddm-export.py' if os.name == 'nt' else
          '/mnt/i/Code/UniXNU-nezha/tools/wifi-rddm-export.py')
base = tool.load_legacy(legacy)
_, Exporter = tool.classes(base)
RUN = 'hosttest-wifi27-rddm'
DATA = bytes((n * 17 + 5) & 255 for n in range(1031))


class FakeAPI:
    def __init__(self, fault=None):
        self.fault, self.requests, self.results = fault, [], {}
        self.time, self.snapshots = 0., 0
        self.identity = dict(run_id=RUN, pid=123, instance='a'*32, segment='0001',
                             device_session='b'*16)

    def clock(self): return self.time
    def sleep(self, seconds): self.time += seconds

    def __call__(self, value):
        action = value['action']
        if action == 'state':
            return dict(**self.identity, state='capturing', fake=True, stale=False,
                        protocol='SXNU1-diag2', heartbeat_age_seconds=0., device_generation='1',
                        phone_reset_requested=self.fault == 'reset-intent')
        if action == 'result':
            return copy.deepcopy(self.results[value['request_id']])
        assert action == 'request' and value['kind'] in ('caps', 'snapshot', 'submit')
        self.requests.append(dict(value)); rid = f'{len(self.requests):032x}'
        kind = value['kind']
        if kind == 'caps':
            payload = dict(protocol='SXNU1-diag2', module_build=tool.DEVICE_MODULE,
                providers=[dict(id=6, name='nezhawcn7860', version=1, quarantined=0, operations=260)])
            if self.fault == 'wrong-module': payload['module_build'] = base.USB_MODULE
        elif kind == 'snapshot':
            self.snapshots += 1
            payload = dict(version=1, dump_bytes=len(DATA), dump_crc32=binascii.crc32(DATA),
                           dump_sha256=hashlib.sha256(DATA).hexdigest(), dump_header_valid=1,
                           dump_declared_bytes=len(DATA)-7, dump_version=1)
            if self.fault == 'invalid-header':
                payload.update(dump_header_valid=0, dump_declared_bytes=0)
            if self.fault == 'declared-overflow': payload['dump_declared_bytes'] = len(DATA)+1
            if self.fault == 'bad-version': payload['version'] = True
            if self.fault == 'metadata-changed' and self.snapshots > 1: payload['dump_sha256'] = '0'*64
        else:
            offset, length = value['arg0'], value['arg1']
            assert 0 <= offset < len(DATA) and 0 < length <= 512
            assert offset+length <= len(DATA) and value['experiment'] == value['cursor'] == 0
            data = DATA[offset:offset+length]
            payload = dict(offset=offset, bytes=length, total=len(DATA), hex=data.hex())
            if self.fault == 'bad-hex': payload['hex'] = payload['hex'][:-2]
            if self.fault == 'bad-offset': payload['offset'] += 1
            if self.fault == 'corruption': payload['hex'] = bytes([data[0]^1]).hex()+data[1:].hex()
        body = dict(id=str(len(self.requests)), total=str(len(json.dumps(payload))), result='0',
                    trunc='0', ticks='1', exp=str(value['experiment']), gen='1', v='2',
                    provider=str(value['provider']), pv='2' if kind == 'caps' else '1',
                    session=self.identity['device_session'], payload=payload)
        if kind == 'submit' and self.fault == 'foreign-session': body['session'] = 'c'*16
        if kind == 'submit' and self.fault == 'new-generation': body['gen'] = '2'
        result = dict(request_id=rid, run_id=RUN, instance=self.identity['instance'], segment='0001',
                      fake=True, request=dict(value, request_id=rid), payload=body, outcome='ok')
        if kind == 'submit' and self.fault == 'timeout': result = dict(request_id=rid, outcome='pending')
        self.results[rid] = result
        return dict(request_id=rid, run_id=RUN)


def run_case(root, fault=None):
    api = FakeAPI(fault)
    out = root/(fault or 'valid')
    exporter = Exporter(api, RUN, out, allow_fake=True, fixture_bytes=len(DATA),
                        clock=api.clock, sleep=api.sleep, alive=lambda pid: True,
                        ready_timeout=1, request_timeout=.1, chunk_timeout=1, overall_timeout=4)
    result = exporter.run_export()
    assert result['fake'] and not result['phone_reset_requested'] and not result['submission_replayed']
    if fault is None or fault == 'invalid-header':
        assert result['complete'] and (out/'rddm.bin').read_bytes() == DATA
        assert result['file']['sha256'] == hashlib.sha256(DATA).hexdigest()
        assert result['verified_chunks'] == 3 and not (out/'rddm.bin.part').exists()
        assert result['firmware_payload_valid'] is (fault is None)
        assert result['verification']['full_device_sha256']
        assert not result['verification']['per_chunk_device_crc']
    else:
        assert not result['complete'] and not (out/'rddm.bin').exists()
        if fault in ('timeout', 'bad-hex', 'bad-offset', 'foreign-session', 'new-generation'):
            assert result['verified_bytes'] == 0
            assert len([r for r in api.requests if r['kind'] == 'submit']) == 1
        if fault == 'timeout': assert result['pending_request']['request_id']
        if fault in ('corruption', 'metadata-changed'):
            assert (out/'rddm.bin.part').exists() and result['verified_bytes'] == len(DATA)
        if fault == 'reset-intent': assert not api.requests
    print('PASS FAKE', fault or 'complete buffer, tail and reread')


with tempfile.TemporaryDirectory(prefix='hosttest-wifi27-rddm-') as name:
    root = Path(name)
    for fault in (None, 'invalid-header', 'declared-overflow', 'bad-version', 'wrong-module', 'bad-hex',
                  'bad-offset', 'corruption', 'foreign-session', 'new-generation',
                  'metadata-changed', 'timeout', 'reset-intent'):
        run_case(root, fault)
    api = FakeAPI(); out = root/'existing'; out.mkdir()
    e = Exporter(api, RUN, out, allow_fake=True, fixture_bytes=len(DATA), alive=lambda pid: True)
    try: e.run_export()
    except FileExistsError: pass
    else: raise AssertionError('existing output accepted')
    assert not api.requests
    print('PASS FAKE existing destination rejected before requests')
print('PASS: production exporter with a fake file API; no phone/COM operation or real RDDM acceptance')
