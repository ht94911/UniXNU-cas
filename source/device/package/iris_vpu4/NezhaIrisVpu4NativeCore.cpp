/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Qualcomm Iris VPU 4.0 kernel runtime: bringup, IRQ, HFI Gen2 decoder sessions. */
#include "NezhaIrisVpu4NativeCore.h"
#include "NezhaIrisVpu4Regs.h"
#include "NezhaIrisVpu4Clock.h"
#include "NezhaIrisHfiGen2.h"
#include "NezhaIrisVpu4NativeSmmu.h"
#include "Sm8850ResourcesNative.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <sys/systm.h>
#include <string.h>

extern "C" vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern "C" int proc_selfpid(void);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *),
    void *, uint32_t *, uint64_t *);
extern "C" int nezha_iris_pas_load_auth(const uint8_t *elf, size_t elf_len,
    unsigned pas, uint64_t mem_pa, uint64_t mem_size);
extern "C" int nezha_iris_pas_shutdown(unsigned pas);
extern "C" int nezha_iris_mem_protect_video(uint32_t cp_start, uint32_t cp_size,
    uint32_t cp_nonpixel_start, uint32_t cp_nonpixel_size);

extern "C" const uint8_t nezha_iris_vpu_fw_slot[];
extern "C" const uint64_t nezha_iris_vpu_fw_slot_size;

namespace {

constexpr unsigned MaxInputSlots = 4;
constexpr unsigned MaxOutputSlots = 12;
constexpr unsigned MaxQueuedFrames = 16;

struct QueuedOutputFrame {
    uint32_t index;
    uint32_t data_offset;
    uint32_t data_size;
    uint32_t flags;
    uint64_t timestamp;
};

struct IrisSession {
    bool     active;
    int      owner_pid;
    uint32_t handle;
    uint32_t session_id;
    uint32_t codec_abi;
    uint32_t codec_hfi;
    uint32_t width;
    uint32_t height;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t crop_w;
    uint32_t crop_h;
    uint32_t stride_y;
    uint32_t scanlines_y;
    uint32_t frame_bytes;
    uint32_t min_out_count;
    uint32_t out_slot_count;
    bool     output_started;
    bool     dpb_queued;
    bool     psc_pending;
    bool     opsc_pending;
    bool     in_in_fw[MaxInputSlots];
    uint32_t next_in_slot;
    bool     session_error;
    uint32_t last_hfi_error;
    uint32_t psc_prop_count;
    struct nezha_hfi_psc_prop psc_props[NEZHA_HFI_MAX_PSC_PROPS];
    uint32_t opsc_count;
    uint32_t last_pkt_type;
    uint32_t last_pkt_port;
    uint32_t last_pkt_flags;
    uint32_t out_iova[MaxOutputSlots];
    bool     out_in_fw[MaxOutputSlots];

    QueuedOutputFrame ready_q[MaxQueuedFrames];
    uint32_t ready_head;
    uint32_t ready_tail;
    uint32_t ready_count;
};

struct IrisCore {
    volatile uint8_t *vpu_base;
    volatile uint8_t *vcc_base;
    volatile uint8_t *gcc_base;
    NezhaIrisMmioIo   vpu_io;
    NezhaIrisMmioIo   vcc_io;
    NezhaIrisMmioIo   gcc_io;

    struct nezha_iris_smmu_pool pool;
    struct nezha_hfi_iface hfi;

    uint32_t irq_readback;
    uint64_t irq_route;
    volatile uint64_t irq_count;
    volatile uint32_t irq_stuck_streak;
    volatile uint32_t irq_masked_st;

    uint32_t boot_stage;
    int32_t  boot_error;
    bool     ready;
    bool     sys_init_ack;
    char     fw_version[64];
    uint64_t frames_decoded;

    uint32_t next_handle;
    IrisSession session;

