# nezha27 original-backed OLED brightness

The original24A446 class binding was compiler/PAC/lifecycle-qualified in067b.
068 adds the real DSI0 FIFO adapter and normal-range brightness service.
This integration is not hardware-qualified yet and no068 device package exists.

The selected SoC supplies Sm8850DsiFifo.h by exact source digest. The board
maps only9ac0000/4KiB after existing USB ACTIVE/root-worker gating. No DSI1,
MDSS top,clock/reset or DMA-memory setup is performed. Inherited controller
version,engine/control state and GOP geometry must match before a command.
The initial0x394 command must complete physically and inherited command state
must read back before backlight-control and the real subclass are published.

Mailbox queuing reuses sheng's asynchronous service pattern. Accepted requests
are not displayed as confirmed brightness until transfer completion. Positive
values below7 map to7;normal range ends5460,matching stock max-brightness-normal.
No HBM/calibration/tone-map capability is advertised. Queued newest requests
replace prior unsent ones. A transfer failure/timeout stops further writes.

No067/068 result is a welcome-screen or finger-gesture qualification. Keep the
verified17 payload and readonly27 root independently protected.


069 supplies the original27 brightness-data contract from a private local ADT
profile. The source contains only its bounded format/validator. Configured
Android mBacklight/mNits data is interpolated locally into a strictly increasing
65-point IOFixed curve,restricted to the conservative5460 cap. It is not a
new photometric calibration and is not sent to CI. The actual boot-selected
p1_42_0d_0b_p21 panel has a normal maximum8191;the default DT panel's5460
value must not be mistaken for that active panel's maximum.

Both backlight-calibration-parameters (six original16.16 keys) and
backlight-marketing-table (16.16 OSData) precede discoverable service publication.
A missing,malformed or nonmonotonic profile refuses initialization before MMIO.
068's initial DCS command was hardware-confirmed,but publishing without these
properties exposed an original CoreBrightness null-table fault. This version
retains the physical ACK requirement and does not change that original code.
