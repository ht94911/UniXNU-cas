#!/usr/bin/env python3
"""Check real runtime file requests against the production RAM input catalog."""
import importlib.util
from pathlib import Path
import re
import shutil
import tempfile

root = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('firmware_catalog', root/'tools/prepare-wifi27-firmware.py')
catalog = importlib.util.module_from_spec(spec); spec.loader.exec_module(catalog)
names = catalog.production_names(root)
assert len(names) == 6 and names[-1] == 'peach/qdss_trace_config_v2.cfg'
with tempfile.TemporaryDirectory(prefix='wifi27-closure-') as temporary:
    fixture = Path(temporary)
    files = ('NezhaWifiFirmware.c', 'NezhaWifiPlatform.h', 'pandora_wifi.c', 'qcom/PeachWlfw.c')
    for name in files:
        source = root/'package/NezhaWcn7860'/name
        target = fixture/'package/NezhaWcn7860'/name
        target.parent.mkdir(parents=True, exist_ok=True); shutil.copyfile(source, target)
    header = fixture/'package/NezhaWcn7860/NezhaWifiPlatform.h'
    loader = fixture/'package/NezhaWcn7860/NezhaWifiFirmware.c'
    original_header, original_loader = header.read_text(), loader.read_text()
    for name in ('peach/qdss_trace_config_v2.cfg', 'peach/phy_ucode20.elf'):
        header.write_text(original_header.replace('FIRMWARE_FILES 6u', 'FIRMWARE_FILES 5u'))
        removed, count = re.subn(r'\{"' + re.escape(name) + r'", NULL, 0\},', '', original_loader)
        assert count == 1
        loader.write_text(removed)
        # The old five-slot input was internally count-consistent. Its real
        # upstream runtime dependency, rather than the count alone, must fail.
        try: catalog.production_names(fixture)
        except ValueError: pass
        else: raise AssertionError('required runtime input omitted: '+name)
        print('PASS missing required input rejected:', name)
    header.write_text(original_header)
    loader.write_text(original_loader.replace('peach/qdss_trace_config_v2.cfg', 'peach/not-requested.cfg'))
    try: catalog.production_names(fixture)
    except ValueError: pass
    else: raise AssertionError('unrequested input accepted')
    print('PASS exact catalog, fallback group and unused input bounds; no private data or device operation')
