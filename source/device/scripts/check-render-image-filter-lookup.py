#!/usr/bin/env python3
"""Check the exact 24A446 image-copy getter fixup against its original code.

The checker reuses the retained read-only cache and Capstone. It proves the
instruction, argument and control-flow invariants; framework execution and
physical UIKit latency remain device checks.
"""
import argparse
from collections import Counter
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tomllib
import types

import capstone


FIXUP = ("dyld_shared_cache_arm64e.01,40d3374,"
         "e00315aa01008052499ffc97,"
         "1f2003d51f2003d51f2003d5")
IMAGE = "/System/Library/Frameworks/QuartzCore.framework/QuartzCore"
UUID = "76ce2a6edba4335da5ac77a1c1b286a6"
HEADER_SHA = "786c8d6b3051302440f9330a426cc4e637b4f6c9bb4a2b47f94359c425dc2757"
FUNCTION, END, SITE = 0x1844D3334, 0x1844D34AC, 0x1844D3374
FUNCTION_SHA = "8bbf2ed4f61f8ada5b1d7951a6f58540c2a5ff78b38193626acab6cafce84f7d"
LOOKUP, LOOKUP_END = 0x1843FB0A0, 0x1843FB208
LOOKUP_SHA = "32a5b8d5ad3b5c913b793476022890ecbf76b3bae212a1ca20756a20362ceb17"
BEFORE, AFTER = [bytes.fromhex(x) for x in FIXUP.split(",")[2:]]
def digest(data):
    return hashlib.sha256(data).hexdigest()


def readonly_cache(root):
    """Reuse Cache.read, without its constructor or on-disk range cache writes."""
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("gpu73_cache_reader", root / "cache_reader.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    metadata = json.loads((root / "cache-metadata.json").read_bytes())
    cache = module.Cache.__new__(module.Cache)
    cache.pages, cache.ranges = {}, []
    cache.mappings, cache.slides = metadata["mappings"], metadata["slides"]
    cache.images = json.loads((root / "image-index.json").read_bytes())
    cache.sizes = {}
    for line in (root / "systemos-cache-list.tsv").read_text().splitlines():
        fields = line.split("\t")
        if len(fields) == 4 and fields[0].startswith("dyld_shared_cache_arm64e"):
            cache.sizes[fields[0]] = int(fields[1])

    def chunk(self, name, index):
        key = name, index
        if key in self.pages:
            return self.pages[key]
        offset = index * 65536
        size = min(65536, self.sizes[name] - offset)
        full = root / "full-originals" / name
        retained = root / "ranges" / f"{name}-{offset:x}-{size:x}.bin"
        if full.is_file():
            with full.open("rb") as stream:
                stream.seek(offset)
                data = stream.read(size)
        elif retained.is_file():
            data = retained.read_bytes()
        else:
            data = subprocess.check_output([
                str(root / "apfs-range"), str(module.SYSTEM), module.PREFIX + name,
                "read", str(offset), str(size), "/dev/stdout",
            ], timeout=20)
        assert len(data) == size
        self.pages[key] = data
        return data

    cache.chunk = types.MethodType(chunk, cache)
    return cache, metadata


def original_identity(cache, metadata):
    owner = cache.images[IMAGE]
    raw = cache.read(owner["va"], 32)
    assert struct.unpack_from("<3I", raw) == (0xFEEDFACF, 0x100000C, 0x80000002)
    ncmds, length = struct.unpack_from("<II", raw, 16)
    head = cache.read(owner["va"], 32 + length)
    assert digest(head) == HEADER_SHA and owner["uuid"] == UUID
    pos, uuid, text, link, starts = 32, None, None, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", head, pos)
        if cmd == 0x1B:
            uuid = head[pos + 8:pos + 24].hex()
        elif cmd == 0x19:
            name = head[pos + 8:pos + 24].split(b"\0")[0]
            va, _, offset, _ = struct.unpack_from("<4Q", head, pos + 24)
            if name == b"__TEXT":
                text = va
            elif name == b"__LINKEDIT":
                link = va, offset
        elif cmd == 0x26:
            starts = struct.unpack_from("<II", head, pos + 8)
        pos += size
    assert uuid == UUID
    encoded = cache.read(link[0] + starts[0] - link[1], starts[1])
    addresses, pos, address = [], 0, text
    while pos < len(encoded):
        value, shift = 0, 0
        while True:
            byte = encoded[pos]
            pos += 1
            value |= (byte & 127) << shift
            shift += 7
            if not byte & 128:
                break
        if not value:
            break
        address += value
        addresses.append(address)
    for start, end in [(FUNCTION, END), (LOOKUP, LOOKUP_END)]:
        index = addresses.index(start)
        assert addresses[index + 1] == end
    mapping = next(m for m in cache.mappings if m["va"] <= SITE < m["end"])
    assert mapping["name"] == FIXUP.split(",")[0]
    assert mapping["offset"] + SITE - mapping["va"] == int(FIXUP.split(",")[1], 16)
    return dict(image_uuid=uuid, image_header_sha256=digest(head),
                cache_uuid=metadata["cache_uuid"], function_starts_sha256=digest(encoded))



def instructions(blob, start):
    decoder = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_LITTLE_ENDIAN)
    decoder.detail = True
    rows = {i.address: i for i in decoder.disasm(blob, start)}
    assert len(rows) * 4 == len(blob)
    return rows


