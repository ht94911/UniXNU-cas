/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef NEZHA_BATTERY_PUBLISH_POLICY_H
#define NEZHA_BATTERY_PUBLISH_POLICY_H
#include <stdbool.h>
#include <stdint.h>
#include "NezhaPower.h"
#ifdef __cplusplus
extern "C" {
#endif

#define NP_PUBLISH_HEARTBEAT_MS   10000u
#define NP_PUBLISH_TEMP_DELTA_CC  20      /* 0.20 C */
#define NP_PUBLISH_VOLT_DELTA_MV  25      /* 25 mV */
#define NP_PUBLISH_CURR_DELTA_MA  150     /* 150 mA */
#define NP_PUBLISH_USB_DELTA_UW   500000  /* 0.5 W */

static inline int64_t np_pub_abs64(int64_t v) { return v < 0 ? -v : v; }

/* Decide whether IOPMPowerSource::updateStatus() should broadcast to powerd now.
 * Immediate on first publish, any state/SOC/charging/external/fault/capacity change,
 * meaningful voltage/current/temperature/USB power delta, or 10 s heartbeat. */
static inline bool np_battery_should_publish(bool has_last, const NpSnapshot *last, const NpSnapshot *cur) {
    if (!cur) return false;
    if (!has_last || !last) return true;
    if (cur->at_ms < last->at_ms || (cur->at_ms - last->at_ms) >= NP_PUBLISH_HEARTBEAT_MS) return true;
    if (cur->valid != last->valid || cur->faults != last->faults ||
        cur->external != last->external || cur->charging != last->charging ||
        cur->fully_charged != last->fully_charged || cur->usb_power_valid != last->usb_power_valid) {
        return true;
    }
    const NpGauge *a = &last->gauge, *b = &cur->gauge;
    if (a->present != b->present || a->soc != b->soc || a->cycles != b->cycles ||
        a->remaining_mah != b->remaining_mah || a->full_mah != b->full_mah || a->design_mah != b->design_mah) {
        return true;
    }
    if ((cur->valid & NP_BIT(NP_TEMPERATURE)) &&
        np_pub_abs64((int64_t)b->temperature_centi_c - (int64_t)a->temperature_centi_c) >= NP_PUBLISH_TEMP_DELTA_CC) {
        return true;
    }
    if ((cur->valid & NP_BIT(NP_VOLTAGE)) &&
        np_pub_abs64((int64_t)b->voltage_mv - (int64_t)a->voltage_mv) >= NP_PUBLISH_VOLT_DELTA_MV) {
        return true;
    }
    if ((cur->valid & NP_BIT(NP_CURRENT)) &&
        np_pub_abs64((int64_t)b->current_ma - (int64_t)a->current_ma) >= NP_PUBLISH_CURR_DELTA_MA) {
        return true;
    }
    if (cur->usb_power_valid &&
        np_pub_abs64(cur->usb_power_uw - last->usb_power_uw) >= NP_PUBLISH_USB_DELTA_UW) {
        return true;
    }
    return false;
}

#ifdef __cplusplus
}
#endif
#endif
