// SPDX-License-Identifier: BSD-2-Clause-Patent
// NezhaMiniAcm: lightweight AppleCredentialManager IOKit stand-in for iOS 27
// without SEP, ported from ios-hyper drivers/iokit/MiniAppleCredentialManager.cpp.
// Compiled into libNativeLegacyDisplay.late.a with __mod_init_func stripped and
// initialized explicitly from LegacyDisplayProbe.cpp after AppleKeyStore.
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
extern "C" {
#include <sys/random.h>
}
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "NezhaMiniAcmCore.h"

namespace {

static uint64_t gAcmLogged[4];
static volatile uint32_t gAcmOpens;
static volatile uint32_t gAcmCmds;

static bool acm_pass_mode(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned val = 0;
        cached = (PE_parse_boot_argn("nezha-acm-pass", &val, sizeof(val)) && val == 1) ? 1 : 0;
    }
    return cached == 1;
}

static void acm_fill_random(uint8_t *dst, size_t len) {
    read_random(dst, static_cast<u_int>(len));
}

static IOReturn acm_write_answer(IOExternalMethodArguments *args, const void *bytes, size_t length) {
    if (args->structureOutputDescriptor != nullptr) {
        IOMemoryDescriptor *out = args->structureOutputDescriptor;
        IOReturn ret = kIOReturnSuccess;
        if (out->getLength() < length) {
            return kIOReturnNoSpace;
        }
        if (length != 0) {
            ret = out->prepare();
            if (ret == kIOReturnSuccess) {
                out->writeBytes(0, bytes, length);
                out->complete();
            }
        }
        if (ret == kIOReturnSuccess) {
            args->structureOutputDescriptorSize = static_cast<uint32_t>(length);
        }
        return ret;
    }
    if (length != 0 && (args->structureOutput == nullptr || args->structureOutputSize < length)) {
        return kIOReturnNoSpace;
    }
    if (length != 0) {
        memcpy(args->structureOutput, bytes, length);
    }
    args->structureOutputSize = static_cast<uint32_t>(length);
    return kIOReturnSuccess;
}

} // namespace

class AppleCredentialManagerUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleCredentialManagerUserClient)

    static IOReturn handleCommand(IOExternalMethodArguments *args) {
        const uint8_t *in = static_cast<const uint8_t *>(args->structureInput);
        const size_t in_size = args->structureInputSize;
        uint8_t reply[nezha_acm::kMaxReplyBytes];
        size_t reply_len = 0;
        uint8_t cmd = 0;

        nezha_acm::Status st = nezha_acm::handle_command(
            in, in_size, reply, sizeof(reply), &reply_len, &cmd,
            acm_pass_mode(), acm_fill_random);

        if (st != nezha_acm::kBadArgument) {
            gAcmCmds = gAcmCmds + 1;
            const uint64_t bit = 1ULL << (cmd & 63u);
            if ((gAcmLogged[cmd >> 6] & bit) == 0) {
                gAcmLogged[cmd >> 6] |= bit;
                IOLog("NEZHA MINI ACM: cmd=0x%02x status=%d reply=%u opens=%u total=%u\n",
                      static_cast<unsigned>(cmd), static_cast<int>(st),
                      static_cast<unsigned>(reply_len),
                      static_cast<unsigned>(gAcmOpens),
                      static_cast<unsigned>(gAcmCmds));
            }
        }

        IOReturn ret = kIOReturnSuccess;
        switch (st) {
        case nezha_acm::kOk:
            ret = acm_write_answer(args, reply_len ? reply : nullptr, reply_len);
            break;
        case nezha_acm::kBadArgument:
            ret = kIOReturnBadArgument;
            break;
        case nezha_acm::kUnsupported:
            ret = kIOReturnUnsupported;
            break;
        case nezha_acm::kNoSpace:
            ret = kIOReturnNoSpace;
            break;
        }
        memset(reply, 0, sizeof(reply));
        return ret;
    }

public:
    IOReturn clientClose(void) override {
        if (!isInactive()) {
            terminate();
        }
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!args) return kIOReturnBadArgument;
        switch (selector) {
        case nezha_acm::kMethodLogLevel:
            if (args->scalarOutput == nullptr || args->scalarOutputCount < 1) {
                return kIOReturnBadArgument;
            }
            args->scalarOutput[0] = 0;
            args->scalarOutputCount = 1;
            return kIOReturnSuccess;
        case nezha_acm::kMethodCommand:
            return handleCommand(args);
        default:
            return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient)

class AppleCredentialManager final : public IOService {
    OSDeclareDefaultStructors(AppleCredentialManager)

    IOReturn openClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        if (out) *out = nullptr;
        if (!out) return kIOReturnBadArgument;
        AppleCredentialManagerUserClient *client = new AppleCredentialManagerUserClient;
        if (!client) return kIOReturnNoMemory;
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release();
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            return kIOReturnError;
        }
        gAcmOpens = gAcmOpens + 1;
        *out = client;
        return kIOReturnSuccess;
    }

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) {
            return false;
        }
        setProperty(kIOUserClientClassKey, "AppleCredentialManagerUserClient");
        setName("AppleCredentialManager");
        registerService();
        IOLog("NEZHA MINI ACM: registered AppleCredentialManager (pass=%u)\n",
              acm_pass_mode() ? 1u : 0u);
        return true;
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return openClient(t, s, type, p, out);
    }

    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return openClient(t, s, type, nullptr, out);
    }
};

OSDefineMetaClassAndStructors(AppleCredentialManager, IOService)

extern "C" IOService *nezha_mini_acm_allocate(void) {
    return new AppleCredentialManager;
}
