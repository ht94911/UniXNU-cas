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
    mmio_write32(const_cast<uint8_t *>(g_core.vpu_base), IRIS_WRAPPER_INTR_MASK_REG, 0xFFFFFFFFu);
    printf("NEZHA IRIS VPU4: polling mode (WRAPPER_INTR_MASK=0xFFFFFFFF, SPI %u unattached)\n", NEZHA_IRIS_GIC_SPI);
        NEZHA_IRIS_GIC_SPI, (unsigned)irq_ret, g_core.irq_readback);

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

    bool input_done_at_once = (submitted_slot >= MaxInputSlots);
    uint64_t input_done_grace = 0ULL;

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
                    if (g_core.frames_decoded <= 5ULL || g_core.frames_decoded == 10ULL ||
                        g_core.frames_decoded == 30ULL || (g_core.frames_decoded % 120ULL) == 0ULL) {
                        printf("NEZHA IRIS VPU4: decoded frame #%llu %ux%u rdy=%u slot=%u\n",
                            (unsigned long long)g_core.frames_decoded, s.crop_w ? s.crop_w : s.width,
                            s.crop_h ? s.crop_h : s.height, s.ready_count, qf.index);
                    }
                    req->out_status = NEZHA_IRIS_STATUS_OK;
                    req->out_width = s.crop_w ? s.crop_w : s.width;
                    req->out_height = s.crop_h ? s.crop_h : s.height;
                    req->out_crop_x = s.crop_x; req->out_crop_y = s.crop_y;
                    req->out_flags = qf.flags; req->out_pts = qf.timestamp;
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
            input_done_grace = now_ms() + (s.output_started ? 8ULL : 40ULL);
        }
        if (input_done_at_once && input_done_grace && now_ms() >= input_done_grace) {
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
    {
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
    s.ready_head = s.ready_tail = s.ready_count = 0u;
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
