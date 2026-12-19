// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure protocol core for NezhaMiniAcm (AppleCredentialManager stand-in, ported
// from ios-hyper drivers/iokit/MiniAppleCredentialManager.cpp for SM8850/iOS27).
// Host-testable with ASan/UBSan and shared verbatim by the kernel driver.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace nezha_acm {

static constexpr uint32_t kMethodCommand  = 0;
static constexpr uint32_t kMethodLogLevel = 2;

static constexpr uint8_t kCmdContextDelete            = 0x02;
static constexpr uint8_t kCmdContextVerifyPolicy      = 0x03;
static constexpr uint8_t kCmdContextAddCredential     = 0x05;
static constexpr uint8_t kCmdRemoveCredentialsByType  = 0x06;
static constexpr uint8_t kCmdRemoveCredentialsByScope = 0x09;
static constexpr uint8_t kCmdContextGetExternalForm   = 0x13;
static constexpr uint8_t kCmdGetEnvironmentVariable   = 0x19;
static constexpr uint8_t kCmdContextCreate            = 0x24;
static constexpr uint8_t kCmdContextGetData           = 0x29;
static constexpr uint8_t kCmdSEPControl               = 0x33;
static constexpr uint8_t kCmdContextCreateWithFlags   = 0x34;

static constexpr uint8_t kMagic[4] = { 'D', 'R', 'C', 'S' };
static constexpr size_t kHeaderBytes      = 8;
static constexpr size_t kContextBytes     = 16;
static constexpr size_t kContextReplySize = 21;
static constexpr size_t kRatchetStateSize = 0x200;
static constexpr size_t kMaxReplyBytes    = 4 + kRatchetStateSize; // 516 bytes

// Answer to verifying a device owner's policy on a device with no passcode:
// word 0 = 0 (not satisfied), then one requirement: type 1 (passcode),
// state 1 (not met), count 1, 4 bytes of data, 0. coreauthd hands this to its
// passcode mechanism which sees MobileKeyBag sls=3 (no passcode) and returns
// LAErrorPasscodeNotSet (-5).
static constexpr uint32_t kNeedsPasscode[6] = { 0, 1, 1, 1, 4, 0 };

// Optional boot-arg escape hatch (nezha-acm-pass=1): report policy satisfied.
static constexpr uint32_t kPolicySatisfied[6] = { 1, 0, 0, 0, 0, 0 };

enum Status : int {
    kOk          = 0,
    kBadArgument = 1,
    kUnsupported = 2,
    kNoSpace     = 3,
};

typedef void (*RandomFillFn)(uint8_t *dst, size_t len);

static inline bool is_device_owner_policy(const uint8_t *in, size_t size) {
    static const char prefix[] = "DeviceOwnerAuthentication";
    const size_t at = kHeaderBytes + kContextBytes;
    if (size <= at) return false;
    if (memchr(in + at, 0, size - at) == nullptr) return false;
    return strncmp(reinterpret_cast<const char *>(in + at), prefix, sizeof(prefix) - 1) == 0;
}

static inline bool parse_sep_control_length(const uint8_t *in, size_t size, uint32_t *out_len) {
    size_t at = kHeaderBytes + kContextBytes;
    auto read_u32 = [&](uint32_t *dst) -> bool {
        if (size < 4 || at > size - 4) return false;
        memcpy(dst, in + at, 4);
        at += 4;
        return true;
    };
    uint32_t count = 0;
    if (!read_u32(&count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t type = 0, bytes = 0;
        if (!read_u32(&type) || !read_u32(&bytes)) return false;
        (void)type;
        if (bytes > size - at) return false;
        at += bytes;
    }
    uint32_t input_len = 0;
    if (!read_u32(&input_len)) return false;
    if (input_len > size - at) return false;
    *out_len = 0;
    if (input_len == 12) {
        uint32_t code = 0, operation = 0;
        if (!read_u32(&code) || !read_u32(&operation)) return false;
        if (code == 1 && operation == 2) {
            *out_len = static_cast<uint32_t>(kRatchetStateSize);
        }
    }
    return true;
}

static inline Status handle_command(
    const uint8_t *in,
    size_t in_size,
    uint8_t *out,
    size_t out_cap,
    size_t *out_len,
    uint8_t *out_cmd,
    bool pass_mode,
    RandomFillFn random_fill)
{
    if (!out_len) return kBadArgument;
    *out_len = 0;
    if (out_cmd) *out_cmd = 0;
    if (!in || in_size < kHeaderBytes || memcmp(in, kMagic, sizeof(kMagic)) != 0) {
        return kBadArgument;
    }
    const uint8_t cmd = in[4];
    if (out_cmd) *out_cmd = cmd;

    switch (cmd) {
    case kCmdContextCreate:
    case kCmdContextCreateWithFlags: {
        if (!out || out_cap < kContextReplySize) return kNoSpace;
        memset(out, 0, kContextReplySize);
        if (random_fill) random_fill(out, kContextBytes);
        *out_len = kContextReplySize;
        return kOk;
    }
    case kCmdContextDelete:
    case kCmdContextAddCredential:
    case kCmdRemoveCredentialsByType:
    case kCmdRemoveCredentialsByScope:
    case kCmdContextGetExternalForm:
        *out_len = 0;
        return kOk;
    case kCmdGetEnvironmentVariable:
    case kCmdContextGetData: {
        if (!out || out_cap < 4) return kNoSpace;
        memset(out, 0, 4);
        *out_len = 4;
        return kOk;
    }
    case kCmdContextVerifyPolicy: {
        if (!is_device_owner_policy(in, in_size)) return kUnsupported;
        const uint32_t (&reply)[6] = pass_mode ? kPolicySatisfied : kNeedsPasscode;
        if (!out || out_cap < sizeof(reply)) return kNoSpace;
        memcpy(out, reply, sizeof(reply));
        *out_len = sizeof(reply);
        return kOk;
    }
    case kCmdSEPControl: {
        uint32_t len = 0;
        if (!parse_sep_control_length(in, in_size, &len)) return kBadArgument;
        const size_t total = 4u + static_cast<size_t>(len);
        if (total > kMaxReplyBytes || !out || out_cap < total) return kNoSpace;
        memset(out, 0, total);
        memcpy(out, &len, 4);
        *out_len = total;
        return kOk;
    }
    default:
        return kUnsupported;
    }
}

} // namespace nezha_acm
