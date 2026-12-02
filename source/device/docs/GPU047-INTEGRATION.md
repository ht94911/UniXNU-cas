# GPU047 Wi-Fi / Bluetooth / brightness integration

Base: GPU0464132a68. The original GPU objective and measured bottlenecks are in
`/mnt/i/Code/UniXNU-nezha/docs/handoffs/GPU046-CONTINUATION-20261114.md`; read it after context recovery.

Sources: Wi-Fi023recipe d0c5229 / Native77128f6; Bluetooth024Native01895154ea; manual0057409f19 and ALS017374f5b6. No official main package is replaced by this source commit.

The imported radio code retains its real firmware, naming, security and packet paths.
The persistent-ready gate accepts GPU046's mounted resumed Data with no storage error.
Sensor bank7/slots9-12 are reserved in both radio allocators. APPS route changes
share the actual ALS/USB configuration lock. WCN and ALS share transaction lease6
for RSC votes; ALS proxy handover preserves the real successful WCN lmx floor.
No extra sensor/GLINK/QRTR worker is introduced. GPU046 HID including bounded input,
GPU render policy, PNG043 and dictation046 changes remain.

All46 original24A446 signed-page entries (GPU2/Wi-Fi21/BT23) were checked locally
for original bytes, page bounds and overlap; Native table capacity is64.
Private firmware, ADSP/sensor inputs and signed runtime are filled locally.

Current status: source integration and host checks; new native build, strict
link, private-input finalization, package and combined hardware validation pending.
