/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "NezhaConnectorAntiburn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Synthetic completed ADC cohorts exercise the software vote only. They do
 * not model ADC calibration, board-source binding or physical GPIO effects. */
static const char *case_name;
static unsigned passed;
#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s line %u: %s\n", case_name, (unsigned)__LINE__, #x); \
    exit(1); \
} } while (0)
#define RUN(name, expression) do { case_name = (name); expression; ++passed; } while (0)

static NpConnectorThermal pair(uint64_t generation, uint64_t end,
    int32_t centi0, int32_t centi1)
{
    NpConnectorThermal p;
    memset(&p, 0, sizeof(p));
    p.enabled = 1; p.attempted = p.valid_mask = 3;
    p.generation = generation; p.begin_ms = end - 100; p.end_ms = end;
    p.sampled_ms[0] = end - 40; p.sampled_ms[1] = end - 10;
    for (unsigned i = 0; i < 2; ++i) {
        p.reading[i].raw = (uint16_t)(0x8000u + i);
        p.reading[i].centi_c = i ? centi1 : centi0;
        p.reading[i].c1024 = p.reading[i].centi_c * 1024 / 100;
        p.reading[i].converted = p.reading[i].quiescent = 1;
    }
    return p;
}

static NpConnectorAntiburnSignals signals(int usb, int cid, int otg, int board)
{
    NpConnectorAntiburnSignals s;
    s.usb_online = (NpConnectorAntiburnSignal){ usb, 1 };
    s.cid = (NpConnectorAntiburnSignal){ cid, 1 };
    s.otg_plugin = (NpConnectorAntiburnSignal){ otg, 1 };
    s.board_temperature_c = (NpConnectorAntiburnSignal){ board, 1 };
    return s;
}

static void step(NpConnectorAntiburn *s, NpConnectorThermal *p,
    const NpConnectorAntiburnSignals *input, uint64_t now)
{
    CHECK(np_connector_antiburn_step(s, p, input, now) == 0);
}

static void first_pair_initializes_zero_rate(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 1, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 2499, -2549);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.temperature_valid_mask == 3);
    CHECK(s.vote.temperature_c[0] == 24 && s.vote.temperature_c[1] == -25);
    CHECK(s.vote.effective_temperature_c == 25 && s.vote.selected_index == 0);
    CHECK(s.vote.rate_initialized_mask == 3 && s.vote.rate_valid_mask == 0);
    CHECK(s.vote.selected_rate_initialized && !s.vote.selected_rate_valid);
    CHECK(s.vote.rate_c_per_s[0] == 0 && s.vote.rate_c_per_s[1] == 0);
    CHECK(s.vote.charge_allowed && s.vote.decision_complete && !s.vote.latch);
}

static void rates_use_elapsed_cohort_time(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 1, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 3000, 3400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 3000, 3600, 3900); step(&s, &p, &input, 3000);
    CHECK(s.vote.rate_interval_ms == 2000);
    CHECK(s.vote.rate_valid_mask == 3 && s.vote.rate_initialized_mask == 0);
    CHECK(s.vote.rate_c_per_s[0] == 3 && s.vote.rate_c_per_s[1] == 2);
    CHECK(s.vote.selected_index == 1 && s.vote.selected_rate_c_per_s == 2);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
    p = pair(3, 5000, 3100, 3400); step(&s, &p, &input, 5000);
    CHECK(s.vote.rate_c_per_s[0] == -2 && s.vote.rate_c_per_s[1] == -2);
}

static void equal_temperature_selects_index_zero(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 3000, 3400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 3500, 3500); step(&s, &p, &input, 2000);
    CHECK(s.vote.rate_c_per_s[0] == 5 && s.vote.rate_c_per_s[1] == 1);
    CHECK(s.vote.selected_index == 0 && s.vote.selected_rate_c_per_s == 5);
    CHECK(s.vote.latch && !s.vote.charge_allowed);
    CHECK(s.vote.reason & NP_AB_TRIGGER_RATE);
}

