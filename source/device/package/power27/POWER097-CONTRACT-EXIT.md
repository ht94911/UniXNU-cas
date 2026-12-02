# Power097: old PPS contract exit after a rapid ordinary-source reconnect

Based on `30e08ac10fab5d2ba9c7ad17a078ae6c63f0234e` (096, 16MiB log).
The factory charging current, authentication, PPS arithmetic and thermal
controller remain the qualified 095 implementation.

096 hardware stopped CP/ADC and reduced FCC, then waited in
`NP_BUCK_PD_REQUEST_5V` after a new SDP connection. PMIC VBUS was 4942mV,
CP VBUS 4962mV and CP was off. The old source predicate allowed an absent
adapter or a live PD adapter, but rejected the newly connected computer.
The worker subsequently failed its existing 16-second drain with old
contract/mode/input resources retained.

The original `mca_strategy_quickchg.c` `MCA_EVENT_USB_DISCONNECT` handler
clears the old connection, exits charging and disables FFC. In the iOS
translation, a stopped continuous owner can confirm that old contract has
disappeared on an absent adapter or a different attachment with a known
BC1.2/Type-C input. This requires the existing fresh low PMIC/CP readings,
CP off and no boost/OTG gate. Unknown and new PD sources retain the existing
negotiated exit. No PD5V request is sent to the computer.

The existing two independent fresh PMIC/CP cohorts still precede mode
restoration and input resume. Continuous exit records measured VBUS,
including zero after unplug, rather than claiming every disappearance is a
successful 5V request. The normal Runtime send-time check replays the same
production Buck state and allowed properties; no bypass was added. The
16-second drain and ownership on unknown effects remain unchanged.

The real Runtime/MCA worker scenario54 reproduces the old failure and passes
with this change: one CP disable, no PD request to SDP, mode/input restore,
SDP500/FCC800 ordinary charging and one successful worker finish. Fourteen
production Buck cases verify known ordinary inputs, offline0V, distinct
charger/CP timestamps and rejection of unknown, high, stale or same-source
facts. All 37 continuous Runtime scenarios and 211 prior charging cases
pass ASan/UBSan. These are computer results; actual quick reconnect and
factory90W remain unverified.

Current findings and live progress are maintained in the root project's
`docs/IOS27-POWER-STATUS.md`. `PWR-THERM-096` still requires real thermal
producer/consumer inputs, with a repaired LF/180-second paired sampler.
