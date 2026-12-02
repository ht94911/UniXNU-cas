# Power098: original charging scene SIC and startup handoff

Base: 097 `2495a22f2ab52e34d09e6dd08d4293b7c34ec074`.
097 completed Android180s -> same window iOS180s and normal Android/root
postflight/collector exit/release. Old PPS -> new SDP cleanup passed, but the
user still observed low steady power, repeated zero before settling and slow
ramp. The driver log contains one pump enable for that charger connection;
do not classify the AC zero observations as pump restart without evidence.

## Original SIC source and the missing runtime input

The actual handset `mi_thermald` (SHA256
`65a0071833acc16015379b72274eb3a255a7b19d252c62efea8ddf0fca8042e4`)
executes `charger_temp_thread` at a2f18. It reads the charger scene integer
(0..8), multiplies by1000 and calls `update_sic_algo_info` at b0618. The
screen monitor reads `thermal_message/screen_state` and calls the same
update. The normal N0 charging scene in saved Android records is8.

The actual `load_config` jump table proves max at config+d0 and min at+d8,
becoming base max/min cfg+30/+38 and effective max/min cfg+40/+48 in SIC.
At screen0 and offset8000 the full original update changes effective stage1,
2,3 min/max to15600mA and stage4 max to12400mA while retaining its3500mA
minimum. The original temperature triggers, clear values, recurrence target,
ks/ki and hot-stage limits remain unchanged. At screen1 or offset0 it restores
the original static limits. Twenty-eight actual-function cases at crossings
and both screen states match this candidate's function.

The current control now obtains display state from the existing backlight
owner only after DCS completion. Queued brightness/fades do not claim off;
unavailable/fault/free becomes unknown. The power binding's optional getter
keeps the normal static profile when unavailable. A fresh online sink without
boost/gate supplies the N0 charging scene offset; it does not change voltage,
PD requests or the physical eight-temperature cohort. T3 records the actual
screen validity/state/offset with its existing thermal inputs.

097 Android original virtual charging temperature41.1..42.3C had effective
wired limits5.7..12.4A. iOS kept5A at40.8..41.8C because it used the static
table. The dynamic table closes this concrete source difference; it is not a
fitted current/power curve or unconditional high-current override.

## Original startup handoff

097 attachment at725365ms authenticated at732047ms but enabled CP only at
781701ms. Its initial normalFCC500 feedback, normalFCC3000 feedback, and
secondFCC500 baseline each waited four cohorts plus unused timeout deadlines.
The original fast-charge startup reduces main current and suspends input;
those calibration round trips do not belong in the pump admission chain.

An authenticated lowFCC500 typed ACK now allows ordinary ICL/FV/enable setup.
After their actual confirmation the same broker checks full pump admission
before raising normalFCC3000. It first releases its own ordinary low ICL
vote through the original readback path. PumpFCC500 ACK then proceeds to
the existing input-suspend write and two fresh main cohorts, followed by pump
mode/watchdog, initial PPS and two fresh PMIC/CP cohorts, CP enable and FFC.
External low Min votes, missing authentication, invalid temperature/full/
fault/capability and unknown effects keep the existing normal or failed path.

Startup observation begins at the actual ACK, not the unused1500ms command
deadline. A post-initial-PPS catalog is read before its first new cohort; the
second startup cohort uses the original normal1s cadence. Running700/1000ms,
PPS arithmetic, max90W/APDO/OCP, source ownership and16s drain remain.

The same actual Runtime worker with original50ms MCA/12ms CP/8ms Gauge and
400ms FFC delays enabled at41630ms before and14750ms after (relative to
fixture start1000ms:40.630s ->13.750s). This is a computer comparison of the
executed chain, not a hardware timing acceptance. Dynamic screen-off/on/
unknown cases, continuous lifecycle, rapidSDP exit and prior266-related
contracts are qualified separately. Native layout/PAC and hardware results
must still be recorded before promotion.

Current blocker/fix/hardware progress is maintained in the root project's
`docs/IOS27-POWER-STATUS.md`, with immutable run evidence under097. Future
charger samples are180s; test admission does not require equal temperatures
or equal current tickets.
