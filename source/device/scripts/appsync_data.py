"""Plan a persistent APFS Data profile and bind it to reviewed pinned extents."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import uuid
import zlib


DATA_PATH = "/data/unixnu/ios27/data-appsync.img"
BLOCK = 4096
ALLOCATION_UNIT = 2 * 1024**2
MAX_MAPPED_EXTENTS = 131072


def update_adt(adt, changes, encode_node):
    def decode(offset):
        count, children = struct.unpack_from("<II", adt, offset)
        offset += 8
        properties = {}
        for _ in range(count):
            name, length = struct.unpack_from("<32sI", adt, offset)
            offset += 36
            properties[name.rstrip(b"\0").decode()] = adt[offset:offset + length]
            offset += (length + 3) & ~3
        nodes = []
        for _ in range(children):
            child, offset = decode(offset)
            nodes.append(child)
        return (properties.pop("name").rstrip(b"\0").decode(), properties, nodes), offset

    def encode(node):
        name, props, children = node
        return encode_node(name, list(props.items()), [encode(item) for item in children])

    root, end = decode(0)
    if end != len(adt) or encode(root) != adt:
        raise ValueError("The supplied ADT cannot be reproduced byte for byte")
    chosen, = (props for name, props, _ in root[2] if name == "chosen")
    chosen.update({name: bytes.fromhex(value) for name, value in changes.items()})
    chosen.pop("ephemeral-storage", None)
    return encode(root)


def logical_seed(seed_path, report_path, packed_reader):
    report = json.loads(report_path.read_bytes())
    inspect = runpy.run_path(str(packed_reader))["inspect"]
    metadata, header = inspect(seed_path)
    blocks = struct.unpack_from("<Q", header, 40)[0]
    if (report.get("status") != "complete" or metadata != report["seed"]
            or header[32:36] != b"NXSB" or struct.unpack_from("<I", header, 36)[0] != BLOCK
            or blocks * BLOCK != report["container_bytes"] or blocks * BLOCK > metadata["bytes"]):
        raise ValueError("APFS seed geometry and build receipt disagree")
    volume = str(uuid.UUID(report["volume_uuid"])).upper()
    return metadata["bytes"], bytes.fromhex(metadata["sha256"]), volume


def initial_store(logical_bytes, seed_identity):
    pages, remainder = divmod(logical_bytes, BLOCK)
    if not pages or remainder or len(seed_identity) != 32:
        raise ValueError("Invalid Data seed geometry or identity")
    bitmap = (pages + 8 * BLOCK - 1) // (8 * BLOCK)
    header = struct.pack("<8sIIQ32sI", b"SHNGDATA", 1, 64, pages, seed_identity, 1)
    prefix = (header + struct.pack("<I", zlib.crc32(header))).ljust((1 + bitmap) * BLOCK, b"\0")
    required_bytes = (1 + bitmap + pages) * BLOCK
    allocated_bytes = (required_bytes + ALLOCATION_UNIT - 1) // ALLOCATION_UNIT * ALLOCATION_UNIT
    return prefix, required_bytes, allocated_bytes


def bind(target, old, gpt, guard, minimum_bytes):
    if target["file"] != DATA_PATH or target["size"] < minimum_bytes:
        raise ValueError("AppSync Data store path or size differs from the profile")
    if len(old) != 7 or DATA_PATH in {table["file"] for table in old}:
        raise ValueError("Expected the seven existing protected file mappings")
    _, _, _, partition_blocks = guard["gpt_geometry"](gpt)
    target_runs = guard["extents"](target, max_extents=MAX_MAPPED_EXTENTS)
    protected = []
    protected_blocks = 0
    for table in old:
        for logical, physical, count in guard["extents"](table):
            protected.append((protected_blocks + logical, physical, count))
        protected_blocks += table["size"] // BLOCK
    if len(protected) > MAX_MAPPED_EXTENTS:
        raise ValueError("Protected files exceed the kernel's extent limit")
    spans = sorted((physical, physical + count) for _, physical, count in [*target_runs, *protected])
    if any(lo < 0 or hi > partition_blocks for lo, hi in spans):
        raise ValueError("An extent lies beyond userdata")
    if any(left[1] > right[0] for left, right in zip(spans, spans[1:])):
        raise ValueError("AppSync Data overlaps a protected file")
    return {
        "unixnu-data-extents": b"".join(struct.pack("<QQQ", *run) for run in target_runs).hex(),
        "unixnu-data-blocks": struct.pack("<Q", target["size"] // BLOCK).hex(),
        "unixnu-protected-extents": b"".join(struct.pack("<QQQ", *run) for run in protected).hex(),
        "unixnu-protected-blocks": struct.pack("<Q", protected_blocks).hex(),
    }


def prepare(args):
    logical, identity, volume = logical_seed(args.seed, args.seed_report, args.packed_reader)
    prefix, required, allocated = initial_store(logical, identity)
    props = {"unixnu-data-volume-uuid": (volume + "\0").encode().hex()}
    if args.extents:
        reference = json.loads(args.reference.read_bytes())
        protected = [*reference["tables"].values(), *(reference[key] for key in ("root27_table", "data27_table", "payload27_table"))]
        guard = runpy.run_path(str(args.guard))
        target = json.loads(args.extents.read_bytes())
        props.update(bind(target, protected, args.gpt.read_bytes(), guard, required))
    args.output.mkdir()
    (args.output / "store-prefix.img").write_bytes(prefix)
    report = dict(data_file=DATA_PATH, logical_bytes=logical, store_bytes=required,
                  allocated_bytes=allocated, allocated_mib=allocated // 1024**2,
                  seed_sha256=hashlib.sha256(args.seed.read_bytes()).hexdigest(),
                  seed_identity=identity.hex(), volume_uuid=volume,
                  prefix_sha256=hashlib.sha256(prefix).hexdigest(), prefix_bytes=len(prefix),
                  generation=1, physical_extents_verified=bool(args.extents))
    (args.output / "profile.json").write_text(json.dumps(report, indent=2) + "\n")
    (args.output / "chosen.json").write_text(json.dumps(props, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("seed", "seed-report", "packed-reader", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    for name in ("extents", "reference", "guard", "gpt"):
        parser.add_argument("--" + name, type=Path)
    args = parser.parse_args()
    bound_inputs = (args.extents, args.reference, args.guard, args.gpt)
    if any(bound_inputs) and not all(bound_inputs):
        parser.error("Physical binding requires --extents, --reference, --guard and --gpt")
    prepare(args)
