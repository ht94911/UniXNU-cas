/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8850 Qualcomm Iris VPU 4.0 HFI Gen2 queue + system & decoder session packet layer. */
#ifndef NEZHA_IRIS_HFI_GEN2_H
#define NEZHA_IRIS_HFI_GEN2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Queue layout inside 3 MiB UC_REGION ---- */
#define NEZHA_HFI_NUM_QUEUES         3u
#define NEZHA_HFI_Q_CMD              0u
#define NEZHA_HFI_Q_MSG              1u
#define NEZHA_HFI_Q_DBG              2u
#define NEZHA_HFI_QUEUE_BYTES        (4096u * 4u)  /* 16 KiB per queue */
#define NEZHA_HFI_SFR_BYTES          4096u
#define NEZHA_HFI_MAX_PKT_BYTES      4096u

#define HFI_QUEUE_STATUS_DISABLED    0u
#define HFI_QUEUE_STATUS_ENABLED     1u
#define HFI_QUEUE_ID_MASK            0x000000ffu
#define HFI_QUEUE_TYPE_SHIFT         16u
#define HFI_QUEUE_TYPE_CMD           0u
#define HFI_QUEUE_TYPE_MSG           1u
#define HFI_QUEUE_TYPE_DBG           2u

/* ---- HFI Gen2 packet flags ---- */
#define HFI_HOST_FLAGS_NONE              0x00000000u
#define HFI_HOST_FLAGS_RESPONSE_REQUIRED 0x00000001u
#define HFI_HOST_FLAGS_INTR_REQUIRED     0x00000002u
#define HFI_HOST_FLAGS_NON_DISCARDABLE   0x00000004u
#define HFI_HOST_FLAGS_GET_PROPERTY      0x00000008u

#define HFI_FW_FLAGS_SUCCESS             0x00000001u
#define HFI_FW_FLAGS_INFORMATION         0x00000002u
#define HFI_FW_FLAGS_SESSION_ERROR       0x00000004u
#define HFI_FW_FLAGS_SYSTEM_ERROR        0x00000008u

/* ---- HFI Gen2 ports ---- */
#define HFI_PORT_NONE                    0x00000000u
#define HFI_PORT_BITSTREAM               0x00000001u
#define HFI_PORT_RAW                     0x00000002u

/* ---- HFI Gen2 payload types ---- */
#define HFI_PAYLOAD_NONE                 0x00000000u
#define HFI_PAYLOAD_U32                  0x00000001u
#define HFI_PAYLOAD_S32                  0x00000002u
#define HFI_PAYLOAD_U64                  0x00000003u
#define HFI_PAYLOAD_S64                  0x00000004u
#define HFI_PAYLOAD_STRUCTURE            0x00000005u
#define HFI_PAYLOAD_BLOB                 0x00000006u
#define HFI_PAYLOAD_STRING               0x00000007u
#define HFI_PAYLOAD_Q16                  0x00000008u
#define HFI_PAYLOAD_U32_ENUM             0x00000009u
#define HFI_PAYLOAD_32_PACKED            0x0000000au
#define HFI_PAYLOAD_U32_ARRAY            0x0000000bu
#define HFI_PAYLOAD_64_PACKED       0x0000000du

/* ---- HFI Gen2 commands ---- */
#define HFI_CMD_BEGIN                    0x01000000u
#define HFI_CMD_INIT                     0x01000001u
#define HFI_CMD_POWER_COLLAPSE           0x01000002u
#define HFI_CMD_OPEN                     0x01000003u
#define HFI_CMD_CLOSE                    0x01000004u
#define HFI_CMD_START                    0x01000005u
#define HFI_CMD_STOP                     0x01000006u
#define HFI_CMD_DRAIN                    0x01000007u
#define HFI_CMD_RESUME                   0x01000008u
#define HFI_CMD_BUFFER                   0x01000009u
#define HFI_CMD_SUBSCRIBE_MODE           0x0100000bu
#define HFI_CMD_SETTINGS_CHANGE          0x0100000cu
#define HFI_CMD_END                      0x01ffffffu

/* ---- HFI Gen2 system & session properties ---- */
#define HFI_PROP_IMAGE_VERSION           0x03000001u
#define HFI_PROP_INTRA_FRAME_POWER_COLLAPSE 0x03000002u
#define HFI_PROP_UBWC_MAX_CHANNELS       0x03000003u
#define HFI_PROP_UBWC_MAL_LENGTH         0x03000004u
#define HFI_PROP_UBWC_HBB                0x03000005u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL1   0x03000006u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL2   0x03000007u
#define HFI_PROP_UBWC_BANK_SWZL_LEVEL3   0x03000008u
#define HFI_PROP_UBWC_BANK_SPREADING     0x03000009u