static void hotter_index_rate_is_not_maximum_rate(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 3000, 3800);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 3500, 3900); step(&s, &p, &input, 2000);
    CHECK(s.vote.selected_index == 1 && s.vote.selected_rate_c_per_s == 1);
    CHECK(s.vote.rate_c_per_s[0] == 5);
    CHECK(!s.vote.latch && !s.vote.cooldown_wait && s.vote.charge_allowed);
}

static void temperature_trigger_uses_integer_65(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6499, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.effective_temperature_c == 64 && !s.vote.latch);
    CHECK(s.vote.charge_allowed);
    np_connector_antiburn_init(&s); p = pair(1, 1000, 6500, 6400);
    step(&s, &p, &input, 1000);
    CHECK(s.vote.effective_temperature_c == 65 && s.vote.latch);
    CHECK(s.vote.reason & NP_AB_TRIGGER_TEMPERATURE);
    CHECK(!s.vote.charge_allowed);
}

static void combined_board_thresholds(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 50);
    NpConnectorThermal p = pair(1, 1000, 6000, 5900);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.latch && (s.vote.reason & NP_AB_TRIGGER_BOARD));
    np_connector_antiburn_init(&s); input.board_temperature_c.value = 51;
    step(&s, &p, &input, 1000);
    CHECK(!s.vote.latch && !s.vote.cooldown_wait && s.vote.charge_allowed);
    np_connector_antiburn_init(&s); input.board_temperature_c.value = 50;
    p = pair(1, 1000, 5999, 5800); step(&s, &p, &input, 1000);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
}

static void unrelated_missing_board_does_not_block_low_temperature(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 1, 0, 0);
    NpConnectorThermal p = pair(1, 1000, 4000, 3900);
    input.board_temperature_c.valid = 0;
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.charge_allowed && s.vote.decision_complete);
    CHECK(!s.vote.latch && !s.vote.cooldown_wait);
}

static void rise_trigger_requires_35_and_four(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 3000, 2900);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 3499, 3300); step(&s, &p, &input, 2000);
    CHECK(s.vote.selected_rate_c_per_s == 4 && s.vote.effective_temperature_c == 34);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
    np_connector_antiburn_init(&s); p = pair(1, 1000, 3100, 3000);
    step(&s, &p, &input, 1000);
    p = pair(2, 2000, 3500, 3400); step(&s, &p, &input, 2000);
    CHECK(s.vote.selected_rate_c_per_s == 4 && s.vote.latch);
}

static void recovery_temperature_is_strictly_below_55(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 5500, 5400); step(&s, &p, &input, 2000);
    CHECK(s.vote.latch && !s.vote.charge_allowed);
    p = pair(3, 3000, 5499, 5400); step(&s, &p, &input, 3000);
    CHECK(!s.vote.latch && !s.vote.cooldown_wait && s.vote.charge_allowed);
    CHECK(input.usb_online.value == 1); /* USB does not veto recovery. */
}

static void recovery_rate_is_strictly_below_four(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 1, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 5000, 4900); step(&s, &p, &input, 2000);
    CHECK(s.vote.latch); input.cid.value = 0;
    p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
    CHECK(s.vote.selected_rate_c_per_s == 4 && s.vote.latch);
    p = pair(4, 4000, 5300, 5200); step(&s, &p, &input, 4000);
    CHECK(s.vote.selected_rate_c_per_s < 4 && !s.vote.latch && s.vote.charge_allowed);
}

static void trigger_source_is_nonzero_usb_or_valid_cid(void)
{
    NpConnectorAntiburn s;
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    NpConnectorAntiburnSignals input = signals(2, 0, 0, 51);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.latch); /* Any known nonzero USB value, not only1. */
    np_connector_antiburn_init(&s); input = signals(0, 7, 0, 51);
    step(&s, &p, &input, 1000); CHECK(s.vote.latch);
    np_connector_antiburn_init(&s); input = signals(0, 0, 1, 51);
    step(&s, &p, &input, 1000); CHECK(!s.vote.latch); /* OTG alone is not the gate. */
}

