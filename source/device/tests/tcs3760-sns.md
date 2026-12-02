The TCS3760 SNS codec has host source and schema qualification. No raw SSC report
capture was available for this work, and the generated reports are not hardware
observations. The model's sensor UID, client ID and SSC timestamp are synthetic.

Run from the device repository:

    python3 tests/tcs3760-sns-host.py

The runner compiles the real codec and the pinned existing QcomQrtr source with
GCC, warnings as errors, ASan and UBSan. It writes the binary, logs, independent
schema fixtures, source hashes and qualification results under the ignored
build/tcs3760-sns-host/ directory. It performs no network or hardware action.
Use --qcom-dir, --reference-root, --libsnsapi, --output or --cc to select
local inputs. Missing cached references or libsnsapi are explicitly recorded as
unavailable; the codec tests can still run.

Protocol fields were researched from public SNS source at
Rivko/android-firmware-qti-sdm670 revision
20bb8ae36c93fc16bbadda0e0a83f930c0c8a271. That same-family QMI header is IDL 1.2.
The cached device libsnsapi build ID 43d9c79dc87a43675a494780da249d3f independently
proves service 400, IDL 1.4, tool 6 and the normal request/response/report
descriptors. The runner checks its service table at 0x12c000, message rows at
0x4c780, descriptors at 0x4c7b0 and getter at 0x7870c. The public manifests
record exact URLs, revisions, lengths and SHA-256 hashes. Vendor sources supply
portable ABI facts; this codec is independently written BSD code.

Coverage includes exact unsent lookup/on-change/disable requests, output
capacity, normal QMI responses and optional fields, transaction and client
correlation, source-UID routing of message 768, empty default-list removal,
empty envelopes, fixed32/fixed64 fields, packed/unpacked binary32 lux, all four
accuracy values, bounded unknown fields, non-sample events, malformed lengths,
overflowing varints, missing required fields and duplicate known QMI TLVs.
Callbacks run only after full-frame validation. Truncated frames and corruption
after an early real sample must leave outputs and callback counts unchanged.
The maximum 1000-byte SNS payload is replayed through existing QRTR routing as
1023 unpadded QMI bytes inside a 1056-byte padded QRTR frame.

The QRTR test uses a test-only receive-table entry to exercise existing framing.
It never calls qcom_qrtr_add_service() to advertise a fake SNS server. Reused
QcomQrtr source is pinned to UniXNU-sheng revision
460179565a018c741b93e0b1efa07c55d4de497a; the runner checks both file hashes.

The production owner must supply the announced service endpoint, unadvertised
client port, response lifecycle and sufficient RX intent. The client owns
ordering, epoch, integer-lux conversion, Darwin receipt time and interval
limiting. Native/archive integration and actual phone delivery remain separate
qualification stages. Jumbo 0x22, extra 0x23, flush/attributes, True Tone and
multi-sensor support are outside this module.
