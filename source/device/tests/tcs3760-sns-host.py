#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate explicit SNS schema vectors, replay them through the real C codec.

No vector here is a raw SSC capture. Source references are cached and read-only;
the optional cached libsnsapi metadata proves the selected device's IDL profile.
No phone, transport session, network fetch, kernel/native build or upload occurs.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

REVISION = "20bb8ae36c93fc16bbadda0e0a83f930c0c8a271"
BUILD_ID = "43d9c79dc87a43675a494780da249d3f"
QCOM_SHA = {
    "QcomQrtr.c": "d22ff8572b93424f1f03138204a44e10b444d0cb62b6be4f1c57b7d3b2ddbc74",
    "QcomQrtr.h": "3ead40f5f996497224ebef92e2e67820aa8372bab0a21646c15df954baba84f1",
}
DEFAULT_QCOM = Path("/home/hua/nezha-work/ios27/audio27-codex/"
                    "ci-gpu023-audio043/source/device/package/audio27/upstream")
DEFAULT_LIB = Path("/home/hua/nezha-work/ios27/baseband27-codex/research/"
                   "phone-readonly-20261107/pulled/bb27/vb/vendor/lib64/libsnsapi.so")
DEFAULT_REFERENCES = Path("/home/hua/nezha-work/ios27/brightness27-codex/"
                          "hardware005-observation/als-transport-research/public-source")
UID = (0x1122334455667788, 0x99AABBCCDDEEFF00)
LOOKUP = (0xABABABABABABABAB,) * 2
CLIENT = 0x8877665544332211
TIMESTAMP = 0x1020304050607080


def sha(data):
    return hashlib.sha256(data).hexdigest()


def varint(value):
    encoded = bytearray()
    while value > 127:
        encoded.append((value & 127) | 128)
        value >>= 7
    encoded.append(value)
    return bytes(encoded)


def field(number, wire, value):
    prefix = varint((number << 3) | wire)
    if wire == 0:
        return prefix + varint(value)
    if wire == 1:
        return prefix + struct.pack("<Q", value)
    if wire == 5:
        return prefix + struct.pack("<I", value)
    if wire == 2:
        return prefix + varint(len(value)) + value
    raise ValueError(wire)


def suid(value):
    return field(1, 1, value[0]) + field(2, 1, value[1])


def request(value, msg_id, delivery, payload):
    # Fields are taken from sns_client.proto, not the C encoder.
    suspend = field(1, 0, 1) + field(2, 0, delivery)
    std = field(2, 2, payload) if payload is not None else b""
    return (field(1, 2, suid(value)) + field(2, 5, msg_id)
            + field(3, 2, suspend) + field(4, 2, std))


def qmi(kind, transaction, message, values):
    body = b"".join(struct.pack("<BH", tag, len(value)) + value for tag, value in values)
    return struct.pack("<BHHH", kind, transaction, message, len(body)) + body


def qmi_request(transaction, payload):
    return qmi(0, transaction, 0x20, [(1, struct.pack("<H", len(payload)) + payload)])


def sns_event(msg_id, time, payload):
    return field(1, 5, msg_id) + field(2, 1, time) + field(3, 2, payload)


def qmi_report(source, events):
    payload = field(1, 2, suid(source))
    payload += b"".join(field(2, 2, sns_event(*event)) for event in events)
    return qmi(4, 0, 0x21, [(1, struct.pack("<Q", CLIENT)),
                            (2, struct.pack("<H", len(payload)) + payload)])


def make_vectors():
    query = field(1, 2, b"ambient_light") + field(2, 0, 1) + field(3, 0, 1)
    discovery = field(1, 2, b"ambient_light")
    float_word = struct.unpack("<I", struct.pack("<f", 59.95))[0]
    unpacked = field(1, 5, float_word) + field(2, 0, 3)
    packed = field(1, 2, struct.pack("<ff", 59.95, 11.0)) + field(2, 0, 3)
    vectors = {
        "lookup-request": qmi_request(0x1234, request(LOOKUP, 512, 0, query)),
        "on-change-request": qmi_request(0x5678, request(UID, 514, 1, None)),
        "disable-request": qmi_request(0x5678, request(UID, 10, 1, None)),
        "lookup-report": qmi_report(LOOKUP, [(768, TIMESTAMP, discovery + field(2, 2, suid(UID)))]),
        "lookup-empty-report": qmi_report(LOOKUP, [(768, TIMESTAMP, discovery)]),
        "envelope-empty-report": qmi_report(LOOKUP, []),
        "physical-config-report": qmi_report(UID, [(768, TIMESTAMP, b"")]),
        "sample-unpacked-report": qmi_report(UID, [(1025, TIMESTAMP, unpacked)]),
        "sample-packed-report": qmi_report(UID, [(1025, TIMESTAMP, packed)]),
        "sample-zero-report": qmi_report(UID, [(1025, TIMESTAMP, field(1, 5, 0) + field(2, 0, 3))]),
        "sample-unreliable-report": qmi_report(UID, [(1025, TIMESTAMP, field(1, 5, float_word) + field(2, 0, 0))]),
        "error-report": qmi_report(UID, [(130, TIMESTAMP, field(1, 0, 3))]),
        "response-success": qmi(2, 0x1234, 0x20, [(2, b"\0" * 4),
                                                (16, struct.pack("<Q", CLIENT)),
                                                (17, b"\0" * 4)]),
    }
    # Additional independent exact byte check: no writer decides these lengths.
    assert len(vectors["lookup-request"]) == 66
    assert len(vectors["on-change-request"]) == 45
    assert len(vectors["disable-request"]) == 45
    assert float_word == 0x426FCCCD
    return vectors