    uint8_t  cmd_pkt[NEZHA_HFI_MAX_PKT_BYTES];
    uint8_t  msg_pkt[NEZHA_HFI_MAX_PKT_BYTES];
};

static IOLock *g_iris_lock = nullptr;
static void iris_lock_enter(void) { if (!g_iris_lock) g_iris_lock = IOLockAlloc(); if (g_iris_lock) IOLockLock(g_iris_lock); }
static void iris_lock_leave(void) { if (g_iris_lock) IOLockUnlock(g_iris_lock); }
static IrisCore g_core;

static uint32_t mmio_read32(void *ctx, uint32_t offset)
{
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(
        static_cast<volatile uint8_t *>(ctx) + offset);
    uint32_t v = *reg;
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

static void mmio_write32(void *ctx, uint32_t offset, uint32_t val)
{
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(
        static_cast<volatile uint8_t *>(ctx) + offset);
    *reg = val;
    __asm__ volatile("dsb st" ::: "memory");
}

static void mmio_delay_us(void *, uint32_t us) { IODelay(us); }

static void iris_raise_interrupt(void)
{
    mmio_write32(const_cast<uint8_t *>(g_core.vpu_base), IRIS_CPU_IC_SOFTINT_REG, 1u);
}

static void iris_clear_interrupt(void)
{
    volatile uint8_t *base = g_core.vpu_base;
    if (!base) return;
    /* Thread-context polling only (SPI 174 stays masked so level-triggered IRQ storms are impossible). */
    (void)mmio_read32(const_cast<uint8_t *>(base), IRIS_WRAPPER_INTR_STATUS_REG);
    mmio_write32(const_cast<uint8_t *>(base), IRIS_CPU_CS_A2HSOFTINTCLR_REG, 1u);
}

static uint64_t now_ms(void)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static int hfi_send_pkt(uint32_t bytes)
{
    if (!bytes) return -22;
    int rc = nezha_hfi_queue_write(&g_core.hfi, NEZHA_HFI_Q_CMD, g_core.cmd_pkt, bytes);
    if (rc == 0) iris_raise_interrupt();
    return rc;
}

static void session_push_ready(IrisSession &s, const struct nezha_hfi_buffer &hb)
{
    if (s.ready_count >= MaxQueuedFrames) return;
    QueuedOutputFrame &q = s.ready_q[s.ready_tail];
    q.index = hb.index;
    q.data_offset = hb.data_offset;
    q.data_size = hb.data_size;
    q.flags = hb.flags;
    q.timestamp = hb.timestamp;
    s.ready_tail = (s.ready_tail + 1u) % MaxQueuedFrames;
    s.ready_count++;
}

static bool session_pop_ready(IrisSession &s, QueuedOutputFrame *out)
{
    if (s.ready_count == 0u) return false;
    *out = s.ready_q[s.ready_head];
    s.ready_head = (s.ready_head + 1u) % MaxQueuedFrames;
    s.ready_count--;
    return true;
}

static unsigned hfi_drain_messages(bool *saw_open, bool *saw_close, bool *saw_stop, bool *saw_drain)
{
    unsigned count = 0;
    uint32_t msg_bytes = 0;
    iris_clear_interrupt();
    while (nezha_hfi_queue_read(&g_core.hfi, NEZHA_HFI_Q_MSG, g_core.msg_pkt,
                                sizeof(g_core.msg_pkt), &msg_bytes) == 0) {
        struct nezha_hfi_parsed_events ev;
        if (nezha_hfi_parse_response(g_core.msg_pkt, msg_bytes, &ev) != 0) continue;
        count++;
        if (ev.sys_init_done) g_core.sys_init_ack = true;
        if (ev.got_image_version) strlcpy(g_core.fw_version, ev.image_version, sizeof(g_core.fw_version));
        if (ev.sys_error) printf("NEZHA IRIS VPU4: HFI SYS ERROR type=%#x\n", ev.sys_error_type);
        if (g_core.session.active && ev.session_id == g_core.session.session_id) {
            IrisSession &s = g_core.session;
            if (ev.session_open_done && saw_open) *saw_open = true;
            if (ev.session_close_done && saw_close) *saw_close = true;
            if (ev.session_stop_done && saw_stop) *saw_stop = true;
            if (ev.session_drain_done && saw_drain) *saw_drain = true;
            if (ev.session_error) {
                s.session_error = true;
                s.last_hfi_error = ev.session_error_type;
                printf("NEZHA IRIS VPU4: session %u error=%#x pkt_id=%u port=%u\n",
                       s.session_id, ev.session_error_type, ev.session_error_id, ev.session_error_port);
            }
            if (ev.last_pkt_type) {
                s.last_pkt_type = ev.last_pkt_type;
                s.last_pkt_port = ev.last_pkt_port;
                s.last_pkt_flags = ev.last_pkt_flags;
            }
            if (ev.settings_change) {
                s.psc_pending = true;
                if (ev.psc_width && ev.psc_height) { s.width = ev.psc_width; s.height = ev.psc_height; }
                if (ev.has_psc_crop && s.width > ev.psc_crop_x + ev.psc_crop_right &&
                    s.height > ev.psc_crop_y + ev.psc_crop_bottom) {
                    s.crop_x = ev.psc_crop_x;
                    s.crop_y = ev.psc_crop_y;
                    s.crop_w = s.width - ev.psc_crop_x - ev.psc_crop_right;
                    s.crop_h = s.height - ev.psc_crop_y - ev.psc_crop_bottom;
                } else {
                    s.crop_x = 0; s.crop_y = 0; s.crop_w = s.width; s.crop_h = s.height;
                }
                if (ev.psc_min_out_count) s.min_out_count = ev.psc_min_out_count;
                if (ev.psc_prop_count > 0u) {
                    s.psc_prop_count = ev.psc_prop_count;
                    memcpy(s.psc_props, ev.psc_props, ev.psc_prop_count * sizeof(s.psc_props[0]));
                }
                printf("NEZHA IRIS VPU4: PSC %ux%u crop=(%u,%u %ux%u) min_out=%u props=%u\n",
                    s.width, s.height, s.crop_x, s.crop_y, s.crop_w, s.crop_h,
                    s.min_out_count, s.psc_prop_count);
            }
            if (ev.opsc_settings_change) {
                s.opsc_pending = true;
                s.opsc_count++;
                if (ev.psc_prop_count > 0u) {
                    s.psc_prop_count = ev.psc_prop_count;
                    memcpy(s.psc_props, ev.psc_props, ev.psc_prop_count * sizeof(s.psc_props[0]));
                }
            }
            if (ev.input_buf_done) {
                if (ev.input_buf.index < MaxInputSlots) s.in_in_fw[ev.input_buf.index] = false;
            }
            if (ev.output_buf_done) {
                if (ev.output_buf.index < MaxOutputSlots) s.out_in_fw[ev.output_buf.index] = false;
                session_push_ready(s, ev.output_buf);
            }
        }
    }
    static uint32_t s_dbg_logs = 0u;
    while (nezha_hfi_queue_read(&g_core.hfi, NEZHA_HFI_Q_DBG, g_core.msg_pkt,
                                sizeof(g_core.msg_pkt), &msg_bytes) == 0) {
        if (s_dbg_logs < 24u && msg_bytes > sizeof(struct nezha_hfi_header) + sizeof(struct nezha_hfi_packet) + 12u) {
            const uint8_t *p = g_core.msg_pkt + sizeof(struct nezha_hfi_header) + sizeof(struct nezha_hfi_packet) + 12u;
            uint32_t avail = msg_bytes - (uint32_t)(sizeof(struct nezha_hfi_header) + sizeof(struct nezha_hfi_packet) + 12u);
            char line[160];
            uint32_t j = 0u;
            for (uint32_t i = 0u; i < avail && j + 1u < sizeof(line); ++i) {
                uint8_t c = p[i];
                if (c == 0u) break;
                if (c >= 0x20u && c <= 0x7eu) line[j++] = (char)c;
            }
            line[j] = '\0';
            if (j > 2u) {
                s_dbg_logs++;
                printf("NEZHA IRIS FWDBG: %s\n", line);
            }
        }
    }
    return count;
}

static uint32_t abi_to_hfi_codec(uint32_t c)
{
    switch (c) {
    case NEZHA_IRIS_CODEC_AVC:  return HFI_CODEC_DECODE_AVC;
    case NEZHA_IRIS_CODEC_HEVC: return HFI_CODEC_DECODE_HEVC;
    case NEZHA_IRIS_CODEC_VP9:  return HFI_CODEC_DECODE_VP9;
    case NEZHA_IRIS_CODEC_AV1:  return HFI_CODEC_DECODE_AV1;
    default: return 0u;
    }
}

static int queue_internal_buffer(uint32_t session_id, uint32_t buf_type, uint32_t index,
                                 uint32_t iova, uint32_t bytes)
{
    struct nezha_hfi_buffer hb{};
    hb.type = buf_type; hb.index = index; hb.base_address = iova;
    hb.buffer_size = bytes; hb.flags = HFI_BUF_HOST_FLAGS_CB_NON_SECURE;
    uint32_t port = (buf_type == HFI_BUFFER_PERSIST) ? HFI_PORT_NONE : HFI_PORT_BITSTREAM;
    uint32_t n = nezha_hfi_build_buffer_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
                                            session_id, port, &hb);
    return hfi_send_pkt(n);
}

static int queue_output_slot(IrisSession &s, uint32_t idx)
{
    if (idx >= s.out_slot_count || s.out_in_fw[idx]) return 0;
    struct nezha_hfi_buffer hb{};
    hb.type = HFI_BUFFER_RAW; hb.index = idx; hb.base_address = s.out_iova[idx];
    hb.buffer_size = s.frame_bytes; hb.flags = HFI_BUF_HOST_FLAGS_CB_NON_SECURE;
    uint32_t n = nezha_hfi_build_buffer_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
                                            s.session_id, HFI_PORT_RAW, &hb);
    int rc = hfi_send_pkt(n);
    if (rc == 0) s.out_in_fw[idx] = true;
    return rc;
}

static int queue_dpb_slot(IrisSession &s, uint32_t idx, uint32_t iova, uint32_t bytes)
{
    struct nezha_hfi_buffer hb{};
    hb.type = HFI_BUFFER_DPB;
    hb.index = idx;
    hb.base_address = iova;
    hb.buffer_size = bytes;
    hb.flags = HFI_BUF_HOST_FLAGS_CB_NON_SECURE;
    uint32_t n = nezha_hfi_build_buffer_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
                                            s.session_id, HFI_PORT_RAW, &hb);
    return hfi_send_pkt(n);
}

static bool psc_props_has(const IrisSession &s, uint32_t prop_type)
{
    for (uint32_t i = 0; i < s.psc_prop_count; ++i) {
        if (s.psc_props[i].type == prop_type) return true;
    }
    return false;
}

