# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Consume only new039 worker/H3 output through the retained integrity parser."""
from pathlib import Path
import json
import sys
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from log_format import inspect_log

out = Path(sys.argv[1]).resolve()
report = {"new_worker_cases": [], "h3_cases": [], "crc_negative_cases": []}


def fields(record):
    result = {}
    for field in record.split()[1:]:
        key, value = field.split("=", 1)
        result[key] = None if value == "none" else int(value)
    return result


for case in range(6):
    rows = (out / f"runtime-policy-{case}.txt").read_bytes()
    lines = rows.splitlines(keepends=True)
    assert all(line.startswith(b"T3 ") and line.endswith(b"\n") and len(line) < 1024 for line in lines)
    if case == 4:
        assert not lines
        report["new_worker_cases"].append({"case": case, "disabled": True, "records": 0})
        continue
    assert lines
    prefix = b"NEZHA_POWER_LOG_V1 scoped connector policy\n" + rows
    footer = (f"END_NEZHA_POWER_LOG_V1 records={len(lines)} dropped=0 "
              f"crc32={zlib.crc32(prefix):08x} capped=0\n").encode()
    meta, parsed = inspect_log(prefix + footer)
    assert meta["complete"] and meta["crc_verified"] and meta["record_count_valid"]
    assert meta["record_types"] == {"T3": len(lines)}
    values = [fields(record) for record in parsed]
    if case == 3:
        assert all(row["thermal_vote"] == 0 and "allowed" not in row for row in values)
    else:
        assert all(row["thermal_vote"] == 1 and row["board_valid"] == 0 for row in values)
        for row in values:
            for channel in (0, 1):
                if not row["valid"] & (1 << channel):
                    assert row[f"cc{channel}"] is None
                if not row["temp_mask"] & (1 << channel):
                    assert row[f"tc{channel}"] is None
                if not (row["rate_mask"] | row["rate_init"]) & (1 << channel):
                    assert row[f"rate{channel}"] is None
            if row["temp_mask"] != 3:
                assert row["effective_c"] is None and not row["allowed"]
            if not row["selected_valid"] and not row["selected_init"]:
                assert row["selected_rate"] is None
        if case < 3:
            assert any(row["valid"] == 3 and row["rate_init"] == 3 for row in values)
            rebuilt = [row for row in values if row["valid"] == 3 and not row["rate_mask"] and not row["rate_init"]]
            assert rebuilt and all(not row["allowed"] and not row["complete"] for row in rebuilt)
            assert values[-1]["allowed"] == values[-1]["complete"] == values[-1]["policy_enabled"] == 1
            if case == 0:
                assert any(row["latch"] for row in values) and all(row["latch"] for row in rebuilt)
            elif case == 1:
                assert any(row["wait"] and not row["latch"] for row in values)
                assert all(row["wait"] and not row["latch"] for row in rebuilt)
            else:
                assert values[-1]["cid"] == values[-1]["cid_valid"] == 1
        else:
            assert all(row["valid"] == 2 and row["temp_mask"] == 0 and row["cc0"] is None for row in values)

    altered = prefix.replace(b"thermal_vote=", b"thermal_votf=", 1)
    invalid, _ = inspect_log(altered + footer)
    assert not invalid["complete"] and not invalid["crc_verified"] and "CRC mismatch" in invalid["integrity_errors"]
    missing, _ = inspect_log(prefix)
    assert not missing["complete"] and not missing["crc_verified"]
    partial, recovered = inspect_log(prefix[:-5])
    assert not partial["complete"] and not partial["crc_verified"] and partial["partial_tail_bytes"]
    assert len(recovered) == len(lines) - 1
    report["new_worker_cases"].append({"case": case, "records": len(lines), "max_line_bytes": max(map(len, lines)),
                                       "crc_verified": True, "feature": case != 3})
    report["crc_negative_cases"].append({"case": case, "tampered": True, "missing_footer": True, "partial_record": True})

records = {}
for line in (out / "diagnostic-policy.jsonl").read_text().splitlines():
    row = json.loads(line)
    assert row["case"] not in records
    records[row["case"]] = row["payload"]

for case in ("healthy", "incomplete", "withdrawn", "initialized", "raw_stale", "max_width"):
    data = records[case]
    assert data["type"] == "connector_policy" and data["enabled"] is True
    assert data["signals"]["board"] == {"valid": False, "c": None}
    assert len(data["vote"]["cohort"]["rows"]) == 2
    report["h3_cases"].append({"case": case, "json_parsed": True})

healthy = records["healthy"]
assert healthy["signals"]["cid"] == {"value": 1, "valid": True, "error": 0, "at_ms": 2980, "fresh": True}
assert healthy["vote"]["rates_c_per_s"] == [-3, -2]
assert healthy["vote"]["cohort"]["generation"] == 2 and healthy["effective_policy"]["enabled"] is True
incomplete = records["incomplete"]
assert incomplete["enabled"] is True and incomplete["vote"]["decision_complete"] is False
assert incomplete["vote"]["charge_allowed"] is False and incomplete["vote"]["cooldown_wait"] is True
assert incomplete["jeita"][2] == 1 and incomplete["effective_policy"]["enabled"] is False
withdrawn = records["withdrawn"]["vote"]
assert withdrawn["temperature_c"] == [None, None] and withdrawn["effective_c"] is None
assert withdrawn["rates_c_per_s"] == [None, None] and withdrawn["selected"]["rate"] is None
assert withdrawn["cohort"]["rows"][0][2] == 30000 and withdrawn["cohort"]["rows"][0][3:5] == [None, None]
initialized = records["initialized"]["vote"]
assert initialized["rate_valid_mask"] == 0 and initialized["rate_initialized_mask"] == 3
assert initialized["rates_c_per_s"] == [0, 0] and initialized["selected"]["valid"] is False
assert initialized["selected"]["initialized"] is True
raw_stale = records["raw_stale"]["signals"]
assert raw_stale["cid"]["valid"] is True and raw_stale["cid"]["fresh"] is False and raw_stale["cid"]["value"] == 1
assert raw_stale["otg_plugin"]["valid"] is True and raw_stale["otg_plugin"]["fresh"] is False
maximum = records["max_width"]
assert maximum["vote"]["rates_c_per_s"] == [-(1 << 63), (1 << 63) - 1]
assert maximum["vote"]["cohort"]["generation"] == (1 << 64) - 1
for case, enable in (("snapshot_denied", 0), ("snapshot_allowed", 1)):
    snapshot = records[case]
    assert snapshot["mode"] == 5 and len(snapshot["meta"]) == len(snapshot["policy"]) == 14
    assert snapshot["policy"][8] == enable
assert records["h2_enabled"]["thermal_vote"] is True and records["h2_disabled"]["thermal_vote"] is False
report["snapshot_contract"] = {"meta_columns": 14, "policy_columns": 14, "capacity_bytes": 2048,
                               "effective_enable": [0, 1]}
report["complete"] = True
(out / "consumer-qualification.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS new039 consumers: six worker outputs, H3 JSON/original evidence, actual combined SNAPSHOT, H2 feature flag; original CRC rejects tamper/missing/partial")