def target(instruction):
    return int(instruction.op_str.split(", ")[-1].lstrip("#"), 16)


def flow_edges(rows, calls=False):
    result = []
    for pc, instruction in rows.items():
        name = instruction.mnemonic
        if name == "bl" and calls:
            result.append((pc, name, target(instruction)))
        elif not calls and (name == "b" or name.startswith("b.") or
                            name in ["cbz", "cbnz", "tbz", "tbnz"]):
            result.append((pc, name, target(instruction)))
    return result


def getter_proof(caller):
    original = instructions(caller, FUNCTION)
    modified_blob = caller[:SITE - FUNCTION] + AFTER + caller[SITE - FUNCTION + 12:]
    modified = instructions(modified_blob, FUNCTION)
    changed = [pc for pc in original
               if original[pc].bytes != modified[pc].bytes]
    assert changed == [SITE, SITE + 4, SITE + 8]
    assert all(modified[pc].mnemonic == "nop" for pc in changed)
    expected = {
        0x1844D3360: ("mov", "x21, x0"),
        0x1844D3364: ("mov", "w1, #0"),
        0x1844D3368: ("bl", "#0x1843fb0a0"),
        0x1844D336C: ("cmp", "w0, #0x1f1"),
        0x1844D3370: ("cset", "w19, eq"),
        SITE: ("mov", "x0, x21"),
        SITE + 4: ("mov", "w1, #0"),
        SITE + 8: ("bl", "#0x1843fb0a0"),
        0x1844D3380: ("cmp", "w0, #0x1f1"),
        0x1844D3384: ("b.eq", "#0x1844d33ac"),
        0x1844D3388: ("cmp", "w0, #0x2f5"),
        0x1844D338C: ("b.eq", "#0x1844d33ac"),
    }
    for pc, expected_instruction in expected.items():
        actual = original[pc]
        assert (actual.mnemonic, actual.op_str) == expected_instruction
    # Capstone5.0.6 reports CMP's source as written. Check the actual destination
    # fields: SUBS to WZR only sets NZCV; CSET writes W19, and neither writes W0.
    cmp_word, cset_word = struct.unpack("<2I", caller[0x1844D336C - FUNCTION:0x1844D3374 - FUNCTION])
    assert cmp_word == 0x7107C41F and cmp_word & 31 == 31
    assert cset_word == 0x1A9F17F3 and cset_word & 31 == 19
    writes = {"0x1844d336c": ["nzcv"], "0x1844d3370": ["w19"]}
    for pc in changed:
        assert not modified[pc].regs_access()[1]
    before_calls, after_calls = flow_edges(original, True), flow_edges(modified, True)
    removed = [(SITE + 8, "bl", LOOKUP)]
    assert [row for row in before_calls if row not in removed] == after_calls
    assert Counter(t for _, _, t in before_calls)[LOOKUP] == 2
    assert Counter(t for _, _, t in after_calls)[LOOKUP] == 1
    assert flow_edges(original) == flow_edges(modified)
    reference_targets = {
        0x1843EBEA8: "ancestor_context_id",
        0x184411EBC: "retain_context_with_id",
        0x18801BE00: "renderContext",
        0x18813B380: "weak-context-wrapper",
        0x184409754: "Context::unref",
    }
    reference_calls = [dict(site=hex(pc), target=hex(t), name=reference_targets[t])
                       for pc, _, t in before_calls if t in reference_targets]
    assert [row for row in before_calls if row[2] in reference_targets] == [
        row for row in after_calls if row[2] in reference_targets]
    return dict(
        modified_sha256=digest(modified_blob), changed_instruction_addresses=[hex(pc) for pc in changed],
        both_calls_receive_the_same_saved_minificationFilter=True, both_creation_arguments_zero=True,
        first_result_survives_cmp_cset_and_nops=True, intervening_register_writes=writes,
        first_w19_predicate_and_downstream_w0_comparisons_preserved=True,
        all_other_instruction_bytes_identical=True, conditional_branch_edges_identical=True,
        only_removed_call=dict(site=hex(SITE + 8), target=hex(LOOKUP)),
        reference_calls_identical=reference_calls, original_lookup_calls=2, modified_lookup_calls=1)