static int echo_psc_props_to_raw(const IrisSession &s, uint32_t w, uint32_t h)
{
    uint32_t n;
    for (uint32_t i = 0; i < s.psc_prop_count; ++i) {
        const struct nezha_hfi_psc_prop &pp = s.psc_props[i];
        if (!pp.type || (pp.plen != 4u && pp.plen != 8u)) continue;
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, pp.type, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            pp.payload_info, pp.data, pp.plen);
        if (hfi_send_pkt(n)) return -5;
    }
    if (!psc_props_has(s, HFI_PROP_BITSTREAM_RESOLUTION)) {
        uint32_t res_packed = ((w & 0xffffu) << 16) | (h & 0xffffu);
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            HFI_PAYLOAD_U32, &res_packed, sizeof(res_packed));
        if (hfi_send_pkt(n)) return -5;
    }
    if (!psc_props_has(s, HFI_PROP_CROP_OFFSETS)) {
        uint32_t right_off = (w >= s.crop_x + s.crop_w && s.crop_w) ? (w - (s.crop_x + s.crop_w)) : 0u;
        uint32_t bottom_off = (h >= s.crop_y + s.crop_h && s.crop_h) ? (h - (s.crop_y + s.crop_h)) : 0u;
        uint32_t crop_offsets[2] = {
            ((s.crop_x & 0xffffu) << 16) | (s.crop_y & 0xffffu),
            ((right_off & 0xffffu) << 16) | (bottom_off & 0xffffu)
        };
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            HFI_PAYLOAD_64_PACKED, crop_offsets, sizeof(crop_offsets));
        if (hfi_send_pkt(n)) return -5;
    }
    if (!psc_props_has(s, HFI_PROP_LUMA_CHROMA_BIT_DEPTH)) {
        uint32_t bit_depth = 0x00080008u;
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            HFI_PAYLOAD_U32, &bit_depth, sizeof(bit_depth));
        if (hfi_send_pkt(n)) return -5;
    }
    if (!psc_props_has(s, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT)) {
        uint32_t min_out = s.min_out_count ? s.min_out_count : 4u;
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            HFI_PAYLOAD_U32, &min_out, sizeof(min_out));
        if (hfi_send_pkt(n)) return -5;
    }
    if (s.codec_hfi == HFI_CODEC_DECODE_AVC && !psc_props_has(s, HFI_PROP_CODED_FRAMES)) {
        uint32_t coded_frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG;
        n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_PROP_CODED_FRAMES, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
            HFI_PAYLOAD_U32, &coded_frames, sizeof(coded_frames));
        if (hfi_send_pkt(n)) return -5;
    }
    return 0;
}

static int handle_opsc(IrisSession &s)
{
    uint32_t w = s.width ? s.width : 1920u;
    uint32_t h = s.height ? s.height : 1080u;
    if (s.psc_prop_count > 0u) {
        (void)echo_psc_props_to_raw(s, w, h);
    }
    uint32_t resume_reason = HFI_CMD_SETTINGS_CHANGE;
    uint32_t n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_RESUME, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_RAW, HFI_PAYLOAD_U32, &resume_reason, sizeof(resume_reason));
    if (hfi_send_pkt(n)) return -5;
    s.opsc_pending = false;
    printf("NEZHA IRIS VPU4: session %u OPSC #%u resumed props=%u\n",
        s.handle, s.opsc_count, s.psc_prop_count);
    return 0;
}

static int configure_output_and_resume_psc(IrisSession &s)
{
    /* Exact Linux iris_vdec_streamon_output() + iris_process_streamon_output() +
     * iris_hfi_gen2_session_start(CAPTURE) + iris_hfi_gen2_session_resume_drc(OUTPUT):
     * 1) Set HFI_PORT_RAW config params: OPB_ENABLE=1, COLOR_FORMAT=NV12,
     *    LINEAR_STRIDE_SCANLINE (8-byte HFI_PAYLOAD_64_PACKED), HOST_MAX_COUNT=64.
     * 2) Subscribe OPSC on HFI_PORT_RAW, verbatim-echo ALL captured IPSC properties onto
     *    HFI_PORT_RAW (preventing spurious OPSC pause), subscribe OUTPUT props, START(RAW).
     * 3) Queue HFI_BUFFER_DPB (UBWC NV12, once) + HFI_BUFFER_RAW (linear NV12, unqueued only).
     * 4) LAST: send HFI_CMD_RESUME(HFI_PORT_BITSTREAM, HFI_CMD_SETTINGS_CHANGE) w/ RESP|INTR. */
    uint32_t w = s.width ? s.width : 1920u;
    uint32_t h = s.height ? s.height : 1080u;
    s.stride_y = nezha_iris_calc_nv12_stride(w);
    s.scanlines_y = nezha_iris_calc_nv12_scanlines(h);
    s.frame_bytes = nezha_iris_calc_nv12_size(w, h);
    uint32_t dpb_bytes = nezha_iris_calc_nv12_ubwc_size(w, h);

    uint32_t opb_en = 1u; /* Split mode required for linear NV12 on Iris VPU3x/VPU4x */
    uint32_t color_fmt = HFI_COLOR_FMT_NV12;
    uint32_t linear_stride[2] = {
        ((s.stride_y & 0xffffu) << 16) | (s.scanlines_y & 0xffffu),
        ((s.stride_y & 0xffffu) << 16) | ((s.scanlines_y / 2u) & 0xffffu)
    };
    uint32_t host_max_cnt = 64u;

    uint32_t n;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_OPB_ENABLE, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
        HFI_PAYLOAD_U32, &opb_en, sizeof(opb_en));
    if (hfi_send_pkt(n)) return -5;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_COLOR_FORMAT, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
        HFI_PAYLOAD_U32_ENUM, &color_fmt, sizeof(color_fmt));
    if (hfi_send_pkt(n)) return -5;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_LINEAR_STRIDE_SCANLINE, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
        HFI_PAYLOAD_64_PACKED, linear_stride, sizeof(linear_stride));
    if (hfi_send_pkt(n)) return -5;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE, HFI_PORT_RAW,
        HFI_PAYLOAD_U32, &host_max_cnt, sizeof(host_max_cnt));
    if (hfi_send_pkt(n)) return -5;

    if (!s.output_started) {
        n = nezha_hfi_build_subscribe_psc_port(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, s.codec_hfi, HFI_PORT_RAW);
        if (hfi_send_pkt(n)) return -5;

        if (echo_psc_props_to_raw(s, w, h) != 0) return -5;

        n = nezha_hfi_build_subscribe_output_props(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, s.codec_hfi);
        if (hfi_send_pkt(n)) return -5;

        n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_CMD_START, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
            HFI_PORT_RAW, HFI_PAYLOAD_NONE, nullptr, 0u);
        if (hfi_send_pkt(n)) return -5;
        s.output_started = true;
        IOSleep(2);
        hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);
    }

    uint32_t dpb_count = s.min_out_count ? s.min_out_count : 4u;
    if (dpb_count < 4u) dpb_count = 4u;
    uint32_t pool_bytes = g_core.pool.output_bytes;
    while (dpb_count > 2u && (uint64_t)dpb_count * dpb_bytes + 2ULL * s.frame_bytes > pool_bytes) {
        dpb_count--;
    }
    uint32_t dpb_total = dpb_count * dpb_bytes;
    if (dpb_total + 2u * s.frame_bytes > pool_bytes) {
        printf("NEZHA IRIS VPU4: output pool too small for %ux%u (dpb=%ux%u raw=%u)\n",
            w, h, dpb_count, dpb_bytes, s.frame_bytes);
        return -12;
    }
    uint32_t raw_avail = pool_bytes - dpb_total;
    uint32_t max_fit = raw_avail / s.frame_bytes;
    if (max_fit > MaxOutputSlots) max_fit = MaxOutputSlots;
    uint32_t want = s.min_out_count ? (s.min_out_count + 2u) : 6u;
    if (want < 4u) want = 4u;
    if (want > max_fit) want = max_fit;
    s.out_slot_count = want;

    uint32_t dpb_base = g_core.pool.output_iova;
    if (!s.dpb_queued) {
        for (uint32_t i = 0; i < dpb_count; ++i) {
            (void)queue_dpb_slot(s, i, dpb_base + i * dpb_bytes, dpb_bytes);
        }
        s.dpb_queued = true;
    }

    uint32_t raw_base = dpb_base + dpb_total;
    for (uint32_t i = 0; i < s.out_slot_count; ++i) {
        s.out_iova[i] = raw_base + i * s.frame_bytes;
        if (!s.out_in_fw[i]) {
            (void)queue_output_slot(s, i);
        }
    }

    uint32_t resume_reason = HFI_CMD_SETTINGS_CHANGE;
    n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_RESUME, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, &resume_reason, sizeof(resume_reason));
    if (hfi_send_pkt(n)) return -5;

    s.psc_pending = false;
    printf("NEZHA IRIS VPU4: session %u PSC %ux%u stride=%u/%u dpb=%ux%#x raw=%ux%#x echoed=%u pkt_seq=%u\n",
        s.handle, w, h, s.stride_y, s.scanlines_y, dpb_count, dpb_bytes,
        s.out_slot_count, s.frame_bytes, s.psc_prop_count, g_core.hfi.packet_seq);
    return 0;
}