#define HFI_PROP_CODEC                   0x03000100u
#define HFI_PROP_COLOR_FORMAT            0x03000101u
#define HFI_PROP_BITSTREAM_RESOLUTION    0x03000103u
#define HFI_PROP_LINEAR_STRIDE_SCANLINE  0x03000104u
#define HFI_PROP_CROP_OFFSETS            0x03000105u
#define HFI_PROP_LUMA_CHROMA_BIT_DEPTH       0x0300010fu
#define HFI_PROP_BUFFER_HOST_MAX_COUNT       0x03000123u
#define HFI_PROP_CODED_FRAMES                0x03000120u
#define HFI_PROP_STAGE              0x0300010au
#define HFI_PROP_PIPE               0x0300010bu
#define HFI_BITMASK_FRAME_MBS_ONLY_FLAG 0x00000001u
#define HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT 0x03000124u
#define HFI_PROP_DECODE_ORDER_OUTPUT           0x0300015bu
#define HFI_PROP_DEC_START_RAP                 0x03000169u
#define HFI_PROP_DEC_DEFAULT_HEADER      0x03000168u
#define HFI_PROP_RAW_RESOLUTION          0x03000178u
#define HFI_PROP_CABAC_SESSION           0x03000121u
#define HFI_PROP_PICTURE_TYPE            0x03000162u
#define HFI_PROP_OPB_ENABLE              0x03000184u
#define HFI_PROP_COMV_BUFFER_COUNT       0x03000193u

#define HFI_MODE_PORT_SETTINGS_CHANGE    0x00000001u
#define HFI_MODE_PROPERTY                0x00000002u

/* ---- HFI Gen2 codecs & color formats ---- */
#define HFI_CODEC_DECODE_AVC             1u
#define HFI_CODEC_DECODE_HEVC            3u
#define HFI_CODEC_DECODE_VP9             5u
#define HFI_CODEC_DECODE_AV1             7u

#define HFI_COLOR_FMT_NV12               1u
#define HFI_COLOR_FMT_NV12_UBWC          2u

/* ---- HFI Gen2 buffer types & flags ---- */
#define HFI_BUFFER_BITSTREAM             1u
#define HFI_BUFFER_RAW                   2u
#define HFI_BUFFER_DPB                   6u
#define HFI_BUFFER_BIN                   7u
#define HFI_BUFFER_LINE                  8u
#define HFI_BUFFER_COMV                  10u
#define HFI_BUFFER_NON_COMV              11u
#define HFI_BUFFER_PERSIST               12u

#define HFI_BUF_HOST_FLAG_RELEASE        0x00000001u
#define HFI_BUF_HOST_FLAG_READONLY       0x00000010u
#define HFI_BUF_HOST_FLAG_CODEC_CONFIG   0x00000100u
#define HFI_BUF_HOST_FLAGS_CB_NON_SECURE 0x00000200u

#define HFI_BUF_FW_FLAG_RELEASE_DONE     0x00000001u
#define HFI_BUF_FW_FLAG_READONLY         0x00000010u
#define HFI_BUF_FW_FLAG_LAST             0x10000000u
#define HFI_BUF_FW_FLAG_PSC_LAST         0x20000000u

/* ---- Wire structures (packed / natural 32-bit aligned, matching Iris VPU 4.0) ---- */
struct nezha_hfi_queue_table_header {
    uint32_t version;
    uint32_t size;
    uint32_t qhdr0_offset;
    uint32_t qhdr_size;
    uint32_t num_q;
    uint32_t num_active_q;
    uint32_t device_addr;
    char     name[256];
};

struct nezha_hfi_queue_header {
    uint32_t status;
    uint32_t start_addr;
    uint32_t type;
    uint32_t q_size;
    uint32_t pkt_size;
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;
    uint32_t write_idx;
};

struct nezha_hfi_header {
    uint32_t size;
    uint32_t session_id;
    uint32_t header_id;
    uint32_t reserved[4];
    uint32_t num_packets;
};

struct nezha_hfi_packet {
    uint32_t size;
    uint32_t type;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t port;
    uint32_t packet_id;
    uint32_t reserved[2];
};

struct nezha_hfi_buffer {
    uint32_t type;
    uint32_t index;
    uint64_t base_address;
    uint32_t addr_offset;
    uint32_t buffer_size;
    uint32_t data_offset;
    uint32_t data_size;
    uint64_t timestamp;
    uint32_t flags;
    uint32_t reserved[5];
};

struct nezha_hfi_sfr {
    uint32_t buf_size;
    uint8_t  data[1];
};