def lookup_mode_proof(lookup):
    """Follow the original CFG with w1=0 and the ABI's callee-saved x20."""
    rows = instructions(lookup, LOOKUP)
    assert (rows[0x1843FB0CC].mnemonic, rows[0x1843FB0CC].op_str) == ("mov", "x20, x1")
    assert (rows[0x1843FB17C].mnemonic, rows[0x1843FB17C].op_str) == (
        "cbz", "w20, #0x1843fb1e0")
    writes20 = [pc for pc, instruction in rows.items() if
                {"x20", "w20"}.intersection(
                    instruction.reg_name(r) for r in instruction.regs_access()[1])]
    assert writes20 == [0x1843FB0CC, 0x1843FB124]
    assert (rows[0x1843FB124].mnemonic, rows[0x1843FB124].op_str) == (
        "ldp", "x20, x19, [sp, #0x60]")
    pending, seen = [(LOOKUP, False)], set()
    while pending:
        pc, mode_known = pending.pop()
        if (pc, mode_known) in seen:
            continue
        seen.add((pc, mode_known))
        instruction = rows[pc]
        name = instruction.mnemonic
        if pc == 0x1843FB0CC:
            mode_known = True
        elif pc == 0x1843FB124:
            mode_known = False  # The epilogue restores the caller's X20.
        if name == "retab":
            continue
        if name == "bl" and target(instruction) == 0x188138130:
            continue  # The original stack-check failure does not return.
        if name == "b":
            following = [target(instruction)]
        elif name in ["cbz", "cbnz"] and instruction.op_str.startswith("w20, "):
            assert mode_known
            following = [target(instruction)] if name == "cbz" else [pc + 4]
        elif name.startswith("b.") or name in ["cbz", "cbnz", "tbz", "tbnz"]:
            following = [pc + 4, target(instruction)]
        else:
            following = [pc + 4]  # BL returns; x20 is callee-saved by the existing ABI.
        for next_pc in following:
            assert next_pc in rows
            pending.append((next_pc, mode_known))
    reachable = {pc for pc, _ in seen}
    registration = [pc for pc in reachable if 0x1843FB180 <= pc < 0x1843FB1E0]
    assert not registration
    calls = [dict(site=hex(pc), target=hex(target(instruction)))
             for pc, instruction in rows.items()
             if pc in reachable and instruction.mnemonic == "bl"]
    assert any(row["site"] == "0x1843fb1f0" for row in calls)
    return dict(
        creation_mode_zero_propagates_to_the_only_mode_branch=True,
        registration_and_counter_write_region_unreachable=True,
        original_helper_bytes_unchanged=True,
        first_lookup_may_still_initialize_the_original_name_table=True,
        callee_saved_x20_abi_used=True, reachable_instruction_count=len(reachable),
        reachable_call_sites=calls, classifier_is_lookup_only_in_this_call_mode=True)