static int copy_nv12_to_user(const IrisSession &s, uint32_t base_iova, uint32_t data_offset,
                             const struct nezha_iris_decode_req &req)
{
    uint32_t vis_w = s.crop_w ? s.crop_w : s.width;
    uint32_t vis_h = s.crop_h ? s.crop_h : s.height;
    uint32_t src_stride = s.stride_y;
    uint32_t src_y_iova = base_iova + data_offset + s.crop_y * src_stride + s.crop_x;
    uint32_t src_uv_iova = base_iova + data_offset + src_stride * s.scanlines_y +
                           (s.crop_y / 2u) * src_stride + (s.crop_x & ~1u);

    if (!req.dst_y_addr || !req.dst_uv_addr || req.dst_y_stride < vis_w || req.dst_uv_stride < vis_w) return -22;
    if ((uint64_t)req.dst_y_stride * vis_h > req.dst_y_size ||
        (uint64_t)req.dst_uv_stride * ((vis_h + 1u) / 2u) > req.dst_uv_size) return -28;

    nezha_iris_smmu_sync_for_cpu(base_iova + data_offset, s.frame_bytes);

    if (req.dst_y_stride == src_stride && s.crop_x == 0u) {
        int err = nezha_iris_smmu_copy_to_user(src_y_iova, req.dst_y_addr, src_stride * vis_h);
        if (err) return -err;
    } else {
        for (uint32_t row = 0; row < vis_h; ++row) {
            int err = nezha_iris_smmu_copy_to_user(src_y_iova + row * src_stride,
                req.dst_y_addr + (uint64_t)row * req.dst_y_stride, vis_w);
            if (err) return -err;
        }
    }

    uint32_t uv_rows = (vis_h + 1u) / 2u;
    if (req.dst_uv_stride == src_stride && s.crop_x == 0u) {
        int err = nezha_iris_smmu_copy_to_user(src_uv_iova, req.dst_uv_addr, src_stride * uv_rows);
        if (err) return -err;
    } else {
        for (uint32_t row = 0; row < uv_rows; ++row) {
            int err = nezha_iris_smmu_copy_to_user(src_uv_iova + row * src_stride,
                req.dst_uv_addr + (uint64_t)row * req.dst_uv_stride, vis_w);
            if (err) return -err;
        }
    }
    return 0;
}

} /* namespace */

