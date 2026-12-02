# Power105: original SIC device and low-current pump startup

Base104 1a9f366 corrected the actual SIC coefficient roles, integer-mA feedback
and original polling period. In its completed second trial the handset stayed
in4:1/PPS/FFC,134 writes were acknowledged and133 targets confirmed with two
new voltage cohorts. Virtual CHARGER reached42.674C and its current target
fell to3.5A; the user observed30+W briefly, then15–20W. Whole stock fast
charge is still incomplete.

The current implementation includes the original thermal device between the
SIC arithmetic and pump current budget. The actual N0 PD class and thermal
module were executed locally on38 matching capability/type cases: rawPD11
uses the advertised power, authenticated12 uses the original classifier,
then the N0 device90W maximum and33/67/90 initialization bands produce
6600/12400/15600mA. This is an initial bound, not an unconditional high vote.
The device stores the accepted SIC request in integermA and reads back
min(initialFCC,acceptedSIC). The raw recurrence result, accepted request,
initial bound and effective readback are now separate state values.

The original USB monitor and thermal disconnect handlers clear current votes
without resetting the daemon's sensor history and hysteresis flags. Preserve
that history across source events, revoke current validity, and require a
complete fresh eight-input cohort in the new epoch/attachment before control
can use it. Invalid/partial/retained readings never gain new validity or
publish a synthetic previous temperature. Type changes evaluate the accepted
SIC request rather than the previous min result.

The remaining startup loop came from two concrete gates: the startup curve
rejected a negative net battery current while the main500mA vote was already
acknowledged, and the previous main-state cohort could still precede the
completed enable readback. After the original ICL/FV/enable/lowFCC completion,
use the existing startup-profile operation; hold500mA while the existing
metadata worker obtains current samples for the1500ms command horizon.
Every pump/auth/thermal/full/voltage/CP protection check remains active. Two
negative585mA cold-source scenarios improve15.050→8.990s on the real worker
with original simulated wire delays. Eight admission boundary cases cover
stale/exact freshness, old/current main-state, auth, thermal and full states.

All47 current worker,58 affected controller and40 related ADC/PM/diagnostic
cases have passed ASan/UBSan. Current source/device and full original
coefficient/callback checks are retained separately; new target arm64e
objects, privateControl header consumers, strict prelink, package and
handset180s are still required before promotion.

Use the original T3 logger on each completed thermal poll, retaining previous
CHARGER temperature, calculatedSIC, acceptedmA, initialFCC and effective
mA with its actual eight readings. No separate trace system or fast poll was
added. The selected trial's1s sampling, oneADC owner, existing16MiB logger,
PPS arithmetic/ACK/two-voltage confirmation,4:1 mode/OVP/OCP/watchdog,
main input lifecycle, FFC/CV/full/recharge, ordinaryfallback and16s drain
remain. The raw power difference between103/104 is not an equal-condition
hardware comparison; neither host timing nor33endpoint plausibility proves
this105candidate will achieve90W.

Sources: retained actual N0 OS4 mi_thermald, mca_protocol_pd_class and
mca_charger_thermal instructions/decodedNORMAL profile; existing
NezhaPowerControl, Runtime and CCCV. Original binaries and handset evidence
stay local and never enter the CI source delivery. Fresh public reference
fetches8542980/main andf1a1bfe/myron-next remain unchanged; no direct
pandora/Pagani/fairlady/cas/umi replacement for this N0 stock chain exists.
Current progress lives in the root project's docs/IOS27-POWER-STATUS.md.
