// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the existing independent wire fixture builders without running their
// standalone test suite again. Production parsing/encoding is linked separately.
#define main als_unused_standalone_fixture_main
#include "als-ssc-client.c"
#undef main
#include "als-integration-fixtures.h"
size_t als_integration_ack(uint8_t *p, uint16_t transaction) {
    return ack(p, transaction, 77, false);
}
size_t als_integration_lookup(uint8_t *p, bool present) { return lookup(p, present); }
size_t als_integration_light(uint8_t *p, uint64_t ticks, uint32_t value, uint8_t accuracy) {
    return light(p, ticks, value, accuracy);
}
size_t als_integration_no_error(uint8_t *p) {
    const uint8_t payload[] = {0x08, 0x00};
    return report(p, sensor, 77, 130, 90, payload, sizeof payload);
}