extern "C" int nezha_iris_core_boot(void)
{
    iris_lock_enter();
    if (g_core.ready) { iris_lock_leave(); return 0; }
    g_core.boot_stage = 1u;
    g_core.boot_error = 0;
    strlcpy(g_core.fw_version, "uninitialized", sizeof(g_core.fw_version));

    const auto *hdr = reinterpret_cast<const struct nezha_iris_fw_header *>(nezha_iris_vpu_fw_slot);
    if (nezha_iris_vpu_fw_slot_size < NEZHA_IRIS_FW_HEADER_BYTES + 52u ||
        hdr->magic != NEZHA_IRIS_FW_SLOT_MAGIC ||
        hdr->payload_bytes < 52u ||
        (uint64_t)NEZHA_IRIS_FW_HEADER_BYTES + hdr->payload_bytes > nezha_iris_vpu_fw_slot_size) {
        printf("NEZHA IRIS VPU4: firmware slot empty or invalid magic=%#llx len=%u\n",
            (unsigned long long)hdr->magic, hdr->payload_bytes);
        g_core.boot_error = -2;
        iris_lock_leave();
        return -2;
    }
    const uint8_t *fw_elf = nezha_iris_vpu_fw_slot + NEZHA_IRIS_FW_HEADER_BYTES;
    const size_t fw_len = hdr->payload_bytes;
    if (fw_elf[0] != 0x7fu || fw_elf[1] != 'E' || fw_elf[2] != 'L' || fw_elf[3] != 'F') {
        printf("NEZHA IRIS VPU4: firmware payload is not ELF\n");
        g_core.boot_error = -22;
        iris_lock_leave();
        return -22;
    }
    printf("NEZHA IRIS VPU4: validated __neziris ELF payload %zu bytes\n", fw_len);
    iris_lock_leave();

    for (unsigned wait_i = 0; wait_i < 400u && !sm8850_usb_domain_ready(); ++wait_i) {
        IOSleep(50);
    }
    if (!sm8850_usb_domain_ready()) {
        printf("NEZHA IRIS VPU4: timeout waiting for sm8850_usb_domain_ready\n");
        g_core.boot_error = -110;
        return -110;
    }

    iris_lock_enter();
    g_core.boot_stage = 2u;
    g_core.vpu_base = reinterpret_cast<volatile uint8_t *>(ml_io_map(NEZHA_IRIS_VPU_PA, NEZHA_IRIS_VPU_SIZE));
    g_core.vcc_base = reinterpret_cast<volatile uint8_t *>(ml_io_map(NEZHA_IRIS_VIDEO_CC_PA, NEZHA_IRIS_VIDEO_CC_SIZE));
    g_core.gcc_base = reinterpret_cast<volatile uint8_t *>(ml_io_map(NEZHA_IRIS_GCC_PA, NEZHA_IRIS_GCC_SIZE));
    if (!g_core.vpu_base || !g_core.vcc_base || !g_core.gcc_base) {
        printf("NEZHA IRIS VPU4: MMIO map failed\n");
        g_core.boot_error = -12;
        iris_lock_leave();
        return -12;
    }
    g_core.vpu_io = { const_cast<uint8_t *>(g_core.vpu_base), mmio_read32, mmio_write32, mmio_delay_us };
    g_core.vcc_io = { const_cast<uint8_t *>(g_core.vcc_base), mmio_read32, mmio_write32, mmio_delay_us };
    g_core.gcc_io = { const_cast<uint8_t *>(g_core.gcc_base), mmio_read32, mmio_write32, mmio_delay_us };

    g_core.boot_stage = 3u;
    int rc = nezha_iris_videocc_init_static(&g_core.gcc_io, &g_core.vcc_io);
    if (!rc) rc = nezha_iris_videocc_power_on_controller(&g_core.gcc_io, &g_core.vcc_io);
    if (!rc) rc = nezha_iris_videocc_power_on_hardware(&g_core.gcc_io, &g_core.vcc_io, 0u);
    if (rc) {
        printf("NEZHA IRIS VPU4: video_cc/GDSC power-on failed rc=%d step=%u reg=0x%x val=0x%x\n",
            rc, g_nezha_iris_clk_step, g_nezha_iris_clk_reg, g_nezha_iris_clk_val);
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }
    nezha_iris_apply_vpu_presets(&g_core.vpu_io);
    printf("NEZHA IRIS VPU4: clocks, 5 GDSCs & 15 presets enabled\n");

    g_core.boot_stage = 4u;
    rc = nezha_iris_smmu_setup(&g_core.pool);
    if (rc) {
        printf("NEZHA IRIS VPU4: SMMU setup failed rc=%d\n", rc);
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }
    rc = nezha_hfi_iface_init(&g_core.hfi, g_core.pool.uc_va, g_core.pool.uc_iova, g_core.pool.uc_bytes);
    if (rc) {
        printf("NEZHA IRIS VPU4: HFI iface init failed rc=%d\n", rc);
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }
    nezha_iris_smmu_sync_for_device(g_core.pool.uc_iova, g_core.pool.uc_bytes);

    g_core.boot_stage = 5u;
    rc = nezha_iris_pas_load_auth(fw_elf, fw_len, NEZHA_IRIS_PAS_ID,
                                  NEZHA_IRIS_FW_CARVEOUT_PA, NEZHA_IRIS_FW_CARVEOUT_SIZE);
    if (rc) {
        printf("NEZHA IRIS VPU4: PAS auth_and_reset failed rc=%d\n", rc);
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }
    /* Match Xiaomi 17 Ultra msm_video.ko msm_vidc_mem_protect_video_regions_v2:
     * two QCOM_SCM_MP_VIDEO_VAR calls configuring SECURE_NONPIXEL (type 1) and NON_SECURE (type 5). */
    int mp_rc1 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONPXL, 0u,
                                              NEZHA_IRIS_CP_NONPXL_START, NEZHA_IRIS_CP_NONPXL_SIZE);
    int mp_rc2 = nezha_iris_mem_protect_video(NEZHA_IRIS_CP_V2_TYPE_NONSEC, 0u,
                                              NEZHA_IRIS_CP_NONSEC_START, NEZHA_IRIS_CP_NONSEC_SIZE);
    printf("NEZHA IRIS VPU4: PAS 9 auth OK, mem_protect_v2 rc=%d/%d\n", mp_rc1, mp_rc2);

    g_core.boot_stage = 6u;
    mmio_write32(const_cast<uint8_t *>(g_core.vpu_base), IRIS_WRAPPER_INTR_MASK_REG, 0xFFFFFFFFu);
    printf("NEZHA IRIS VPU4: polling mode (WRAPPER_INTR_MASK=0xFFFFFFFF, SPI %u unattached)\n", NEZHA_IRIS_GIC_SPI);

    uint32_t ctrl_status = 0u;
    rc = nezha_iris_boot_firmware_regs(&g_core.vpu_io,
                                       g_core.pool.uc_iova, g_core.pool.uc_bytes,
                                       g_core.pool.uc_iova, g_core.hfi.sfr_iova,
                                       &ctrl_status);
    if (rc) {
        uint64_t far = 0;
        uint32_t fsr = nezha_iris_smmu_fault_status(&far);
        printf("NEZHA IRIS VPU4: boot_firmware_regs failed rc=%d ctrl_status=%#x smmu_fsr=%#x far=%#llx\n",
            rc, ctrl_status, fsr, (unsigned long long)far);
        /* Immediately halt Xtensa via PAS 9 shutdown and quiesce Bank 11 so a fault storm
         * never contends on the shared Apps SMMU or slows UFS boot blocks. */
        (void)nezha_iris_pas_shutdown(NEZHA_IRIS_PAS_ID);
        nezha_iris_smmu_quiesce();
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }
    printf("NEZHA IRIS VPU4: firmware booted ctrl_status=%#x\n", ctrl_status);

    g_core.boot_stage = 7u;
    uint32_t init_len = nezha_hfi_build_sys_init(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt));
    rc = hfi_send_pkt(init_len);
    if (rc) {
        printf("NEZHA IRIS VPU4: HFI_CMD_INIT send failed rc=%d\n", rc);
        g_core.boot_error = rc;
        iris_lock_leave();
        return rc;
    }

    uint64_t deadline = now_ms() + 3000ULL;
    while (!g_core.sys_init_ack && now_ms() < deadline) {
        hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);
        if (!g_core.sys_init_ack) IOSleep(5);
    }
    if (!g_core.sys_init_ack) {
        uint64_t far = 0;
        uint32_t fsr = nezha_iris_smmu_fault_status(&far);
        printf("NEZHA IRIS VPU4: HFI_CMD_INIT timeout irq=%llu smmu_fsr=%#x far=%#llx\n",
            (unsigned long long)g_core.irq_count, fsr, (unsigned long long)far);
        (void)nezha_iris_pas_shutdown(NEZHA_IRIS_PAS_ID);
        nezha_iris_smmu_quiesce();
        g_core.boot_error = -110;
        iris_lock_leave();
        return -110;
    }

    uint32_t ver_len = nezha_hfi_build_image_version(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt));
    (void)hfi_send_pkt(ver_len);
    deadline = now_ms() + 1000ULL;
    while (strcmp(g_core.fw_version, "uninitialized") == 0 && now_ms() < deadline) {
        hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);
        if (strcmp(g_core.fw_version, "uninitialized") == 0) IOSleep(5);
    }

    g_core.boot_stage = 8u;
    g_core.boot_error = 0;
    g_core.ready = true;
    printf("NEZHA IRIS VPU4: READY version=%s ctrl=%#x irq=%llu codecs=AVC|HEVC|VP9|AV1\n",
        g_core.fw_version, ctrl_status, (unsigned long long)g_core.irq_count);
    iris_lock_leave();
    return 0;
}

extern "C" void nezha_iris_core_get_info(struct nezha_iris_info *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    iris_lock_enter();
    out->abi_version = NEZHA_IRIS_ABI_VERSION;
    out->ready = g_core.ready ? 1u : 0u;
    out->boot_stage = g_core.boot_stage;
    out->boot_error = g_core.boot_error;
    out->codecs_mask = g_core.ready ?
        (NEZHA_IRIS_CODEC_MASK_AVC | NEZHA_IRIS_CODEC_MASK_HEVC |
         NEZHA_IRIS_CODEC_MASK_VP9 | NEZHA_IRIS_CODEC_MASK_AV1) : 0u;
    out->max_width = 4096u;
    out->max_height = 2160u;
    out->active_sessions = g_core.session.active ? 1u : 0u;
    out->frames_decoded = g_core.frames_decoded;
    out->irq_count = g_core.irq_count;
    strlcpy(out->fw_version, g_core.fw_version, sizeof(out->fw_version));
    iris_lock_leave();
}

