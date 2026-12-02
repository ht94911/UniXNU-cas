# 039: connector software charging inhibition

Normal5V previously used only the battery JEITA/full vote. The continuous
connector cohort was published for observation but did not change charging.
039 supplies that cohort and two independent PD connection signals to the
existing enable0/readback and enable1/readback paths.

The source starts from038's shutdown-before-unmount fix. Its default is mode5,
auth1, PACK1, continuous ADC3 and TSENS0. The previously qualified raw55-channel
TSENS observation remains available and is not repeated for this policy.

The actual OS4 `qcom_adsp_pd_protocol.ko` getter bodies confirm CID READ21022
and OTG-plugin READ21023, each1B. These are new metadata slots14/15, refreshed
by the same MCA worker. Validity requires the current link epoch, successful
boolean reply and existing3000ms freshness. USB online, boost enable and
Type-C mode keep their distinct meanings. The public SNAPSHOT remains14 slots
and2048 bytes; HISTORY selector3 carries the policy and connection evidence.

The independent BSD core uses N0's observed OS4 connector anti-burn predicates:
the hotter connector, direct65C, the60C/board<=50C combination and35C/rate>=4C/s.
Equal temperatures select channel0's rate. Integer rates use actual completed
cohort times, with the documented initial0 distinguished from measured rates.
Recovery requires temperature<55C, rate<4C/s and fresh CID0/OTG-plugin0.
The existing sequential conversion times and3000ms cohort TTL remain visible.

The Linux-local board-temperature notifier0x3c has no verified XNU input yet.
Its validity stays false. A potentially triggered60C board condition holds
charging disabled until the normal cold recovery conditions are established;
it is recorded separately from a confirmed thermal latch. Missing or partial
temperatures withdraw consumption and retain an established cooling state.
Healthy PM only rebuilds rate history; it does not create a permanent hot latch.

The control policy combines JEITA/full enable with connector permission. A
disabled policy now interrupts the FCC feedback window before another four
gauge cohorts, while preserving an already pending register readback. Send-time
validation rechecks the current connector permission before positive writes.
The core adds no GPIO, VDM, voltage-request or pump-enable operations.

Logic sources are the saved N0 FDT parameters, actual OS4 anti-burn module
56a04d0f and PD protocol module a2fde5d3, with public MCA used for comparison.
The existing ADC path comes from032b/033/037; charge ownership/readbacks come
from035; shutdown ownership comes from038. Host evidence covers30 new core
cases,8 new metadata cases and7 new control-consumer cases. Six new worker
scenarios, H3/T3/CRC consumers and a separate snapshot-cohort case passed;
standard diagnostic source/object linkage is closed. Snapshot policy and
readbacks use the same Control copy. Native/package and hardware results are
recorded separately when completed.
This is a connector software policy stage; complete board/skin thermal votes,
FFC, PPS/direct charging and physical hot protection remain unqualified.