static void unknown_source_keeps_a_proved_trigger_pending(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(0, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    input.cid.valid = 0;
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(!s.vote.latch && s.vote.cooldown_wait && !s.vote.charge_allowed);
    CHECK(s.vote.reason & NP_AB_SOURCE_UNAVAILABLE);
    p = pair(2, 2000, 5900, 5800); input.cid.valid = 1;
    step(&s, &p, &input, 2000);
    CHECK(s.vote.cooldown_wait && !s.vote.charge_allowed);
    p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
    CHECK(!s.vote.cooldown_wait && !s.vote.latch && s.vote.charge_allowed);
}

static void unknown_zero_cid_and_otg_cannot_recover(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 5400, 5300); input.cid.valid = 0;
    step(&s, &p, &input, 2000);
    CHECK(s.vote.latch && !s.vote.charge_allowed);
    CHECK(s.vote.reason & NP_AB_CID_UNAVAILABLE);
    input.cid.valid = 1; input.otg_plugin.valid = 0;
    step(&s, &p, &input, 2100);
    CHECK(s.vote.latch && !s.vote.charge_allowed);
    CHECK(s.vote.reason & NP_AB_OTG_UNAVAILABLE);
    input.otg_plugin.valid = 1; step(&s, &p, &input, 2200);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
}

static void uncertain_board_trigger_requires_real_cooldown(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 0);
    NpConnectorThermal p = pair(1, 1000, 6200, 6100);
    input.board_temperature_c.valid = 0;
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(!s.vote.latch && s.vote.cooldown_wait && !s.vote.charge_allowed);
    CHECK(s.vote.reason & NP_AB_BOARD_UNAVAILABLE);
    p = pair(2, 2000, 5900, 5800); step(&s, &p, &input, 2000);
    CHECK(s.vote.cooldown_wait && !s.vote.charge_allowed);
    p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
    CHECK(!s.vote.cooldown_wait && !s.vote.latch && s.vote.charge_allowed);
}

static void invalidate_preserves_latch_and_cooldown(void)
{
    for (unsigned uncertain = 0; uncertain < 2; ++uncertain) {
        NpConnectorAntiburn s;
        NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
        NpConnectorThermal p = pair(1, 1000, uncertain ? 6200 : 6500, 6100);
        if (uncertain) input.board_temperature_c.valid = 0;
        np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
        CHECK(uncertain ? s.vote.cooldown_wait : s.vote.latch);
        np_connector_antiburn_invalidate(&s, -70);
        CHECK(s.vote.last_error == -70);
        CHECK(uncertain ? s.vote.cooldown_wait : s.vote.latch);
        CHECK(s.vote.temperature_valid_mask == 0 && s.vote.rate_valid_mask == 0);
        CHECK(!s.vote.charge_allowed && !s.history_valid);
        CHECK(s.vote.reason & NP_AB_WITHDRAWN);
        p = pair(2, 2000, 5400, 5300); step(&s, &p, &input, 2000);
        CHECK(uncertain ? s.vote.cooldown_wait : s.vote.latch);
        CHECK(s.vote.rate_valid_mask == 0 && s.vote.rate_initialized_mask == 0);
        CHECK(!s.vote.charge_allowed);
        p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
        CHECK(s.vote.rate_valid_mask == 3 && !s.vote.latch && !s.vote.cooldown_wait);
        CHECK(s.vote.charge_allowed);
    }
}

static void history_gap_alone_does_not_create_cooldown(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(0, 1, 0, 0);
    NpConnectorThermal p = pair(1, 1000, 4000, 3900);
    input.board_temperature_c.valid = 0;
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.charge_allowed && !s.vote.latch && !s.vote.cooldown_wait);
    np_connector_antiburn_invalidate(&s, -70);
    p = pair(2, 2000, 4000, 3900); step(&s, &p, &input, 2000);
    CHECK(!s.vote.charge_allowed && !s.vote.decision_complete);
    CHECK(!s.vote.latch && !s.vote.cooldown_wait);
    CHECK(s.vote.rate_valid_mask == 0 && s.vote.rate_initialized_mask == 0);
    p = pair(3, 3000, 4000, 3900); step(&s, &p, &input, 3000);
    CHECK(s.vote.rate_valid_mask == 3 && s.vote.selected_rate_c_per_s == 0);
    CHECK(s.vote.charge_allowed && !s.vote.latch && !s.vote.cooldown_wait);
    CHECK(input.cid.value == 1); /* This was not a latched recovery. */
}