extern "C" int nezha_iris_core_session_open(struct nezha_iris_session_open *req)
{
    if (!req) return -22;
    uint32_t codec_hfi = abi_to_hfi_codec(req->codec);
    if (!codec_hfi) { req->status = -22; return -22; }

    iris_lock_enter();
    if (!g_core.ready) { req->status = -19; iris_lock_leave(); return -19; }
    if (g_core.session.active) { req->status = -16; iris_lock_leave(); return -16; }

    IrisSession &s = g_core.session;
    memset(&s, 0, sizeof(s));
    s.active = true;
    s.owner_pid = proc_selfpid();
    s.handle = ++g_core.next_handle;
    if (s.handle == 0u) s.handle = ++g_core.next_handle;
    s.session_id = s.handle;
    s.codec_abi = req->codec;
    s.codec_hfi = codec_hfi;
    s.width = req->width ? req->width : 1920u;
    s.height = req->height ? req->height : 1080u;
    s.crop_w = s.width;
    s.crop_h = s.height;
    s.stride_y = nezha_iris_calc_nv12_stride(s.width);
    s.scanlines_y = nezha_iris_calc_nv12_scanlines(s.height);
    s.frame_bytes = nezha_iris_calc_nv12_size(s.width, s.height);

    uint32_t n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        0u, HFI_CMD_OPEN, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_NONE, HFI_PAYLOAD_U32, &s.session_id, sizeof(s.session_id));
    int rc = hfi_send_pkt(n);
    bool open_ack = false;
    if (!rc) {
        uint64_t dl = now_ms() + 1500ULL;
        while (!open_ack && !s.session_error && now_ms() < dl) {
            hfi_drain_messages(&open_ack, nullptr, nullptr, nullptr);
            if (!open_ack) IOSleep(2);
        }
    }
    if (rc || !open_ack || s.session_error) {
        printf("NEZHA IRIS VPU4: HFI_CMD_OPEN failed rc=%d ack=%u err=%#x\n",
            rc, (unsigned)open_ack, s.last_hfi_error);
        s.active = false;
        req->status = -5;
        iris_lock_leave();
        return -5;
    }

    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_CODEC, HFI_HOST_FLAGS_NONE, HFI_PORT_NONE,
        HFI_PAYLOAD_U32_ENUM, &s.codec_hfi, sizeof(s.codec_hfi));
    (void)hfi_send_pkt(n);

    uint32_t stage_val = 2u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_STAGE, HFI_HOST_FLAGS_NONE, HFI_PORT_NONE,
        HFI_PAYLOAD_U32, &stage_val, sizeof(stage_val));
    (void)hfi_send_pkt(n);

    uint32_t pipe_val = 4u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_PIPE, HFI_HOST_FLAGS_NONE, HFI_PORT_NONE,
        HFI_PAYLOAD_U32, &pipe_val, sizeof(pipe_val));
    (void)hfi_send_pkt(n);

    uint32_t def_hdr = 0u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_DEC_DEFAULT_HEADER, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &def_hdr, sizeof(def_hdr));
    (void)hfi_send_pkt(n);

    /* Match proven SM8750/SM8850 EldenIris24B156:4183-4187: emit DEC_START_RAP=1 and
     * DECODE_ORDER_OUTPUT=1 on PORT_BITSTREAM before START so VideoToolbox H.264/HEVC
     * preroll receives frame #1 immediately instead of stalling on min_out=7 DPB reorder. */
    uint32_t start_rap = 1u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_DEC_START_RAP, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &start_rap, sizeof(start_rap));
    (void)hfi_send_pkt(n);

    uint32_t dec_order = 1u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_DECODE_ORDER_OUTPUT, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &dec_order, sizeof(dec_order));
    (void)hfi_send_pkt(n);

    uint32_t host_max_cnt = 64u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_BUFFER_HOST_MAX_COUNT, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &host_max_cnt, sizeof(host_max_cnt));
    (void)hfi_send_pkt(n);

    uint32_t codec_align = (s.codec_hfi == HFI_CODEC_DECODE_HEVC) ? 32u : 16u;
    uint32_t aligned_w = (s.width + codec_align - 1u) & ~(codec_align - 1u);
    uint32_t aligned_h = (s.height + codec_align - 1u) & ~(codec_align - 1u);
    uint32_t res_packed = ((aligned_w & 0xffffu) << 16) | (aligned_h & 0xffffu);
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_BITSTREAM_RESOLUTION, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &res_packed, sizeof(res_packed));
    (void)hfi_send_pkt(n);

    uint32_t crop_offsets[2] = { 0u, (((aligned_w - s.width) & 0xffffu) << 16) | ((aligned_h - s.height) & 0xffffu) };
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_CROP_OFFSETS, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_64_PACKED, crop_offsets, sizeof(crop_offsets));
    (void)hfi_send_pkt(n);

    uint32_t bit_depth = 0x00080008u; /* BIT_DEPTH_8 */
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_LUMA_CHROMA_BIT_DEPTH, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &bit_depth, sizeof(bit_depth));
    (void)hfi_send_pkt(n);

    uint32_t coded_frames = HFI_BITMASK_FRAME_MBS_ONLY_FLAG;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_CODED_FRAMES, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &coded_frames, sizeof(coded_frames));
    (void)hfi_send_pkt(n);

    uint32_t min_out = 4u;
    n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
        HFI_PAYLOAD_U32, &min_out, sizeof(min_out));
    (void)hfi_send_pkt(n);

    n = nezha_hfi_build_subscribe_psc(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, s.codec_hfi);
    (void)hfi_send_pkt(n);

    {
        const uint32_t persist_sz = (s.codec_hfi == HFI_CODEC_DECODE_AV1) ? 0x00400000u : 0x00200000u;
        const uint32_t non_comv_sz = 0x00200000u;
        uint32_t int_cur = g_core.pool.internal_iova;
        uint32_t int_end = g_core.pool.internal_iova + g_core.pool.internal_bytes;
        uint32_t bin_sz = nezha_iris_calc_bin_size(s.codec_hfi, s.width, s.height);
        uint32_t line_sz = nezha_iris_calc_line_size(s.codec_hfi, s.width, s.height);

        (void)nezha_iris_smmu_zero(g_core.pool.internal_iova, persist_sz);
        if (int_cur + persist_sz <= int_end) {
            (void)queue_internal_buffer(s.session_id, HFI_BUFFER_PERSIST, 0u, int_cur, persist_sz);
            int_cur += persist_sz;
        }
        if (int_cur + bin_sz <= int_end) {
            (void)queue_internal_buffer(s.session_id, HFI_BUFFER_BIN, 0u, int_cur, bin_sz);
            int_cur += bin_sz;
        }
        if (int_cur + line_sz <= int_end) {
            (void)queue_internal_buffer(s.session_id, HFI_BUFFER_LINE, 0u, int_cur, line_sz);
            int_cur += line_sz;
        }
        uint32_t num_comv = 16u;
        uint32_t comv_sz = 0u;
        if (s.codec_hfi != HFI_CODEC_DECODE_VP9) {
            uint32_t avail_for_comv = (int_end > int_cur + non_comv_sz) ? (int_end - int_cur - non_comv_sz) : 0u;
            while (num_comv > 4u && nezha_iris_calc_comv_size(s.codec_hfi, s.width, s.height, num_comv) > avail_for_comv) {
                num_comv >>= 1;
            }
            comv_sz = nezha_iris_calc_comv_size(s.codec_hfi, s.width, s.height, num_comv);
            if (int_cur + comv_sz <= int_end) {
                n = nezha_hfi_build_session_prop(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
                    s.session_id, HFI_PROP_COMV_BUFFER_COUNT, HFI_HOST_FLAGS_NONE, HFI_PORT_BITSTREAM,
                    HFI_PAYLOAD_U32, &num_comv, sizeof(num_comv));
                (void)hfi_send_pkt(n);
                (void)queue_internal_buffer(s.session_id, HFI_BUFFER_COMV, 0u, int_cur, comv_sz);
                int_cur += comv_sz;
            }
        }
        if (s.codec_hfi != HFI_CODEC_DECODE_AV1 && int_cur + non_comv_sz <= int_end) {
            (void)queue_internal_buffer(s.session_id, HFI_BUFFER_NON_COMV, 0u, int_cur, non_comv_sz);
            int_cur += non_comv_sz;
        }
        if (s.handle == 1u) {
            printf("NEZHA IRIS VPU4: s1 bufs p=%#x b=%#x l=%#x c=%#x(n=%u) nc=%#x used=%#x/%#x pkt_seq=%u\n",
                   persist_sz, bin_sz, line_sz, comv_sz, num_comv, non_comv_sz,
                   int_cur - g_core.pool.internal_iova, g_core.pool.internal_bytes, g_core.hfi.packet_seq);
        }
    }

    n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_START, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_BITSTREAM, HFI_PAYLOAD_NONE, nullptr, 0u);
    (void)hfi_send_pkt(n);
    IOSleep(2);
    hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);

    req->handle = s.handle;
    req->stride_y = s.stride_y;
    req->scanlines_y = s.scanlines_y;
    req->status = 0;
    printf("NEZHA IRIS VPU4: session %u opened codec=%u %ux%u\n",
        s.handle, s.codec_abi, s.width, s.height);
    iris_lock_leave();
    return 0;
}