def minification_selector(cache):
    address = 0x18801B390
    raw = cache.read(address, 12)
    adrp, add, branch = struct.unpack("<3I", raw)
    assert adrp & 0x9F00001F == 0x90000001
    assert add & 0xFFC003FF == 0x91000021
    immediate = ((adrp >> 29) & 3) | (((adrp >> 5) & 0x7FFFF) << 2)
    if immediate & (1 << 20):
        immediate -= 1 << 21
    selector = (address & ~4095) + immediate * 4096 + ((add >> 10) & 0xFFF)
    assert cache.cstring(selector) == "minificationFilter"
    assert branch & 0xFC000000 == 0x14000000
    return dict(stub=hex(address), selector_address=hex(selector),
                selector="minificationFilter", stub_sha256=digest(raw))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--board", type=Path, default=Path(__file__).resolve().parents[1] / "board.toml")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--observed-symbols", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    assert not args.out.exists(), "Keep previous qualification results"
    fixups = tomllib.loads(args.board.read_text())["payload"]["text_fixups"]
    assert FIXUP in fixups and len(fixups) == len(set(fixups))
    prior = json.loads(args.baseline.read_bytes()) if args.baseline else None
    if prior:
        assert [entry for entry in fixups if entry in prior["prior_fixups"]] == prior["prior_fixups"]
    cache, metadata = readonly_cache(args.cache)
    identity = original_identity(cache, metadata)
    observed = json.loads(args.observed_symbols.read_bytes())
    assert observed["cache_uuid"] == identity["cache_uuid"]
    bindings = [b for b in observed["bindings"] if b["original"]["path"] == IMAGE]
    assert len(bindings) == 1 and bindings[0]["original"]["uuid"] == UUID
    binding = bindings[0]
    assert binding["observed"]["header"] == binding["original"]["va"] + binding["observed"]["slide"]
    assert observed["original_image_headers"][IMAGE]["header_sha256"] == HEADER_SHA
    caller, lookup = cache.read(FUNCTION, END - FUNCTION), cache.read(LOOKUP, LOOKUP_END - LOOKUP)
    assert digest(caller) == FUNCTION_SHA and digest(lookup) == LOOKUP_SHA
    assert caller[SITE - FUNCTION:SITE - FUNCTION + 12] == BEFORE
    result = dict(
        passed=True, qualification_kind="original-instruction-dataflow-and-CFG",
        fixup=FIXUP, board_fixup_count=len(fixups),
        prior_fixups_retained=len(prior["prior_fixups"]) if prior else None,
        original_identity=identity, observed_image_binding=binding,
        function_sha256=FUNCTION_SHA, lookup_sha256=LOOKUP_SHA,
        getter_proof=getter_proof(caller), lookup_mode_proof=lookup_mode_proof(lookup),
        selector_proof=minification_selector(cache),
        decoder="Capstone " + capstone.__version__,
        checker_sha256=digest(Path(__file__).read_bytes()),
        cache_reader_sha256=digest((args.cache / "cache_reader.py").read_bytes()),
        all_ancestor_colour_and_reference_code_retained=True,
        original_framework_execution_performed=False, PAC_instructions_unchanged=True,
        target_frame_latency_verified=False, phone_operations=False,
        limits=["This qualification checks the original code and register/control-flow invariants.",
                "It does not execute CoreFoundation, Objective-C or the iPhone getter.",
                "The change saves one lookup in this getter, not the ancestor traversal sampled at7475."])
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps({key: result[key] for key in
                     ["passed", "qualification_kind", "decoder", "board_fixup_count",
                      "prior_fixups_retained", "target_frame_latency_verified"]}, indent=2))


if __name__ == "__main__":
    main()