static void duplicate_cohort_reevaluates_signals_without_new_rate(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 1, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 3000, 3400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 3500, 3500); step(&s, &p, &input, 2000);
    CHECK(s.vote.latch && s.vote.selected_rate_c_per_s == 5);
    step(&s, &p, &input, 2400);
    CHECK(s.vote.rate_interval_ms == 1000 && s.vote.selected_rate_c_per_s == 5);
    CHECK(s.vote.rate_valid_mask == 3 && s.vote.latch);
    p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
    p = pair(4, 4000, 5300, 5200); step(&s, &p, &input, 4000);
    CHECK(s.vote.latch && s.vote.selected_rate_c_per_s == -1);
    input.cid.value = 0; step(&s, &p, &input, 4200);
    CHECK(s.vote.rate_interval_ms == 1000 && s.vote.selected_rate_c_per_s == -1);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
}

static void bad_pair_breaks_history_without_losing_latch(unsigned kind)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    p = pair(2, 2000, 5400, 5300);
    switch (kind) {
    case 0: p.enabled = 0; break;
    case 1: p.valid_mask = 1; break;
    case 2: p.attempted = 1; break;
    case 3: p.retained = 1; break;
    case 4: p.error = 13; break;
    case 5: p.reading[1].error = 13; break;
    case 6: p.reading[1].quiescent = 0; break;
    case 7: p.reading[1].converted = 0; break;
    default: CHECK(0);
    }
    step(&s, &p, &input, 2000);
    CHECK(s.vote.temperature_valid_mask == 0 && s.vote.rate_valid_mask == 0);
    CHECK(s.vote.error != 0 && s.vote.latch && !s.vote.charge_allowed);
    CHECK(s.vote.cohort.generation == 2 && s.vote.cohort.reading[1].raw == p.reading[1].raw);
    CHECK(s.vote.cohort.error == p.error && s.vote.cohort.reading[1].error == p.reading[1].error);
    p = pair(3, 3000, 5400, 5300); step(&s, &p, &input, 3000);
    CHECK(s.vote.rate_valid_mask == 0 && s.vote.rate_initialized_mask == 0);
    CHECK(s.vote.latch && !s.vote.charge_allowed);
    p = pair(4, 4000, 5400, 5300); step(&s, &p, &input, 4000);
    CHECK(s.vote.rate_valid_mask == 3 && s.vote.selected_rate_c_per_s == 0);
    CHECK(!s.vote.latch && s.vote.charge_allowed);
}

static void time_and_generation_rollback_vetoes(unsigned kind)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(4, 4000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 4500);
    if (kind == 0) p = pair(3, 5000, 5400, 5300);
    else if (kind == 1) p = pair(5, 3500, 5400, 5300);
    else p = pair(5, 4200, 5400, 5300);
    step(&s, &p, &input, kind == 2 ? 4200 : 5000);
    CHECK(s.vote.temperature_valid_mask == 0 && s.vote.latch && !s.vote.charge_allowed);
    CHECK(s.vote.error == (kind == 0 ? NP_AB_BAD_GENERATION : NP_AB_BAD_TIME));
    CHECK(s.vote.reason & (kind == 0 ? NP_AB_GENERATION_ORDER : NP_AB_TIME_ORDER));
    p = pair(6, 6000, 5400, 5300); step(&s, &p, &input, 6000);
    CHECK(s.vote.rate_valid_mask == 0 && s.vote.latch && !s.vote.charge_allowed);
    p = pair(7, 7000, 5400, 5300); step(&s, &p, &input, 7000);
    CHECK(s.vote.rate_valid_mask == 3 && !s.vote.latch && s.vote.charge_allowed);
}