def reference_provenance(root):
    references = []
    if not root.is_dir():
        return {"available": False, "path": str(root), "files": []}
    for dirname in [REVISION, "b5e5bb9ed6c92442fd502b3e726d7c8024dc0763", "android-15.0.0_r1"]:
        manifest = root / dirname / "manifest.json"
        if not manifest.is_file():
            continue
        record = json.loads(manifest.read_text())
        items = [dict(record, path="sensors.h")] if dirname == "android-15.0.0_r1" else record["files"]
        for item in items:
            if "sha256" not in item:
                continue
            path = root / dirname / Path(item["path"]).name
            data = path.read_bytes()
            if sha(data) != item["sha256"] or len(data) != item["bytes"]:
                raise RuntimeError(f"cached reference changed: {path}")
            references.append({k: item[k] for k in ["path", "url", "bytes", "sha256"]})
    return {"available": True, "path": str(root), "files": references,
            "usage": "Protocol ABI facts only; independent implementation, no copied vendor code.",
            "public_same_family_idl": "1.2, only first four descriptors reused after actual 1.4 comparison"}


def actual_idl_provenance(path):
    if not path.is_file():
        return {"available": False, "path": str(path)}
    data = path.read_bytes()
    if bytes.fromhex(BUILD_ID) not in data:
        raise RuntimeError("unexpected cached libsnsapi build ID")
    service = struct.unpack_from("<IIII", data, 0x12C000)
    counts = struct.unpack_from("<HHH", data, 0x12C010)
    pointers = struct.unpack_from("<QQQ", data, 0x12C018)
    minor = struct.unpack_from("<I", data, 0x12C038)[0]
    assert service == (6, 1, 400, 62016)
    assert counts == (3, 3, 2)
    assert pointers == (0x4C780, 0x4C792, 0x4C7A4)
    assert minor == 4
    expected = [
        (0x1E, 0x1000, 0), (0x20, 0, 1009), (0x23, 4, 0),
        (0x1E, 0x1001, 8204), (0x20, 1, 25), (0x23, 5, 25),
        (0x21, 2, 1016), (0x22, 3, 62016),
    ]
    rows = [struct.unpack_from("<HHH", data, 0x4C780 + i * 6) for i in range(8)]
    assert rows == expected
    descriptors = [
        (0x4C7B0, "017004e80304c11080ed03"),
        (0x4C7BB, "020700000148100310c411021c"),
        (0x4C7C8, "01030082700ce80304"),
        (0x4C7D1, "01030082700c30f204"),
    ]
    for offset, encoded in descriptors:
        value = bytes.fromhex(encoded)
        assert data[offset:offset + len(value)] == value
    # Actual getter checks 1,4,6. This does not execute code from the library.
    getter_hex = "5f2403d55f180071880500b02008447a08d544f90008417ae013889ac0035fd6"
    assert data[0x7870C:0x7872C].hex() == getter_hex
    return {
        "available": True, "path": str(path), "bytes": len(data), "sha256": sha(data),
        "build_id": BUILD_ID, "service_id": 400, "idl_major": 1, "idl_minor": minor,
        "idl_tool": 6, "service_object_offset": "0x12c000",
        "table_offset": "0x4c780", "tables": [list(row) for row in rows],
        "descriptors": [{"offset": hex(offset), "hex": encoded} for offset, encoded in descriptors],
        "getter": {"offset": "0x7870c", "hex": getter_hex, "arguments": [1, 4, 6]},
        "wire_array_length_bytes": 2, "normal_qmi_report_max": 1023, "normal_qrtr_report_max": 1056,
        "out_of_scope": ["jumbo 0x22", "unknown extra request 0x23"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qcom-dir", type=Path, default=DEFAULT_QCOM)
    parser.add_argument("--reference-root", type=Path, default=DEFAULT_REFERENCES)
    parser.add_argument("--libsnsapi", type=Path, default=DEFAULT_LIB)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--cc", default="gcc")
    args = parser.parse_args()
    device = Path(__file__).resolve().parents[1]
    output = (args.output or device / "build" / "tcs3760-sns-host").resolve()
    output.mkdir(parents=True, exist_ok=True)
    fixtures = output / "fixtures"
    fixtures.mkdir(exist_ok=True)
    for name, expected_sha in QCOM_SHA.items():
        if sha((args.qcom_dir / name).read_bytes()) != expected_sha:
            raise RuntimeError(f"pinned QRTR framing source changed: {name}")
    vectors = make_vectors()
    vector_records = []
    for name, data in vectors.items():
        path = fixtures / f"{name}.bin"
        path.write_bytes(data)
        vector_records.append({"name": name, "kind": "unsent request" if name.endswith("request") else "generated schema replay",
                               "bytes": len(data), "sha256": sha(data), "hex": data.hex(),
                               "physical_capture": False})
    source_paths = [device / "package/als/Tcs3760Sns.h", device / "package/als/Tcs3760Sns.c",
                    device / "tests/tcs3760-sns.c", Path(__file__).resolve()]
    provenance = {
        "qualification": "host source/schema model only", "raw_ssc_packets_available": False,
        "actual_hardware_sample_decode_proved": False, "generated_vectors": vector_records,
        "model_identity": {"suid": [hex(x) for x in UID], "client_id": hex(CLIENT),
                           "timestamp": hex(TIMESTAMP), "physical_identity": False},
        "sample_units": "IEEE binary32 calibrated SI lux, first repeated float; raw bits and SSC timestamps preserved",
        "sample_status": {"0": "unreliable", "1": "low", "2": "medium", "3": "high"},
        "on_change": "message 514, empty sns_std_request; no invented sampling rate",
        "profile": {"service": 400, "idl": "1.7", "request": 32, "report": 33,
                    "disable": 10, "lookup_source": [hex(x) for x in LOOKUP],
                    "lookup_message": 512, "lookup_or_physical_config_event": 768,
                    "sample_event": 1025, "error_event": 130},
        "sources": [{"path": str(path), "sha256": sha(path.read_bytes())} for path in source_paths],
        "qrtr": {"revision": "460179565a018c741b93e0b1efa07c55d4de497a", "files": QCOM_SHA,
                 "source": str(args.qcom_dir), "usage": "Existing QMI parser/TLV and host QRTR framing tests; no added link owner."},
        "historical_libsnsapi_idl": actual_idl_provenance(args.libsnsapi),
        "current_idl_profile_evidence": str(device / "docs/als/als006-qmi-profile.json"),
        "cached_public_references": reference_provenance(args.reference_root),
    }
    (output / "provenance.json").write_text(json.dumps(provenance, indent=2) + "\n")
    binary = output / "tcs3760-sns-host"
    command = [args.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-pedantic", "-g", "-O1",
               "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
               "-I", str(device / "package/als"), "-I", str(args.qcom_dir),
               str(device / "tests/tcs3760-sns.c"), str(device / "package/als/Tcs3760Sns.c"),
               str(args.qcom_dir / "QcomQrtr.c"), "-o", str(binary)]
    compiler = subprocess.run([args.cc, "--version"], text=True, capture_output=True, check=True).stdout.splitlines()[0]
    compiled = subprocess.run(command, text=True, capture_output=True)
    (output / "compile.log").write_text(compiled.stdout + compiled.stderr)
    if compiled.returncode:
        sys.stderr.write(compiled.stderr)
        return compiled.returncode
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    run = subprocess.run([str(binary), str(fixtures)], text=True, capture_output=True, env=env)
    (output / "run.log").write_text(run.stdout + run.stderr)
    result = {"compiler": compiler, "compile_command": command, "compile_exit": compiled.returncode,
              "run_command": [str(binary), str(fixtures)], "run_exit": run.returncode,
              "sanitizers": ["AddressSanitizer", "UndefinedBehaviorSanitizer"],
              "result": run.stdout.strip(), "binary_sha256": sha(binary.read_bytes()),
              "limits": "Generated vectors and host framing only. Native/archive, owner integration and hardware remain separate."}
    (output / "qualification.json").write_text(json.dumps(result, indent=2) + "\n")
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    print(f"Qualification: {output}")
    return run.returncode


if __name__ == "__main__":
    sys.exit(main())
