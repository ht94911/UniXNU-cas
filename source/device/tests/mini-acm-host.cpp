// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "NezhaMiniAcmCore.h"

static void fake_random(uint8_t *dst, size_t len) {
    for (size_t i = 0; i < len; ++i) dst[i] = static_cast<uint8_t>(0xA0u + i);
}

static std::vector<uint8_t> make_hdr(uint8_t cmd) {
    return { 'D', 'R', 'C', 'S', cmd, 0, 0, 1 };
}

static void push_u32(std::vector<uint8_t> &v, uint32_t x) {
    uint8_t b[4];
    memcpy(b, &x, 4);
    v.insert(v.end(), b, b + 4);
}

int main() {
    using namespace nezha_acm;
    uint8_t out[kMaxReplyBytes];
    size_t out_len = 0;
    uint8_t cmd = 0;

    // 1. Bad magic / short input
    {
        uint8_t bad[8] = { 'B', 'A', 'D', '!', kCmdContextCreate, 0, 0, 0 };
        assert(handle_command(bad, sizeof(bad), out, sizeof(out), &out_len, &cmd, false, fake_random) == kBadArgument);
        assert(handle_command(bad, 7, out, sizeof(out), &out_len, &cmd, false, fake_random) == kBadArgument);
        assert(handle_command(nullptr, 8, out, sizeof(out), &out_len, &cmd, false, fake_random) == kBadArgument);
    }

    // 2. ContextCreate and ContextCreateWithFlags -> 21 bytes (16 random + 5 zeros)
    for (uint8_t c : { kCmdContextCreate, kCmdContextCreateWithFlags }) {
        auto req = make_hdr(c);
        memset(out, 0x55, sizeof(out));
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(cmd == c);
        assert(out_len == 21);
        for (size_t i = 0; i < 16; ++i) assert(out[i] == static_cast<uint8_t>(0xA0u + i));
        for (size_t i = 16; i < 21; ++i) assert(out[i] == 0);
        // Short output buffer -> kNoSpace
        assert(handle_command(req.data(), req.size(), out, 20, &out_len, &cmd, false, fake_random) == kNoSpace);
    }

    // 3. Empty-success commands
    for (uint8_t c : { kCmdContextDelete, kCmdContextAddCredential, kCmdRemoveCredentialsByType,
                       kCmdRemoveCredentialsByScope, kCmdContextGetExternalForm }) {
        auto req = make_hdr(c);
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(out_len == 0);
    }

    // 4. 4-byte zero commands
    for (uint8_t c : { kCmdGetEnvironmentVariable, kCmdContextGetData }) {
        auto req = make_hdr(c);
        memset(out, 0xFF, sizeof(out));
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(out_len == 4);
        uint32_t v = 1;
        memcpy(&v, out, 4);
        assert(v == 0);
    }

    // 5. VerifyPolicy: DeviceOwnerAuthentication (default pass_mode=false -> kNeedsPasscode)
    {
        auto req = make_hdr(kCmdContextVerifyPolicy);
        req.resize(kHeaderBytes + kContextBytes, 0x11);
        const char pol[] = "DeviceOwnerAuthenticationWithBiometrics";
        req.insert(req.end(), pol, pol + sizeof(pol)); // includes NUL
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(out_len == sizeof(kNeedsPasscode));
        assert(memcmp(out, kNeedsPasscode, sizeof(kNeedsPasscode)) == 0);

        // pass_mode=true -> kPolicySatisfied
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, true, fake_random) == kOk);
        assert(out_len == sizeof(kPolicySatisfied));
        assert(memcmp(out, kPolicySatisfied, sizeof(kPolicySatisfied)) == 0);

        // Missing NUL terminator -> kUnsupported
        req.pop_back();
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kUnsupported);

        // Non-DeviceOwner policy -> kUnsupported
        auto req2 = make_hdr(kCmdContextVerifyPolicy);
        req2.resize(kHeaderBytes + kContextBytes, 0x22);
        const char pol2[] = "OtherPolicy";
        req2.insert(req2.end(), pol2, pol2 + sizeof(pol2));
        assert(handle_command(req2.data(), req2.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kUnsupported);
    }

    // 6. SEPControl: ratchet {1, 2, 0} -> 4 + 0x200 bytes; other -> 4 bytes; malformed -> kBadArgument
    {
        auto req = make_hdr(kCmdSEPControl);
        req.resize(kHeaderBytes + kContextBytes, 0x33);
        push_u32(req, 1);  // 1 param
        push_u32(req, 7);  // param type
        push_u32(req, 3);  // param len
        req.insert(req.end(), { 1, 2, 3 });
        push_u32(req, 12); // input len
        push_u32(req, 1);  // code = 1
        push_u32(req, 2);  // operation = 2
        push_u32(req, 0);  // arg = 0
        memset(out, 0xCC, sizeof(out));
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(out_len == 4 + kRatchetStateSize);
        uint32_t hdr_len = 0;
        memcpy(&hdr_len, out, 4);
        assert(hdr_len == kRatchetStateSize);
        for (size_t i = 4; i < out_len; ++i) assert(out[i] == 0);

        // Different op -> length 0
        auto req2 = make_hdr(kCmdSEPControl);
        req2.resize(kHeaderBytes + kContextBytes, 0x33);
        push_u32(req2, 0);  // 0 params
        push_u32(req2, 12); // input len
        push_u32(req2, 1);
        push_u32(req2, 9);
        push_u32(req2, 0);
        assert(handle_command(req2.data(), req2.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kOk);
        assert(out_len == 4);
        memcpy(&hdr_len, out, 4);
        assert(hdr_len == 0);

        // Overflow param length -> kBadArgument
        auto req3 = make_hdr(kCmdSEPControl);
        req3.resize(kHeaderBytes + kContextBytes, 0x33);
        push_u32(req3, 1);
        push_u32(req3, 1);
        push_u32(req3, 0xFFFFFFFFu);
        assert(handle_command(req3.data(), req3.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kBadArgument);
    }

    // 7. Unknown command -> kUnsupported
    {
        auto req = make_hdr(0x7F);
        assert(handle_command(req.data(), req.size(), out, sizeof(out), &out_len, &cmd, false, fake_random) == kUnsupported);
        assert(cmd == 0x7F);
    }

    printf("mini-acm-host: ALL 7 TEST GROUPS PASS\n");
    return 0;
}
