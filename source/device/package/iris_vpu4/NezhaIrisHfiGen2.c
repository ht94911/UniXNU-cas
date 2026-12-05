/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Qualcomm Iris VPU 4.0 HFI Gen2 queue + system & decoder session protocol. */
#include "NezhaIrisHfiGen2.h"
#include <string.h>

static uint32_t align_up_u32(uint32_t v, uint32_t a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

static void mem_barrier(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

int nezha_hfi_iface_init(struct nezha_hfi_iface *iface, void *uc_va, uint32_t uc_iova, uint32_t uc_size)
{
    uint32_t qtbl_bytes;
    uint32_t q_offset;
    uint32_t i;

    if (!iface || !uc_va || (uc_iova & 0xfffu) != 0u || uc_size < 0x100000u) {
        return -22;
    }
    memset(iface, 0, sizeof(*iface));
    memset(uc_va, 0, align_up_u32(sizeof(struct nezha_hfi_queue_table_header) +
                                  NEZHA_HFI_NUM_QUEUES * sizeof(struct nezha_hfi_queue_header) +
                                  NEZHA_HFI_NUM_QUEUES * NEZHA_HFI_QUEUE_BYTES +
                                  NEZHA_HFI_SFR_BYTES, 4096u));

    iface->uc_va = uc_va;
    iface->uc_iova = uc_iova;
    iface->uc_size = uc_size;

    qtbl_bytes = (uint32_t)sizeof(struct nezha_hfi_queue_table_header) +
                 NEZHA_HFI_NUM_QUEUES * (uint32_t)sizeof(struct nezha_hfi_queue_header);
    q_offset = align_up_u32(qtbl_bytes, 4096u);

    iface->qtbl = (struct nezha_hfi_queue_table_header *)uc_va;
    iface->qtbl->version = 0u;
    iface->qtbl->size = qtbl_bytes;
    iface->qtbl->qhdr0_offset = (uint32_t)sizeof(struct nezha_hfi_queue_table_header);
    iface->qtbl->qhdr_size = (uint32_t)sizeof(struct nezha_hfi_queue_header);
    iface->qtbl->num_q = NEZHA_HFI_NUM_QUEUES;
    iface->qtbl->num_active_q = NEZHA_HFI_NUM_QUEUES;
    iface->qtbl->device_addr = 0xdeadbeefu;
    memcpy(iface->qtbl->name, "iris-vpu4-hfi", 14u);

    for (i = 0; i < NEZHA_HFI_NUM_QUEUES; ++i) {
        uint8_t *qhdr_ptr = (uint8_t *)uc_va + sizeof(struct nezha_hfi_queue_table_header) +
                            i * sizeof(struct nezha_hfi_queue_header);
        uint32_t buf_off = q_offset + i * NEZHA_HFI_QUEUE_BYTES;
        struct nezha_hfi_queue_header *qh = (struct nezha_hfi_queue_header *)qhdr_ptr;

        iface->qhdr[i] = qh;
        iface->qbuf[i] = (uint8_t *)uc_va + buf_off;

        qh->status = HFI_QUEUE_STATUS_ENABLED;
        qh->start_addr = uc_iova + buf_off;
        qh->type = (i & HFI_QUEUE_ID_MASK) | (i << HFI_QUEUE_TYPE_SHIFT);
        qh->q_size = NEZHA_HFI_QUEUE_BYTES >> 2;  /* in 32-bit dwords */
        qh->pkt_size = 0u;                        /* variable-size HFI Gen2 packets */
        qh->pkt_drop_cnt = 0u;
        qh->rx_wm = 1u;
        qh->tx_wm = 1u;
        qh->rx_req = 1u;
        qh->tx_req = 0u;
        qh->rx_irq_status = 0u;
        qh->tx_irq_status = 0u;
        qh->read_idx = 0u;
        qh->write_idx = 0u;
    }

    {
        uint32_t sfr_off = q_offset + NEZHA_HFI_NUM_QUEUES * NEZHA_HFI_QUEUE_BYTES;
        iface->sfr_iova = uc_iova + sfr_off;
        iface->sfr = (struct nezha_hfi_sfr *)((uint8_t *)uc_va + sfr_off);
        iface->sfr->buf_size = NEZHA_HFI_SFR_BYTES;
    }
    mem_barrier();
    return 0;
}

int nezha_hfi_queue_write(struct nezha_hfi_iface *iface, uint32_t qidx, const void *pkt, uint32_t bytes)
{
    struct nezha_hfi_queue_header *qh;
    uint32_t dwords, q_dwords, ridx, widx, free_dwords, tail_dwords;
    uint32_t *ring;

    if (!iface || qidx >= NEZHA_HFI_NUM_QUEUES || !pkt || bytes == 0u || (bytes & 3u) != 0u) {
        return -22;
    }
    qh = iface->qhdr[qidx];
    q_dwords = qh->q_size;
    dwords = bytes >> 2;
    if (dwords >= q_dwords) {
        return -28;
    }

    ridx = qh->read_idx;
    widx = qh->write_idx;
    if (ridx >= q_dwords || widx >= q_dwords) {
        return -5;
    }

    if (widx >= ridx) {
        free_dwords = q_dwords - (widx - ridx);
    } else {
        free_dwords = ridx - widx;
    }
    if (free_dwords <= dwords) {
        return -11; /* EAGAIN */
    }

    ring = (uint32_t *)iface->qbuf[qidx];
    tail_dwords = q_dwords - widx;
    if (dwords <= tail_dwords) {
        memcpy(&ring[widx], pkt, bytes);
        widx += dwords;
        if (widx == q_dwords) {
            widx = 0u;
        }
    } else {
        uint32_t first_bytes = tail_dwords << 2;
        memcpy(&ring[widx], pkt, first_bytes);
        memcpy(&ring[0], (const uint8_t *)pkt + first_bytes, bytes - first_bytes);
        widx = dwords - tail_dwords;
    }

    mem_barrier();
    qh->write_idx = widx;
    mem_barrier();
    return 0;
}

int nezha_hfi_queue_read(struct nezha_hfi_iface *iface, uint32_t qidx, void *dst, uint32_t dst_cap, uint32_t *out_bytes)
{
    struct nezha_hfi_queue_header *qh;
    uint32_t q_dwords, ridx, widx, avail_dwords, pkt_bytes, pkt_dwords, tail_dwords;
    const uint32_t *ring;

    if (!iface || qidx >= NEZHA_HFI_NUM_QUEUES || !dst || dst_cap < sizeof(struct nezha_hfi_header)) {
        return -22;
    }
    qh = iface->qhdr[qidx];
    q_dwords = qh->q_size;
    mem_barrier();
    ridx = qh->read_idx;
    widx = qh->write_idx;
    if (ridx == widx) {
        if (out_bytes) {
            *out_bytes = 0u;
        }
        return -11; /* empty */
    }
    if (ridx >= q_dwords || widx >= q_dwords) {
        return -5;
    }

    if (widx >= ridx) {
        avail_dwords = widx - ridx;
    } else {
        avail_dwords = q_dwords - ridx + widx;
    }

    ring = (const uint32_t *)iface->qbuf[qidx];
    pkt_bytes = ring[ridx]; /* First dword of nezha_hfi_header is total size in bytes */
    if (pkt_bytes < sizeof(struct nezha_hfi_header) || (pkt_bytes & 3u) != 0u) {
        return -71; /* EPROTO */
    }
    pkt_dwords = pkt_bytes >> 2;
    if (pkt_dwords > avail_dwords) {
        return -11; /* partial write in flight */
    }
    if (pkt_bytes > dst_cap) {
        return -28;
    }

    tail_dwords = q_dwords - ridx;
    if (pkt_dwords <= tail_dwords) {
        memcpy(dst, &ring[ridx], pkt_bytes);
        ridx += pkt_dwords;
        if (ridx == q_dwords) {
            ridx = 0u;
        }
    } else {
        uint32_t first_bytes = tail_dwords << 2;
        memcpy(dst, &ring[ridx], first_bytes);
        memcpy((uint8_t *)dst + first_bytes, &ring[0], pkt_bytes - first_bytes);
        ridx = pkt_dwords - tail_dwords;
    }

    mem_barrier();
    qh->read_idx = ridx;
    mem_barrier();
    if (out_bytes) {
        *out_bytes = pkt_bytes;
    }
    return 0;
}

static uint32_t hfi_header_begin(struct nezha_hfi_iface *iface, void *buf, uint32_t cap, uint32_t session_id)
{
    struct nezha_hfi_header *hdr;
    if (!iface || !buf || cap < sizeof(*hdr)) {
        return 0u;
    }
    hdr = (struct nezha_hfi_header *)buf;
    memset(hdr, 0, sizeof(*hdr));
    hdr->size = (uint32_t)sizeof(*hdr);
    hdr->session_id = session_id;
    hdr->header_id = ++iface->header_seq;
    hdr->num_packets = 0u;
    return hdr->size;
}

static bool hfi_append_packet(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                              uint32_t type, uint32_t flags, uint32_t payload_info,
                              uint32_t port, const void *payload, uint32_t payload_bytes)
{
    struct nezha_hfi_header *hdr = (struct nezha_hfi_header *)buf;
    struct nezha_hfi_packet *pkt;
    uint32_t aligned_payload = align_up_u32(payload_bytes, 4u);
    uint32_t pkt_size = (uint32_t)sizeof(*pkt) + aligned_payload;

    if (!hdr || hdr->size + pkt_size > cap) {
        return false;
    }
    pkt = (struct nezha_hfi_packet *)((uint8_t *)buf + hdr->size);
    memset(pkt, 0, pkt_size);
    pkt->size = pkt_size;
    pkt->type = type;
    pkt->flags = flags;
    pkt->payload_info = payload_info;
    pkt->port = port;
    pkt->packet_id = ++iface->packet_seq;
    if (payload && payload_bytes) {
        memcpy((uint8_t *)pkt + sizeof(*pkt), payload, payload_bytes);
    }
    hdr->size += pkt_size;
    hdr->num_packets++;
    return true;
}

uint32_t nezha_hfi_build_sys_init(struct nezha_hfi_iface *iface, void *buf, uint32_t cap)
{
    /* SM8850 (Canoe) ubwc_config_canoe verified from stock msm_video.ko:
     * max_channels=8, mal_length=32, highest_bank_bit=16, bank_swzl1=0, swzl2=1, swzl3=1, spreading=1 */
    uint32_t val;

    if (!hfi_header_begin(iface, buf, cap, 0u)) {
        return 0u;
    }
    val = 0u;
    if (!hfi_append_packet(iface, buf, cap, HFI_CMD_INIT,
                           HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED |
                           HFI_HOST_FLAGS_NON_DISCARDABLE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 8u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_MAX_CHANNELS, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 32u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_MAL_LENGTH, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 16u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_HBB, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 0u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_BANK_SWZL_LEVEL1, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 1u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_BANK_SWZL_LEVEL2, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 1u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_BANK_SWZL_LEVEL3, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    val = 1u;
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_UBWC_BANK_SPREADING, HFI_HOST_FLAGS_NONE,
                           HFI_PAYLOAD_U32, HFI_PORT_NONE, &val, sizeof(val))) {
        return 0u;
    }
    return ((struct nezha_hfi_header *)buf)->size;
}

uint32_t nezha_hfi_build_image_version(struct nezha_hfi_iface *iface, void *buf, uint32_t cap)
{
    if (!hfi_header_begin(iface, buf, cap, 0u)) {
        return 0u;
    }
    if (!hfi_append_packet(iface, buf, cap, HFI_PROP_IMAGE_VERSION,
                           HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED |
                           HFI_HOST_FLAGS_GET_PROPERTY,
                           HFI_PAYLOAD_NONE, HFI_PORT_NONE, NULL, 0u)) {
        return 0u;
    }
    return ((struct nezha_hfi_header *)buf)->size;
}

uint32_t nezha_hfi_build_session_cmd(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                     uint32_t session_id, uint32_t cmd_type, uint32_t flags,
                                     uint32_t port, uint32_t payload_info,
                                     const void *payload, uint32_t payload_bytes)
{
    if (!hfi_header_begin(iface, buf, cap, session_id)) {
        return 0u;
    }
    if (!hfi_append_packet(iface, buf, cap, cmd_type, flags, payload_info, port, payload, payload_bytes)) {
        return 0u;
    }
    return ((struct nezha_hfi_header *)buf)->size;
}

uint32_t nezha_hfi_build_session_prop(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                      uint32_t session_id, uint32_t prop_type, uint32_t flags,
                                      uint32_t port, uint32_t payload_info,
                                      const void *payload, uint32_t payload_bytes)
{
    return nezha_hfi_build_session_cmd(iface, buf, cap, session_id, prop_type, flags, port,
                                       payload_info, payload, payload_bytes);
}

uint32_t nezha_hfi_build_subscribe_psc_port(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                            uint32_t session_id, uint32_t codec_hfi, uint32_t port)
{
    /* Exact canoe_vdec_psc_* arrays extracted from SM8850 msm_video.ko */
    static const uint32_t psc_avc[] = {
        0x03000103u, 0x03000105u, 0x03000120u, 0x03000124u,
        0x03000128u, 0x03000107u, 0x03000108u, 0x03000155u, 0x03000127u
    };
    static const uint32_t psc_hevc[] = {
        0x03000103u, 0x03000105u, 0x0300010fu, 0x03000124u,
        0x03000107u, 0x03000108u, 0x03000109u, 0x03000155u, 0x03000127u
    };
    static const uint32_t psc_vp9[] = {
        0x03000103u, 0x03000105u, 0x0300010fu, 0x03000124u,
        0x03000107u, 0x03000108u
    };
    static const uint32_t psc_av1[] = {
        0x03000103u, 0x03000105u, 0x0300010fu, 0x03000124u,
        0x03000180u, 0x03000181u, 0x03000107u, 0x03000108u, 0x03000109u, 0x03000155u
    };
    const uint32_t *props = psc_avc;
    uint32_t count = (uint32_t)(sizeof(psc_avc) / sizeof(psc_avc[0]));
    uint32_t mode = HFI_MODE_PORT_SETTINGS_CHANGE;

    if (codec_hfi == HFI_CODEC_DECODE_HEVC) {
        props = psc_hevc;
        count = (uint32_t)(sizeof(psc_hevc) / sizeof(psc_hevc[0]));
    } else if (codec_hfi == HFI_CODEC_DECODE_VP9) {
        props = psc_vp9;
        count = (uint32_t)(sizeof(psc_vp9) / sizeof(psc_vp9[0]));
    } else if (codec_hfi == HFI_CODEC_DECODE_AV1) {
        props = psc_av1;
        count = (uint32_t)(sizeof(psc_av1) / sizeof(psc_av1[0]));
    }

    /* Linux iris_hfi_gen2_command.c:940-950: HFI_CMD_SUBSCRIBE_MODE carries a single
     * HFI_PAYLOAD_U32_ARRAY payload with payload[0]=mode and payload[1..N]=prop_ids. */
    {
        uint32_t payload[24];
        uint32_t i;
        if (count + 1u > (uint32_t)(sizeof(payload) / sizeof(payload[0]))) {
            return 0u;
        }
        payload[0] = mode;
        for (i = 0; i < count; ++i) {
            payload[i + 1u] = props[i];
        }
        if (!hfi_header_begin(iface, buf, cap, session_id)) {
            return 0u;
        }
        if (!hfi_append_packet(iface, buf, cap, HFI_CMD_SUBSCRIBE_MODE,
                               HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                               HFI_PAYLOAD_U32_ARRAY, port,
                               payload, (count + 1u) * (uint32_t)sizeof(uint32_t))) {
            return 0u;
        }
        return ((struct nezha_hfi_header *)buf)->size;
    }
}

uint32_t nezha_hfi_build_subscribe_psc(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                       uint32_t session_id, uint32_t codec_hfi)
{
    return nezha_hfi_build_subscribe_psc_port(iface, buf, cap, session_id, codec_hfi, HFI_PORT_BITSTREAM);
}

uint32_t nezha_hfi_build_subscribe_output_props(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                                uint32_t session_id, uint32_t codec_hfi)
{
    uint32_t payload[4];
    uint32_t count = 2u;
    payload[0] = HFI_MODE_PROPERTY;
    payload[1] = HFI_PROP_PICTURE_TYPE;
    if (codec_hfi == HFI_CODEC_DECODE_AVC) {
        payload[2] = HFI_PROP_CABAC_SESSION;
        count = 3u;
    }
    if (!hfi_header_begin(iface, buf, cap, session_id)) {
        return 0u;
    }
    if (!hfi_append_packet(iface, buf, cap, HFI_CMD_SUBSCRIBE_MODE,
                           HFI_HOST_FLAGS_RESPONSE_REQUIRED | HFI_HOST_FLAGS_INTR_REQUIRED,
                           HFI_PAYLOAD_U32_ARRAY, HFI_PORT_RAW,
                           payload, count * (uint32_t)sizeof(uint32_t))) {
        return 0u;
    }
    return ((struct nezha_hfi_header *)buf)->size;
}

uint32_t nezha_hfi_build_buffer_cmd(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                    uint32_t session_id, uint32_t port,
                                    const struct nezha_hfi_buffer *hbuf)
{
    if (!hbuf) {
        return 0u;
    }
    {
        uint32_t flags = HFI_HOST_FLAGS_INTR_REQUIRED;
        if (hbuf->flags & HFI_BUF_HOST_FLAG_RELEASE) {
            flags |= HFI_HOST_FLAGS_RESPONSE_REQUIRED;
        }
        return nezha_hfi_build_session_cmd(iface, buf, cap, session_id, HFI_CMD_BUFFER,
                                           flags, port, HFI_PAYLOAD_STRUCTURE,
                                           hbuf, (uint32_t)sizeof(*hbuf));
    }
}

int nezha_hfi_parse_response(const void *raw, uint32_t bytes, struct nezha_hfi_parsed_events *ev)
{
    const struct nezha_hfi_header *hdr;
    uint32_t off;
    uint32_t i;

    if (!raw || !ev || bytes < sizeof(*hdr)) {
        return -22;
    }
    memset(ev, 0, sizeof(*ev));
    hdr = (const struct nezha_hfi_header *)raw;
    if (hdr->size > bytes || hdr->size < sizeof(*hdr)) {
        return -71;
    }
    ev->session_id = hdr->session_id;
    off = (uint32_t)sizeof(*hdr);

    for (i = 0; i < hdr->num_packets && off + sizeof(struct nezha_hfi_packet) <= hdr->size; ++i) {
        const struct nezha_hfi_packet *pkt = (const struct nezha_hfi_packet *)((const uint8_t *)raw + off);
        const uint8_t *payload;
        uint32_t plen;

        if (pkt->size < sizeof(*pkt) || off + pkt->size > hdr->size) {
            return -71;
        }
        payload = (const uint8_t *)pkt + sizeof(*pkt);
        plen = pkt->size - (uint32_t)sizeof(*pkt);

        if (pkt->flags & HFI_FW_FLAGS_SYSTEM_ERROR) {
            ev->sys_error = true;
            ev->sys_error_type = pkt->type;
        }
        if (pkt->flags & HFI_FW_FLAGS_SESSION_ERROR) {
            ev->session_error = true;
            ev->session_error_type = pkt->type;
            ev->session_error_id = pkt->packet_id;
            ev->session_error_port = pkt->port;
        }

        ev->last_pkt_type = pkt->type;
        ev->last_pkt_port = pkt->port;
        ev->last_pkt_flags = pkt->flags;
        if ((pkt->type & 0x0f000000u) == 0x03000000u &&
            (plen == 4u || plen == 8u) &&
            ev->psc_prop_count < NEZHA_HFI_MAX_PSC_PROPS) {
            struct nezha_hfi_psc_prop *pp = &ev->psc_props[ev->psc_prop_count++];
            pp->type = pkt->type;
            pp->payload_info = pkt->payload_info;
            pp->plen = plen;
            pp->data[0] = 0u;
            pp->data[1] = 0u;
            memcpy(pp->data, payload, plen);
        }
        switch (pkt->type) {
        case HFI_CMD_INIT:
            ev->sys_init_done = true;
            break;
        case HFI_PROP_IMAGE_VERSION:
            if (plen > 0u) {
                uint32_t copy_n = plen < (sizeof(ev->image_version) - 1u) ? plen : (uint32_t)(sizeof(ev->image_version) - 1u);
                memcpy(ev->image_version, payload, copy_n);
                ev->image_version[copy_n] = '\0';
                ev->got_image_version = true;
            }
            break;
        case HFI_CMD_OPEN:
            ev->session_open_done = true;
            break;
        case HFI_CMD_CLOSE:
            ev->session_close_done = true;
            break;
        case HFI_CMD_STOP:
            ev->session_stop_done = true;
            break;
        case HFI_CMD_DRAIN:
            ev->session_drain_done = true;
            break;
        case HFI_CMD_SETTINGS_CHANGE:
            if (pkt->port == HFI_PORT_RAW) {
                ev->opsc_settings_change = true;
            } else {
                ev->settings_change = true;
            }
            break;
        case HFI_PROP_BITSTREAM_RESOLUTION:
            if (plen >= 4u) {
                uint32_t v;
                memcpy(&v, payload, 4u);
                ev->psc_width = (v >> 16) & 0xffffu;
                ev->psc_height = v & 0xffffu;
            }
            break;
        case HFI_PROP_CROP_OFFSETS:
            if (plen >= 8u) {
                uint32_t top_left, bot_right;
                memcpy(&top_left, payload, 4u);
                memcpy(&bot_right, payload + 4u, 4u);
                ev->has_psc_crop = true;
                ev->psc_crop_x = (top_left >> 16) & 0xffffu;
                ev->psc_crop_y = top_left & 0xffffu;
                ev->psc_crop_right = (bot_right >> 16) & 0xffffu;
                ev->psc_crop_bottom = bot_right & 0xffffu;
            }
            break;
        case HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT:
            if (plen >= 4u) {
                memcpy(&ev->psc_min_out_count, payload, 4u);
            }
            break;
        case HFI_CMD_BUFFER:
            if (plen >= sizeof(struct nezha_hfi_buffer)) {
                struct nezha_hfi_buffer hb;
                memcpy(&hb, payload, sizeof(hb));
                if (hb.type == HFI_BUFFER_BITSTREAM) {
                    ev->input_buf_done = true;
                    ev->input_buf = hb;
                } else if (hb.type == HFI_BUFFER_RAW) {
                    ev->output_buf_done = true;
                    ev->output_buf = hb;
                } else {
                    ev->internal_buf_released = true;
                }
            }
            break;
        default:
            break;
        }
        off += pkt->size;
    }
    return 0;
}

/* ---- Conservative SM8850 Iris VPU 4.0 buffer sizing helpers ---- */
uint32_t nezha_iris_calc_nv12_stride(uint32_t width)
{
    return align_up_u32(width ? width : 1920u, 128u);
}

uint32_t nezha_iris_calc_nv12_scanlines(uint32_t height)
{
    return align_up_u32(height ? height : 1080u, 32u);
}

uint32_t nezha_iris_calc_nv12_size(uint32_t width, uint32_t height)
{
    uint32_t stride = nezha_iris_calc_nv12_stride(width);
    uint32_t scanlines = nezha_iris_calc_nv12_scanlines(height);
    uint32_t y_bytes = stride * scanlines;
    uint32_t uv_bytes = stride * align_up_u32(scanlines / 2u, 16u);
    return align_up_u32(y_bytes + uv_bytes, 4096u);
}

uint32_t nezha_iris_calc_nv12_ubwc_size(uint32_t width, uint32_t height)
{
    /* Exact Linux iris_vpu_buffer.c size_av1d_ibc_nv12_ubwc / NV12 UBWC 8-bit DPB formula. */
    uint32_t w = width ? width : 1920u;
    uint32_t h = height ? height : 1080u;
    uint32_t y_w = align_up_u32(w, 128u);
    uint32_t y_h = align_up_u32(h, 32u);
    uint32_t uv_w = align_up_u32(w, 128u);
    uint32_t uv_h = align_up_u32((h + 1u) >> 1, 32u);
    uint32_t y_bytes = align_up_u32(y_w * y_h, 4096u);
    uint32_t uv_bytes = align_up_u32(uv_w * uv_h, 4096u);
    uint32_t ym_w = align_up_u32((w + 31u) / 32u, 64u);
    uint32_t ym_h = align_up_u32((h + 7u) / 8u, 16u);
    uint32_t y_meta = align_up_u32(ym_w * ym_h, 4096u);
    uint32_t uvm_w = align_up_u32((((w + 1u) >> 1) + 15u) / 16u, 64u);
    uint32_t uvm_h = align_up_u32((((h + 1u) >> 1) + 7u) / 8u, 16u);
    uint32_t uv_meta = align_up_u32(uvm_w * uvm_h, 4096u);
    return y_bytes + uv_bytes + y_meta + uv_meta;
}

uint32_t nezha_iris_calc_bin_size(uint32_t codec_hfi, uint32_t width, uint32_t height)
{
    uint32_t aw = align_up_u32(width ? width : 1920u, 16u);
    uint32_t ah = align_up_u32(height ? height : 1080u, 16u);
    uint32_t yuv = (aw * ah * 3u) / 2u;
    uint32_t min_yuv = (1280u * 736u * 3u) / 2u;
    uint32_t sz;
    if (yuv < min_yuv) {
        yuv = min_yuv;
    }
    /* Exact Linux iris_vpu_buffer.c size_h264d_hw_bin_buffer upper bound:
     * HDR_RATIO (1) + RES_RATIO (3) = 4 * size_yuv (>= 5.40 MiB at 720p, >= 11.9 MiB at 1080p). */
    (void)codec_hfi;
    sz = yuv * 4u;
    if (sz < 0x00600000u) {
        sz = 0x00600000u;
    }
    if (sz > 0x00c00000u) {
        sz = 0x00c00000u;
    }
    return align_up_u32(sz, 4096u);
}

uint32_t nezha_iris_calc_line_size(uint32_t codec_hfi, uint32_t width, uint32_t height)
{
    uint32_t aw = align_up_u32(width ? width : 1920u, 128u);
    uint32_t ah = align_up_u32(height ? height : 1080u, 128u);
    uint32_t sz = (aw + ah) * 1024u;
    (void)codec_hfi;
    if (sz < 0x00400000u) {
        sz = 0x00400000u;
    }
    if (sz > 0x00400000u) {
        sz = 0x00400000u;
    }
    return align_up_u32(sz, 4096u);
}

uint32_t nezha_iris_calc_comv_size(uint32_t codec_hfi, uint32_t width, uint32_t height, uint32_t comv_count)
{
    /* Exact Linux iris_vpu_buffer.c hfi_buffer_comv_h264d() and hfi_buffer_comv_h265d().
     * Note: HEVC uses << 8 (256 B/MB, ~2x H.264's << 7) and 32-pixel aligned dimensions! */
    uint32_t w = width ? width : 1920u;
    uint32_t h = height ? height : 1080u;
    uint32_t align_px = (codec_hfi == HFI_CODEC_DECODE_HEVC) ? 32u : 16u;
    uint32_t aw = align_up_u32(w, align_px);
    uint32_t ah = align_up_u32(h, align_px);
    uint32_t mb_w = (aw + 15u) >> 4;
    uint32_t mb_h = (ah + 15u) >> 4;
    uint32_t col_zero_w, col_mv_w, col_zero_sz, colloc_sz, total_h264, hevc_unit, total_h265, total;
    if (comv_count == 0u) comv_count = 4u;
    col_zero_w = align_up_u32(mb_w << 2, 16u);
    col_mv_w = align_up_u32(mb_w << 7, 16u);
    col_zero_sz = align_up_u32(align_up_u32(col_zero_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
    colloc_sz = align_up_u32(align_up_u32(col_mv_w * ((mb_h + 1u) >> 1), 64u) << 1, 512u);
    colloc_sz += col_zero_sz + 128u;
    total_h264 = colloc_sz * comv_count + 512u;
    hevc_unit = align_up_u32((mb_w * mb_h) << 8, 512u);
    total_h265 = hevc_unit * comv_count + 512u;
    total = (codec_hfi == HFI_CODEC_DECODE_HEVC) ? total_h265 :
            ((total_h264 > total_h265) ? total_h264 : total_h265);
    if (total < 0x00100000u) {
        total = 0x00100000u;
    }
    return align_up_u32(total, 4096u);
}
