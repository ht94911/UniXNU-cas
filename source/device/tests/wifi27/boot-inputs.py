#!/usr/bin/env python3
"""Exercise the production boot-input validator with explicitly altered local ADTs."""
import argparse
import ast
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--candidate', type=Path, required=True)
p.add_argument('--framework', type=Path, required=True)
p.add_argument('--out', type=Path, required=True)
p.add_argument('--gpu-addon-reference', type=Path)
p.add_argument('--gpu-addon-sha256')
a = p.parse_args()
root = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('actual_validator', root/'tools/verify-wifi27-boot-inputs.py')
validator = importlib.util.module_from_spec(spec); spec.loader.exec_module(validator)
decoder = validator.module('actual_adt', root/'tools/test-wifi27-adt.py')
sys.path.insert(0, str(a.framework.resolve()/'scripts'))
from unixnu.devicetree import node
candidate = a.candidate.resolve()
manifest = json.loads((candidate/'candidate.json').read_text())
adt_name = 'EFI/UniXNU/Payloads/kernel.macho.adt'
original = (candidate/'stage'/adt_name).read_bytes()
tree = decoder.parse_adt(original)
def encode(item):
    props, children = item
    return node(props['name'].rstrip(b'\0').decode(),
                [(k, v) for k, v in props.items() if k != 'name'],
                [encode(c) for c in children.values()])
assert encode(tree) == original
def verify(path):
    return validator.verify(path, a.framework.resolve(),
                            a.gpu_addon_reference, a.gpu_addon_sha256)

assert verify(candidate)['passed']
cases = []
with tempfile.TemporaryDirectory(prefix='wifi27-input-contract-') as temporary:
    def check(label, changed_tree=None, changed_addon=None, argument_change=None,
              expected_error=None):
        fixture = Path(temporary)/label; stage = fixture/'stage'
        data = encode(changed_tree) if changed_tree is not None else original
        current = copy.deepcopy(manifest)
        if argument_change:
            current['kernel_args'] = argument_change(current['kernel_args'])
        for name in current['members']:
            path = stage/name; path.parent.mkdir(parents=True, exist_ok=True)
            if name == adt_name:
                path.write_bytes(data); current['members'][name] = hashlib.sha256(data).hexdigest()
            elif name.endswith('/kernel.macho.gpuaddon') and changed_addon is not None:
                addon['write'](path, changed_addon)
                current['members'][name] = hashlib.sha256(path.read_bytes()).hexdigest()
            else: path.symlink_to(candidate/'stage'/name)
        (fixture/'candidate.json').write_text(json.dumps(current))
        result = verify(fixture)
        assert not result['passed'], label
        assert any(expected_error in e for e in result['errors']), (label, result['errors'])
        cases.append(dict(case=label, rejected=True, explicitly_modified_fixture=True))

    for label, mac in [('missing-MAC', None), ('short-MAC', bytes(5)),
                       ('zero-MAC', bytes(6)), ('multicast-MAC', bytes([1, 2, 3, 4, 5, 6]))]:
        modified = copy.deepcopy(tree); chosen = modified[1]['chosen'][0]
        if mac is None: chosen.pop('nezha-wifi-mac')
        else: chosen['nezha-wifi-mac'] = mac
        check(label, modified, expected_error='nezha-wifi-mac' if mac is None else 'MAC')
    for label, value in [('missing-rearm', None), ('disabled-rearm', bytes(4)),
                         ('short-rearm', bytes([1])), ('unknown-rearm', bytes([2, 0, 0, 0]))]:
        modified = copy.deepcopy(tree); chosen = modified[1]['chosen'][0]
        if value is None: chosen.pop('nezha-wifi-autojoin-rearm')
        else: chosen['nezha-wifi-autojoin-rearm'] = value
        check(label, modified, expected_error='rearm')
    for name in ('unixnu-data-extents', 'unixnu-data-blocks'):
        modified = copy.deepcopy(tree); modified[1]['chosen'][0][name] = bytes(16)
        check('persistent-' + name, modified, expected_error='persistent Data mapping')
    check('persistent-Data-argument', argument_change=lambda s: s.replace('sheng-data-persist=0', 'sheng-data-persist=2'),
          expected_error='boot arguments missing')
    check('fixed-reset-enabled', argument_change=lambda s: s.replace('nezha-reboot-after=0', 'nezha-reboot-after=60'),
          expected_error='boot arguments missing')

    if a.gpu_addon_reference is not None:
        script = a.framework.resolve()/'scripts/addon-add-dir.py'
        syntax = ast.parse(script.read_text()); addon = {}
        exec(compile(ast.Module(body=[n for n in syntax.body if isinstance(n,
             (ast.Import, ast.ImportFrom, ast.FunctionDef))], type_ignores=[]), str(script), 'exec'), addon)
        entries = addon['read'](candidate/'stage/EFI/UniXNU/Payloads/kernel.macho.gpuaddon')
        gpu_names = {n for n, _, _ in addon['read'](a.gpu_addon_reference)}
        selected = next(i for i, (n, _, _) in enumerate(entries) if n in gpu_names)
        name, mode, data = entries[selected]
        for label, replacement in [('GPU-entry-missing', None), ('GPU-entry-mode-changed', (name, mode ^ 0o111, data)),
                                   ('GPU-entry-bytes-changed', (name, mode, data + b'fixture-alteration'))]:
            changed = list(entries)
            if replacement is None: changed.pop(selected)
            else: changed[selected] = replacement
            check(label, changed_addon=changed, expected_error='GPU addon')
        check('GPU-entry-duplicated', changed_addon=entries + [entries[selected]], expected_error='production input set')
proof = dict(passed=True, cases=cases, actual_complete_candidate_accepted=True,
             production_validator_used=True, private_values_in_report=False,
             GPU_reference_identity=a.gpu_addon_sha256,
             phone_operations=False)
a.out.write_text(json.dumps(proof, indent=2) + '\n')
print(json.dumps(proof, indent=2))
