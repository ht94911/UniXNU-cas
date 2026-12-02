#!/usr/bin/env python3
"""Execute the 24A446 nil-status notification branch with external calls modelled.

The supplied Apple function remains private. Unicorn executes its instructions;
Objective-C ownership and framework calls are explicit host models. This checks
the conditional change and ARC/block ordering, not iPhone UIKit performance.
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import struct
import tomllib

import unicorn
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm64_const import (
    UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_LR,
    UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2,
    UC_ARM64_REG_X3, UC_ARM64_REG_X8, UC_ARM64_REG_X19,
    UC_ARM64_REG_X20, UC_ARM64_REG_X21, UC_ARM64_REG_X22,
)

FIXUP = ("dyld_shared_cache_arm64e.07,da6f58,"
         "6905009020b143fde00b00fd08410091,"
         "b60100b40900b852e90b00f908410091")
FUNCTION = 0x1991A6EC4
END = 0x1991A6FC4
SITE = 0x1991A6F58
FUNCTION_SHA = "5c798a05435d752adf30c360feef15ff9891db33f7d9859015a44a01102fa4b9"
BEFORE = bytes.fromhex(FIXUP.split(",")[2])
AFTER = bytes.fromhex(FIXUP.split(",")[3])
RET = struct.pack("<I", 0xD65F03C0)
NAMES = {
    0x1A00F7910: "retain-language-x2",
    0x1A002A030: "preferences-for-context",
    0x1A00F7630: "claim-autoreleased-return",
    0x1A0025760: "offline-status",
    0x1A0009930: "keys-passing-test",
    0x1A00F7870: "release-x8",
    0x1A00F7800: "release-x22",
    0x1A00F77F0: "release-x21",
    0x1A00F7010: "dispatch-async",
    0x19917EBBC: "offline-language",
    0x1A00F7780: "release-x0",
    0x1A00F77C0: "release-x19",
}


def execute(blob, patched, status, cached, supports_language, slide):
    """Run all function instructions except PAC, with deterministic call models."""
    u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    pages = set()

    def memory(address, size=1):
        for base in range(address & ~4095, (address + size + 4095) & ~4095, 4096):
            if base not in pages:
                u.mem_map(base, 4096)
                pages.add(base)

    def put64(address, value):
        memory(address, 8)
        u.mem_write(address, struct.pack("<Q", value))

    def get64(address):
        return struct.unpack("<Q", u.mem_read(address, 8))[0]

    def reg(number):
        return u.reg_read(number)

    def setreg(number, value):
        u.reg_write(number, value)

    body = bytearray(blob)
    if patched:
        body[SITE-FUNCTION:SITE-FUNCTION+16] = AFTER
    memory(FUNCTION+slide, len(body))
    u.mem_write(FUNCTION+slide, bytes(body))
    for address in NAMES:
        memory(address+slide, 4)
        u.mem_write(address+slide, RET)
    # The original global pointer and block constants are read by the function.
    put64(0x1E0C6B078+slide, 0x340000)
    put64(0x1E016AF10+slide, 0x350000)
    put64(0x199252760+slide, 0xC0000000)
    memory(0x200000, 0x10000)
    self_object, language, preferences, status_object, array, queue = (
        0x300000, 0x310000, 0x320000, 0x330000, 0x360000, 0x370000)
    put64(self_object+0x20, array if cached else 0)
    put64(self_object+0x50, queue)
    put64(self_object+0xB0, 0x380000)
    sentinel = 0x3F0000
    memory(sentinel, 4)
    u.mem_write(sentinel, RET)
    initial_sp = 0x20F000
    setreg(UC_ARM64_REG_SP, initial_sp)
    setreg(UC_ARM64_REG_X0, self_object)
    setreg(UC_ARM64_REG_X2, language)
    setreg(UC_ARM64_REG_X3, 1)
    setreg(UC_ARM64_REG_LR, sentinel)
    preserved = {r: 0xABC000+r for r in
                 [UC_ARM64_REG_X19, UC_ARM64_REG_X20, UC_ARM64_REG_X21, UC_ARM64_REG_X22]}
    for r, value in preserved.items():
        setreg(r, value)
    calls = []
    releases = []
    notifications = []
    finished = False
    # PAC retains all original source bytes. Unicorn has no iPhone PAC keys.
    # These five PAC instructions do not control the new nil/non-nil branch.
    pac_nops = {FUNCTION, 0x1991A6F50, 0x1991A6F70}

    def visit(uc, pc, size, _):
        nonlocal finished
        if pc == sentinel:
            finished = True
            uc.emu_stop()
            return
        original_pc = pc-slide
        if original_pc in pac_nops:
            setreg(UC_ARM64_REG_PC, pc+4)
            return
        if original_pc == 0x1991A6FC0:  # retab, with PAC authentication modelled
            setreg(UC_ARM64_REG_PC, reg(UC_ARM64_REG_LR))
            return
        name = NAMES.get(original_pc)
        if name is None:
            return
        calls.append(name)
        if name == "retain-language-x2":
            assert reg(UC_ARM64_REG_X2) == language
            setreg(UC_ARM64_REG_X0, language)
        elif name == "preferences-for-context":
            assert reg(UC_ARM64_REG_X2) == 0x380000
            setreg(UC_ARM64_REG_X0, preferences)
        elif name == "offline-status":
            assert reg(UC_ARM64_REG_X0) == preferences
            setreg(UC_ARM64_REG_X0, status_object if status != "nil" else 0)
        elif name == "keys-passing-test":
            assert reg(UC_ARM64_REG_X0) == (status_object if status != "nil" else 0)
            setreg(UC_ARM64_REG_X0, array if status != "nil" else 0)
        elif name.startswith("release-"):
            register = {
                "release-x0": UC_ARM64_REG_X0, "release-x8": UC_ARM64_REG_X8,
                "release-x19": UC_ARM64_REG_X19, "release-x21": UC_ARM64_REG_X21,
                "release-x22": UC_ARM64_REG_X22,
            }[name]
            releases.append((name, reg(register)))
            # objc_release_xN puts N in x0, leaves the callee-saved register.
            setreg(UC_ARM64_REG_X0, reg(register))
        elif name == "dispatch-async":
            block = reg(UC_ARM64_REG_X1)
            assert reg(UC_ARM64_REG_X0) == queue
            assert get64(block) == 0x350000
            assert get64(block+8) == 0xC0000000
            assert get64(block+16) == 0x1991A7040+slide
            assert get64(block+24) == 0x1E0C51AF0+slide
            assert get64(block+32) == self_object
            notifications.append(bytes(uc.mem_read(block, 40)).hex())
        elif name == "offline-language":
            assert reg(UC_ARM64_REG_X0) == language
            assert reg(UC_ARM64_REG_X1) == get64(self_object+0x20)
            setreg(UC_ARM64_REG_X0, 0x390000 if
                   supports_language and get64(self_object+0x20) else 0)
        elif name != "claim-autoreleased-return":
            raise AssertionError(name)
        setreg(UC_ARM64_REG_PC, reg(UC_ARM64_REG_LR))

    u.hook_add(UC_HOOK_CODE, visit)
    u.emu_start(FUNCTION+slide, sentinel+4, count=2000)
    assert finished
    assert reg(UC_ARM64_REG_SP) == initial_sp
    assert all(reg(r) == value for r, value in preserved.items())
    return dict(
        result=reg(UC_ARM64_REG_X0), cache=get64(self_object+0x20),
        calls=calls, releases=releases, notifications=notifications,
        notification_count=len(notifications), stack_restored=True,
        callee_saved_registers_preserved=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--original", required=True, type=Path)
    parser.add_argument("--board", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    assert not args.out.exists()
    blob = args.original.read_bytes()
    assert len(blob) == END-FUNCTION
    assert hashlib.sha256(blob).hexdigest() == FUNCTION_SHA
    assert blob[SITE-FUNCTION:SITE-FUNCTION+16] == BEFORE
    board = tomllib.loads(args.board.read_text())
    assert FIXUP in board["payload"]["text_fixups"]
    rows = []
    for slide in [0, 0x90000, 0x16C0000]:
        for status, supports in [("nil", False), ("empty", False), ("available", True),
                                 ("unsupported_language", False)]:
            for cached in [False, True]:
                before = execute(blob, False, status, cached, supports, slide)
                after = execute(blob, True, status, cached, supports, slide)
                unchanged = {k: v for k, v in before.items()
                             if k not in ("calls", "notifications", "notification_count")}
                assert unchanged == {k: v for k, v in after.items()
                                     if k not in ("calls", "notifications", "notification_count")}
                expected = 0 if status == "nil" and not cached else before["notification_count"]
                assert after["notification_count"] == expected
                if status == "nil" and not cached:
                    assert before["notification_count"] == 1
                    assert after["calls"] == [n for n in before["calls"] if n != "dispatch-async"]
                else:
                    assert before == after
                rows.append(dict(status=status, cached=cached, slide=hex(slide),
                                 before=before, after=after))
    # A dock refresh queries availability again for every delivered callback.
    # Execute the real function in each iteration to verify that nil cannot
    # replenish that callback queue after this change.
    queue_rows = []
    for patched in [False, True]:
        pending, iterations = 1, 0
        while pending and iterations < 32:
            pending -= 1
            r = execute(blob, patched, "nil", False, False, 0x90000)
            pending += r["notification_count"]
            iterations += 1
        queue_rows.append(dict(patched=patched, iterations=iterations,
                               pending=pending, capped=iterations == 32))
    assert queue_rows[0]["pending"] == 1 and queue_rows[1]["pending"] == 0
    report = dict(
        passed=True, function_sha256=FUNCTION_SHA, fixup=FIXUP, cases=len(rows),
        emulator="Unicorn "+unicorn.__version__, rows=rows, nil_callback_queue=queue_rows,
        original_function_instructions_executed=True,
        framework_calls_and_ownership_modelled=True, PAC_authentication_modelled=True,
        actual_objc_runtime_executed=False, target_performance_verified=False,
        no_status_or_return_value_fabricated=True, phone_operations=False)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(report, indent=2)+"\n")
    print(json.dumps({k: report[k] for k in
                     ["passed", "cases", "emulator", "nil_callback_queue",
                      "target_performance_verified"]}, indent=2))


if __name__ == "__main__":
    main()
