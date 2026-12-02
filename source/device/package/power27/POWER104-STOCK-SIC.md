# Power104: complete stock SIC coefficient and cadence correction

Base is103 b3d39c7, with actual desktop, original342/type1 notification and real
DCS off confirmed. The original100W run retained4:1 CP and167 acknowledged PPS
requests, but its effective SIC vote oscillated and the user saw a brief50W
peak. Whole stock fast charge is still unqualified.

The stock OS4 callback b0f2c loads ks2300000 from config+18 intoX5, and
ki188000 from+20 intoX6. b1294 appliesX6 to target-current temperature;
b12a4 appliesX5 to the first temperature difference. The old arithmetic
slice oracle assigned these registers backwards, so its passing results did
not verify the actual coefficient-loading path. The production recurrence is
now ki*e0+ks*(e0-e1), with the original signed arithmetic, bounds, triggers,
clear values and higher-temperature limits preserved.

The same fixed full callback, original generic cached-temperature getter,
full dynamic bound update and sysfs read/atoi/lseek agree with production C
on72 single-step and714 heating/holding/cooling/reheating inputs. At a steady
42.5C, original12.4A becomes12.306A after one poll; the old swapped code
produces11.25A. At42.045C while cooling from42.140C, original3.5A becomes
3.710040A but the old code remains clamped at3.5A. These are comparisons on
identical inputs, not predictions of a modified handset's thermal trajectory.

The original kernel stores wired_chg_curr in integer mA and returns the
accepted current times1000. The next software vote now uses that coordinate,
without accumulating fractions that the stock getter discarded. The raw
calculated microamp result remains available for the existing diagnostics.

NORMAL-SIC-BAT polling is1000ms. The existing ADC worker previously waited
another1000ms after the eight-input cohort completed; real103 board generation
advances imply about1766ms per update. Stock-continuous sampling now counts
that conversion duration inside the original period. The same ADC owner still
finishes every channel before a new cohort; no incomplete conversion is
restarted and no stale cohort is integrated. Existing three async real-worker
scenarios cover cool/hot/recovery, confirmed bright and unknown screen state,
with no manual call publishing a fictional board sample. The earlier fixture
expected8A recovery too soon at400s; its failed evidence is retained and the
assertion now follows the original188000 steady gain. Production was unchanged.

45 current lifecycle/runtime and58 affected controller cases have passed
ASan/UBSan. Original auth/PPS/CP mode and protection, main input suspend,
FFC/CV/full/recharge, retry/stop/16s drain, display ABI and lifetime remain.
Native arm64e objects, strict prelink, package and a fresh180s stock charger
trial are still required. The26.900s103 startup contains a remaining normal
FCC3000 rise/four-cohort wait before reducing to500; its exact stale initial
curve/admission interaction is recorded for the next repair, not declared fixed.

Sources: retained actual N0 OS4 mi_thermald and mca_charger_thermal sysfs
semantics, original decoded NORMAL profile; existing NezhaPowerControl and
single Runtime ADC owner. Latest UniXNU/main8542980 and myron-nextf1a1bfe
were fetched; pandora/Pagani/fairlady/cas/umi supply no replacement for this
complete N0 stock SIC path. Original binaries, device logs and coefficient
analysis remain local and are excluded from the CI source set.

Current progress is maintained in the root project's docs/IOS27-POWER-STATUS.md.