extern "C" int nezha_iris_core_session_decode(struct nezha_iris_decode_req *req)
{
    if (!req) return -22;

    iris_lock_enter();
    if (!g_core.ready) { req->out_status = NEZHA_IRIS_STATUS_NOT_READY; iris_lock_leave(); return -19; }
    IrisSession &s = g_core.session;
    if (!s.active || s.handle != req->handle) {
        req->out_status = NEZHA_IRIS_STATUS_ERROR;
        iris_lock_leave();
        return -22;
    }

    uint32_t bs_slot_cap = g_core.pool.bitstream_bytes / MaxInputSlots;
    if (req->src_len > bs_slot_cap) {
        req->out_status = NEZHA_IRIS_STATUS_ERROR;
        iris_lock_leave();
        return -28;
    }

    uint32_t timeout_ms = req->timeout_ms ? req->timeout_ms : 2000u;
    if (timeout_ms > 5000u) timeout_ms = 5000u;
    uint64_t deadline = now_ms() + timeout_ms;

    uint32_t submitted_slot = MaxInputSlots;
    if (req->src_len > 0u) {
        /* Find a free bitstream slot (never overwrite a slot still owned by firmware!). */
        while (submitted_slot >= MaxInputSlots) {
            hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);
            if (s.psc_pending) {
                int prc = configure_output_and_resume_psc(s);
                if (prc != 0) { req->out_status = NEZHA_IRIS_STATUS_ERROR; req->hfi_error = prc; iris_lock_leave(); return prc; }
            }
            if (s.opsc_pending) {
                int orc = handle_opsc(s);
                if (orc != 0) { req->out_status = NEZHA_IRIS_STATUS_ERROR; req->hfi_error = orc; iris_lock_leave(); return orc; }
            }
            if (s.session_error) {
                req->out_status = NEZHA_IRIS_STATUS_ERROR;
                req->hfi_error = (int32_t)s.last_hfi_error;
                iris_lock_leave();
                return -5;
            }
            for (uint32_t k = 0; k < MaxInputSlots; ++k) {
                uint32_t cand = (s.next_in_slot + k) % MaxInputSlots;
                if (!s.in_in_fw[cand]) {
                    submitted_slot = cand;
                    s.next_in_slot = (cand + 1u) % MaxInputSlots;
                    break;
                }
            }
            if (submitted_slot >= MaxInputSlots) {
                if (now_ms() >= deadline) {
                    req->out_status = NEZHA_IRIS_STATUS_ERROR;
                    req->hfi_error = -110;
                    iris_lock_leave();
                    return -110;
                }
                IOSleep(1);
            }
        }

        uint32_t slot_iova = g_core.pool.bitstream_iova + submitted_slot * bs_slot_cap;
        int cerr = nezha_iris_smmu_copy_from_user(slot_iova, req->src_addr, req->src_len);
        if (cerr) { req->out_status = NEZHA_IRIS_STATUS_ERROR; iris_lock_leave(); return -cerr; }
        nezha_iris_smmu_sync_for_device(slot_iova, req->src_len);

        struct nezha_hfi_buffer hb{};
        hb.type = HFI_BUFFER_BITSTREAM; hb.index = submitted_slot;
        hb.base_address = slot_iova;
        hb.buffer_size = bs_slot_cap; hb.data_size = req->src_len;
        hb.timestamp = req->pts;
        hb.flags = HFI_BUF_HOST_FLAGS_CB_NON_SECURE;
        if (req->flags & NEZHA_IRIS_DECODE_FLAG_CONFIG) hb.flags |= HFI_BUF_HOST_FLAG_CODEC_CONFIG;
        s.in_in_fw[submitted_slot] = true;
        uint32_t n = nezha_hfi_build_buffer_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
                                                s.session_id, HFI_PORT_BITSTREAM, &hb);
        if (hfi_send_pkt(n)) {
            s.in_in_fw[submitted_slot] = false;
            req->out_status = NEZHA_IRIS_STATUS_ERROR;
            iris_lock_leave();
            return -5;
        }
    }

    bool flush_out_only = (req->src_len == 0u) && ((req->flags & NEZHA_IRIS_DECODE_FLAG_FLUSH_OUT) != 0u);
    if (flush_out_only && req->timeout_ms > 0u && req->timeout_ms < timeout_ms) {
        deadline = now_ms() + req->timeout_ms;
    }
    bool input_done_at_once = (submitted_slot >= MaxInputSlots);
    uint64_t input_done_grace = flush_out_only ? deadline : 0ULL;

    while (now_ms() < deadline) {
        hfi_drain_messages(nullptr, nullptr, nullptr, nullptr);

        if (s.psc_pending) {
            int prc = configure_output_and_resume_psc(s);
            if (prc != 0) {
                req->out_status = NEZHA_IRIS_STATUS_ERROR;
                req->hfi_error = prc;
                iris_lock_leave();
                return prc;
            }
            continue;
        }
        if (s.opsc_pending) {
            int orc = handle_opsc(s);
            if (orc != 0) {
                req->out_status = NEZHA_IRIS_STATUS_ERROR;
                req->hfi_error = orc;
                iris_lock_leave();
                return orc;
            }
            continue;
        }
        if (s.session_error) {
            req->out_status = NEZHA_IRIS_STATUS_ERROR;
            req->hfi_error = (int32_t)s.last_hfi_error;
            iris_lock_leave();
            return -5;
        }
        if (s.ready_count > 0u) {
            QueuedOutputFrame qf;
            if (session_pop_ready(s, &qf)) {
                if (qf.data_size > 0u && qf.index < s.out_slot_count) {
                    int cp_rc = copy_nv12_to_user(s, s.out_iova[qf.index], qf.data_offset, *req);
                    if (g_core.frames_decoded == 0ULL && cp_rc == 0) {
                        const uint8_t *yv = static_cast<const uint8_t *>(
                            nezha_iris_smmu_va(s.out_iova[qf.index] + qf.data_offset, 16u));
                        printf("NEZHA IRIS VPU4: first frame ok sz=%u off=%u stride=%u/%u dst=%u/%u y=%02x%02x%02x%02x\n",
                            qf.data_size, qf.data_offset, s.stride_y, s.scanlines_y,
                            req->dst_y_stride, req->dst_uv_stride,
                            yv ? yv[0] : 0u, yv ? yv[1] : 0u, yv ? yv[2] : 0u, yv ? yv[3] : 0u);
                    }
                    (void)queue_output_slot(s, qf.index);
                    if (cp_rc != 0) {
                        printf("NEZHA IRIS VPU4: copy_nv12_to_user failed rc=%d vis=%ux%u dst=%u/%u(%u/%u)\n",
                            cp_rc, s.crop_w ? s.crop_w : s.width, s.crop_h ? s.crop_h : s.height,
                            req->dst_y_stride, req->dst_uv_stride, req->dst_y_size, req->dst_uv_size);
                        req->out_status = NEZHA_IRIS_STATUS_ERROR;
                        req->hfi_error = cp_rc;
                        iris_lock_leave();
                        return cp_rc;
                    }
                    g_core.frames_decoded++;
                    if (g_core.frames_decoded <= 8ULL || g_core.frames_decoded == 15ULL ||
                        g_core.frames_decoded == 30ULL || (g_core.frames_decoded % 120ULL) == 0ULL) {
                        printf("NEZHA IRIS VPU4: decoded frame #%llu %ux%u in_pts=%llu out_pts=%llu rdy=%u slot=%u\n",
                            (unsigned long long)g_core.frames_decoded, s.crop_w ? s.crop_w : s.width,
                            s.crop_h ? s.crop_h : s.height, (unsigned long long)req->pts,
                            (unsigned long long)qf.timestamp, s.ready_count, qf.index);
                    }
                    req->out_status = NEZHA_IRIS_STATUS_OK;
                    req->out_width = s.crop_w ? s.crop_w : s.width;
                    req->out_height = s.crop_h ? s.crop_h : s.height;
                    req->out_crop_x = s.crop_x; req->out_crop_y = s.crop_y;
                    req->out_flags = qf.flags | (s.ready_count > 0u ? 0x80000000u : 0u);
                    req->out_pts = qf.timestamp;
                    req->hfi_error = 0;
                    iris_lock_leave();
                    return 0;
                }
                if (qf.index < s.out_slot_count) (void)queue_output_slot(s, qf.index);
                if (qf.flags & HFI_BUF_FW_FLAG_LAST) {
                    req->out_status = NEZHA_IRIS_STATUS_EOS;
                    iris_lock_leave();
                    return 0;
                }
            }
        }

        bool slot_done = (submitted_slot >= MaxInputSlots) || !s.in_in_fw[submitted_slot];
        if (slot_done && !input_done_at_once) {
            input_done_at_once = true;
            /* Give first IDR frame after PSC 80ms (matching EldenIris24B156 drainGraceDeadline)
             * so H.264 852x480 never prematurely returns need_more_input at 11ms. */
            const uint64_t grace_ms = !s.output_started ? 40ULL : (g_core.frames_decoded == 0ULL ? 80ULL : 20ULL);
            input_done_grace = now_ms() + grace_ms;
        }
        if (input_done_at_once && input_done_grace && now_ms() >= input_done_grace) {
            static uint32_t s_nmi_logs = 0u;
            if (!flush_out_only && s_nmi_logs < 6u) {
                s_nmi_logs++;
                printf("NEZHA IRIS VPU4: need_more_input #%u pts=%llu decoded=%llu\n",
                    s_nmi_logs, (unsigned long long)req->pts, (unsigned long long)g_core.frames_decoded);
            }
            req->out_status = NEZHA_IRIS_STATUS_NEED_MORE_INPUT;
            req->out_width = s.crop_w ? s.crop_w : s.width;
            req->out_height = s.crop_h ? s.crop_h : s.height;
            req->hfi_error = 0;
            iris_lock_leave();
            return 0;
        }
        IOSleep(1);
    }

    uint32_t in_mask = 0u, out_mask = 0u;
    for (uint32_t i = 0; i < MaxInputSlots; ++i) if (s.in_in_fw[i]) in_mask |= (1u << i);
    for (uint32_t i = 0; i < s.out_slot_count && i < 32u; ++i) if (s.out_in_fw[i]) out_mask |= (1u << i);
    if (!flush_out_only) {
        static uint32_t s_to_logs = 0u;
        if (s_to_logs < 8u) {
            s_to_logs++;
            printf("NEZHA IRIS VPU4: s%u timeout in_mask=%#x out_st=%u dpb=%u out_mask=%#x rdy=%u opsc=%u last=%#x/p%u/f%#x\n",
                s.handle, in_mask, (unsigned)s.output_started, (unsigned)s.dpb_queued,
                out_mask, s.ready_count, s.opsc_count,
                s.last_pkt_type, s.last_pkt_port, s.last_pkt_flags);
        }
    }
    bool still_busy = (submitted_slot < MaxInputSlots) && s.in_in_fw[submitted_slot];
    req->out_status = still_busy ? NEZHA_IRIS_STATUS_ERROR : NEZHA_IRIS_STATUS_NEED_MORE_INPUT;
    req->hfi_error = still_busy ? -110 : 0;
    iris_lock_leave();
    return still_busy ? -110 : 0;
}

