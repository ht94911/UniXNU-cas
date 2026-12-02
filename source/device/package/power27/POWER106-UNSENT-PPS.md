# Power106: revoke an unsent PPS plan without stopping the confirmed pump

The completed105trial has994valid SICrows and988adjacent cohorts, with446
changes executed through the retained original mi_thermald callback. All
observed recurrence,history,board coefficients and integer device readback
match. Real CHARGER warming above42C explains the12.4A-to3.5A decline.
The user saw about40+W followed by almost0W; the whole chain failed.

The late zero has a separate concrete cause. At935141ms the controller used
SIC4189mA,battery3183mA and CPbus986mA to queue15760mV/4950mA, a20mV
increase from the confirmed15740mV. Before its wire send, the new board
cohort at935142ms changed SICto4119mA. The original boost comparison then
requires986<979, which is false. The send-time recheck rejects the old
request before transmission. NotOpen(-2) was counted as a transport failure,
so the worker stopped its otherwise healthy4:1 pump, restored5V/input and
remained at FCC/ICL100mA on the same source. The post-exit CPerror35 is
Darwin EAGAIN from that software telemetry fence, not a physicalCPfailure.

On the existing worker, immediately before send, cancel only this verified
untransmitted running PPS plan if the live full guard no longer permits it.
The last contract must be confirmed by both fresh voltage observations.
Keep its PPS voltage/current, pump/input owners, FFC, authentication, history
and the consumed gauge generation; clear only pending planned-write state.
The normal monitor waits for the next source cohort and creates a new ID.
A1 never claims an ACK for the cancelled plan. Its existingT1 logger records
pps_unsent_replan/wire_sent0. No accepted or uncertain write is replayed.

The actual Control path reproduces105's exact request and rejection. The new
Runtime cancels before io.send_mca, does not resend on the same cohort, then
sends a new ID and accepts its real MCAACK after a freshcohort. Fourteen
boundaries keep accepted writes, source/identity mismatch, expiry, first
startup and real protection exits unchanged.47current worker and58related
control cases pass ASanUBSan, with the original regulator, thermal law,
20mV/PPS steps, OCP/OVP, FFC, two-voltage/input observation and16s drain.
Target arm64e/private-header caller linkage, completepackage and the next
original-charger180s still require verification; no90Wpromotion is claimed.

Sources: existing NezhaPowerControl/Runtime sole broker and actual105 saved
records; retained original N0 mcaquickcharge regulation and mi_thermald.
Original sources compute one decision per monitor interval; there is no stock
second policy that turns a changed unsent decision into a hardwarefailure.
Public referencefetches after105: UniXNU/main8542980 andmyron-nextf1a1bfe.
Pandora/Pagani/fairlady/cas/umi retain no direct substitute for this N0 flow.
Private binaries, device records and identity remain local, outside CI/Git.
Current state: root project docs/IOS27-POWER-STATUS.md.