static void sequential_sample_time_is_required(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    p.sampled_ms[0] = 980; p.sampled_ms[1] = 960;
    np_connector_antiburn_init(&s); step(&s, &p, &input, 1000);
    CHECK(s.vote.temperature_valid_mask == 0 && s.vote.error == NP_AB_BAD_TIME);
    CHECK(!s.vote.latch && !s.vote.charge_allowed);
}

static void freshness_uses_three_second_boundary(void)
{
    NpConnectorAntiburn s;
    NpConnectorAntiburnSignals input = signals(1, 0, 0, 51);
    NpConnectorThermal p = pair(1, 1000, 6500, 6400);
    np_connector_antiburn_init(&s); step(&s, &p, &input, 4000);
    CHECK(s.vote.temperature_valid_mask == 3 && s.vote.latch);
    step(&s, &p, &input, 4001);
    CHECK(s.vote.temperature_valid_mask == 0 && s.vote.error == NP_AB_STALE_TEMPERATURE);
    CHECK(s.vote.reason & NP_AB_TEMP_STALE);
    CHECK(s.vote.latch && !s.vote.charge_allowed && !s.history_valid);
}

int main(void)
{
    static const char *bad_names[] = {
        "disabled pair", "partial valid mask", "partial attempted mask", "retained ADC owner",
        "cohort IO failure", "channel IO failure", "nonquiet channel", "unconverted channel"
    };
    RUN("first valid pair rate0 initialization and minimum25", first_pair_initializes_zero_rate());
    RUN("real cohort elapsed time and signed rate truncation", rates_use_elapsed_cohort_time());
    RUN("equal temperatures select index0 rate", equal_temperature_selects_index_zero());
    RUN("hotter channel selects its rate rather than maximum rate", hotter_index_rate_is_not_maximum_rate());
    RUN("integer65 temperature trigger", temperature_trigger_uses_integer_65());
    RUN("connector60 and board50 thresholds", combined_board_thresholds());
    RUN("irrelevant missing board source at low temperature", unrelated_missing_board_does_not_block_low_temperature());
    RUN("integer35 and rate4 trigger boundaries", rise_trigger_requires_35_and_four());
    RUN("strictly below55 recovery with USB still online", recovery_temperature_is_strictly_below_55());
    RUN("strictly below4 recovery rate", recovery_rate_is_strictly_below_four());
    RUN("nonzero USB or valid CID source and OTG-only exclusion", trigger_source_is_nonzero_usb_or_valid_cid());
    RUN("proved trigger with unknown source preserves cooldown", unknown_source_keeps_a_proved_trigger_pending());
    RUN("unknown zero CID and OTG cannot prove recovery", unknown_zero_cid_and_otg_cannot_recover());
    RUN("uncertain board trigger waits for genuine cooldown", uncertain_board_trigger_requires_real_cooldown());
    RUN("invalidation preserves latch and uncertain-trigger cooldown", invalidate_preserves_latch_and_cooldown());
    RUN("rate history rebuilding alone cannot create persistent cooldown", history_gap_alone_does_not_create_cooldown());
    RUN("same cohort signal reevaluation never recomputes its rates", duplicate_cohort_reevaluates_signals_without_new_rate());
    for (unsigned i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i)
        RUN(bad_names[i], bad_pair_breaks_history_without_losing_latch(i));
    RUN("generation rollback preserves latch and breaks rate history", time_and_generation_rollback_vetoes(0));
    RUN("cohort end rollback preserves latch and breaks rate history", time_and_generation_rollback_vetoes(1));
    RUN("caller time rollback preserves latch and breaks rate history", time_and_generation_rollback_vetoes(2));
    RUN("sequential connector timestamp validation", sequential_sample_time_is_required());
    RUN("three-second freshness boundary", freshness_uses_three_second_boundary());
    printf("PASS %u connector antiburn software cases\n", passed);
    return 0;
}