extern "C" int nezha_iris_core_session_flush(struct nezha_iris_session_ctl *req)
{
    if (!req) return -22;
    iris_lock_enter();
    IrisSession &s = g_core.session;
    if (!g_core.ready || !s.active || s.handle != req->handle) {
        req->status = -22; iris_lock_leave(); return -22;
    }
    uint32_t n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_DRAIN, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_BITSTREAM, HFI_PAYLOAD_NONE, nullptr, 0u);
    (void)hfi_send_pkt(n);

    bool drain_done = false;
    uint64_t dl = now_ms() + 500ULL;
    while (!drain_done && now_ms() < dl) {
        hfi_drain_messages(nullptr, nullptr, nullptr, &drain_done);
        if (!drain_done) IOSleep(2);
    }
    uint32_t resume_reason = HFI_CMD_DRAIN;
    n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_RESUME, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_BITSTREAM, HFI_PAYLOAD_U32, &resume_reason, sizeof(resume_reason));
    (void)hfi_send_pkt(n);
    /* Preserve drained frames in s.ready_queue so finishDelayedFrames() FLUSH_OUT can emit them! */
    for (uint32_t i = 0; i < MaxInputSlots; ++i) s.in_in_fw[i] = false;
    req->status = 0;
    iris_lock_leave();
    return 0;
}

extern "C" int nezha_iris_core_session_close(struct nezha_iris_session_ctl *req)
{
    if (!req) return -22;
    iris_lock_enter();
    IrisSession &s = g_core.session;
    if (!s.active || (req->handle && s.handle != req->handle)) {
        req->status = 0; iris_lock_leave(); return 0;
    }

    uint32_t n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_STOP, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
        HFI_PORT_BITSTREAM, HFI_PAYLOAD_NONE, nullptr, 0u);
    (void)hfi_send_pkt(n);
    if (s.output_started) {
        n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
            s.session_id, HFI_CMD_STOP, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
            HFI_PORT_RAW, HFI_PAYLOAD_NONE, nullptr, 0u);
        (void)hfi_send_pkt(n);
    }
    n = nezha_hfi_build_session_cmd(&g_core.hfi, g_core.cmd_pkt, sizeof(g_core.cmd_pkt),
        s.session_id, HFI_CMD_CLOSE, HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED |
        HFI_HOST_FLAGS_NON_DISCARDABLE, HFI_PORT_NONE, HFI_PAYLOAD_NONE, nullptr, 0u);
    (void)hfi_send_pkt(n);

    bool close_ack = false;
    uint64_t dl = now_ms() + 500ULL;
    while (!close_ack && now_ms() < dl) {
        hfi_drain_messages(nullptr, &close_ack, nullptr, nullptr);
        if (!close_ack) IOSleep(2);
    }
    printf("NEZHA IRIS VPU4: session %u closed ack=%u\n", s.handle, (unsigned)close_ack);
    memset(&s, 0, sizeof(s));
    req->status = 0;
    iris_lock_leave();
    return 0;
}

extern "C" void nezha_iris_core_close_all_for_owner(void)
{
    struct nezha_iris_session_ctl ctl{};
    (void)nezha_iris_core_session_close(&ctl);
}

extern "C" void nezha_iris_core_on_proc_close(int pid)
{
    if (pid <= 0 || !g_core.ready) return;
    iris_lock_enter();
    bool match = g_core.session.active && g_core.session.owner_pid == pid;
    uint32_t handle = g_core.session.handle;
    iris_lock_leave();
    if (match) {
        struct nezha_iris_session_ctl ctl{};
        ctl.handle = handle;
        (void)nezha_iris_core_session_close(&ctl);
    }
}