struct nezha_hfi_iface {
    void     *uc_va;
    uint32_t  uc_iova;
    uint32_t  uc_size;
    struct nezha_hfi_queue_table_header *qtbl;
    struct nezha_hfi_queue_header *qhdr[NEZHA_HFI_NUM_QUEUES];
    uint8_t  *qbuf[NEZHA_HFI_NUM_QUEUES];
    uint32_t  sfr_iova;
    struct nezha_hfi_sfr *sfr;
    uint32_t  header_seq;
    uint32_t  packet_seq;
};

#define NEZHA_HFI_MAX_PSC_PROPS 24u

struct nezha_hfi_psc_prop {
    uint32_t type;
    uint32_t payload_info;
    uint32_t plen;
    uint32_t data[2];
};

/* Parsed response summary from one HFI message packet batch */
struct nezha_hfi_parsed_events {
    uint32_t session_id;
    bool     sys_init_done;
    bool     sys_error;
    uint32_t sys_error_type;
    bool     got_image_version;
    char     image_version[64];

    bool     session_open_done;
    bool     session_close_done;
    bool     session_stop_done;
    bool     session_drain_done;
    bool     session_error;
    uint32_t session_error_type;
    uint32_t session_error_id;
    uint32_t session_error_port;

    bool     settings_change;
    bool     opsc_settings_change;
    uint32_t psc_width;
    uint32_t psc_height;
    bool     has_psc_crop;
    uint32_t psc_crop_x;
    uint32_t psc_crop_y;
    uint32_t psc_crop_right;
    uint32_t psc_crop_bottom;
    uint32_t psc_min_out_count;
    uint32_t psc_prop_count;
    struct nezha_hfi_psc_prop psc_props[NEZHA_HFI_MAX_PSC_PROPS];

    bool     input_buf_done;
    struct nezha_hfi_buffer input_buf;
    bool     output_buf_done;
    struct nezha_hfi_buffer output_buf;
    bool     internal_buf_released;

    uint32_t last_pkt_type;
    uint32_t last_pkt_port;
    uint32_t last_pkt_flags;
};

int nezha_hfi_iface_init(struct nezha_hfi_iface *iface, void *uc_va, uint32_t uc_iova, uint32_t uc_size);

int nezha_hfi_queue_write(struct nezha_hfi_iface *iface, uint32_t qidx, const void *pkt, uint32_t bytes);
int nezha_hfi_queue_read(struct nezha_hfi_iface *iface, uint32_t qidx, void *dst, uint32_t dst_cap, uint32_t *out_bytes);

/* Packet builders (return packet total bytes, or 0 on error) */
uint32_t nezha_hfi_build_sys_init(struct nezha_hfi_iface *iface, void *buf, uint32_t cap);
uint32_t nezha_hfi_build_image_version(struct nezha_hfi_iface *iface, void *buf, uint32_t cap);

uint32_t nezha_hfi_build_session_cmd(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                     uint32_t session_id, uint32_t cmd_type, uint32_t flags,
                                     uint32_t port, uint32_t payload_info,
                                     const void *payload, uint32_t payload_bytes);

uint32_t nezha_hfi_build_session_prop(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                      uint32_t session_id, uint32_t prop_type, uint32_t flags,
                                      uint32_t port, uint32_t payload_info,
                                      const void *payload, uint32_t payload_bytes);

uint32_t nezha_hfi_build_subscribe_psc(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                       uint32_t session_id, uint32_t codec_hfi);
uint32_t nezha_hfi_build_subscribe_psc_port(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                            uint32_t session_id, uint32_t codec_hfi, uint32_t port);
uint32_t nezha_hfi_build_subscribe_output_props(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                                uint32_t session_id, uint32_t codec_hfi);

uint32_t nezha_hfi_build_buffer_cmd(struct nezha_hfi_iface *iface, void *buf, uint32_t cap,
                                    uint32_t session_id, uint32_t port,
                                    const struct nezha_hfi_buffer *hbuf);

/* Response parser */
int nezha_hfi_parse_response(const void *raw, uint32_t bytes, struct nezha_hfi_parsed_events *ev);

/* Internal buffer size helpers for SM8850 Iris VPU 4.0 (2 VPP pipes) */
uint32_t nezha_iris_calc_nv12_stride(uint32_t width);
uint32_t nezha_iris_calc_nv12_scanlines(uint32_t height);
uint32_t nezha_iris_calc_nv12_size(uint32_t width, uint32_t height);
uint32_t nezha_iris_calc_nv12_ubwc_size(uint32_t width, uint32_t height);
uint32_t nezha_iris_calc_bin_size(uint32_t codec_hfi, uint32_t width, uint32_t height);
uint32_t nezha_iris_calc_line_size(uint32_t codec_hfi, uint32_t width, uint32_t height);
uint32_t nezha_iris_calc_comv_size(uint32_t codec_hfi, uint32_t width, uint32_t height, uint32_t comv_count);

#ifdef __cplusplus
}
#endif
#endif
