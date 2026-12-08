/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared kernel/userspace ABI for /dev/nezha_iris0 (SM8850 Iris VPU 4.0 hardware decoder). */
#ifndef NEZHA_IRIS_VPU4_IOCTL_H
#define NEZHA_IRIS_VPU4_IOCTL_H

#include <stdint.h>
#include <sys/ioccom.h>

#define NEZHA_IRIS_DEV_PATH         "/dev/nezha_iris0"
#define NEZHA_IRIS_ABI_VERSION      1u

/* Supported hardware decoder codecs */
#define NEZHA_IRIS_CODEC_AVC        1u  /* H.264 / avc1 */
#define NEZHA_IRIS_CODEC_HEVC       2u  /* H.265 / hvc1 / hev1 */
#define NEZHA_IRIS_CODEC_VP9        3u  /* VP9   / vp09 */
#define NEZHA_IRIS_CODEC_AV1        4u  /* AV1   / av01 */

#define NEZHA_IRIS_CODEC_MASK_AVC   (1u << 0)
#define NEZHA_IRIS_CODEC_MASK_HEVC  (1u << 1)
#define NEZHA_IRIS_CODEC_MASK_VP9   (1u << 2)
#define NEZHA_IRIS_CODEC_MASK_AV1   (1u << 3)

/* Decode request / response flags */
#define NEZHA_IRIS_DECODE_FLAG_KEYFRAME   (1u << 0)
#define NEZHA_IRIS_DECODE_FLAG_CONFIG     (1u << 1)
#define NEZHA_IRIS_DECODE_FLAG_EOS        (1u << 2)
#define NEZHA_IRIS_DECODE_FLAG_FLUSH_OUT  (1u << 3)

/* Decode result status */
#define NEZHA_IRIS_STATUS_OK              0u  /* Decoded NV12 frame written to dst_y/dst_uv */
#define NEZHA_IRIS_STATUS_NEED_MORE_INPUT 1u  /* Input consumed, no output frame ready yet (B-frame reorder / header) */
#define NEZHA_IRIS_STATUS_EOS             2u  /* End of stream */
#define NEZHA_IRIS_STATUS_ERROR           3u  /* Hardware / HFI error */
#define NEZHA_IRIS_STATUS_NOT_READY       4u  /* VPU not booted */

struct nezha_iris_info {
    uint32_t abi_version;
    uint32_t ready;
    uint32_t boot_stage;
    int32_t  boot_error;
    uint32_t codecs_mask;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t active_sessions;
    uint64_t frames_decoded;
    uint64_t irq_count;
    char     fw_version[64];
};

struct nezha_iris_session_open {
    uint32_t codec;          /* NEZHA_IRIS_CODEC_* */
    uint32_t width;          /* Initial width hint (pixels) */
    uint32_t height;         /* Initial height hint (pixels) */
    uint32_t flags;          /* Reserved (0) */
    /* Outputs: */
    uint32_t handle;         /* Non-zero session handle on success */
    uint32_t stride_y;       /* Recommended linear Y stride */
    uint32_t scanlines_y;    /* Recommended linear Y scanlines */
    int32_t  status;         /* 0 on success */
};

struct nezha_iris_decode_req {
    uint32_t handle;
    uint32_t flags;          /* NEZHA_IRIS_DECODE_FLAG_* */
    uint64_t pts;            /* Presentation timestamp (opaque, echoed back) */
    uint64_t src_addr;       /* User pointer to Annex-B / raw frame bitstream */
    uint32_t src_len;        /* Bitstream byte length (<= 2 MiB) */
    uint32_t timeout_ms;     /* 0 = default (2000 ms) */
    uint64_t dst_y_addr;     /* User pointer to output NV12 Y plane */
    uint32_t dst_y_stride;   /* Destination Y row stride in bytes */
    uint32_t dst_y_size;     /* Destination Y buffer capacity in bytes */
    uint64_t dst_uv_addr;    /* User pointer to output NV12 UV plane */
    uint32_t dst_uv_stride;  /* Destination UV row stride in bytes */
    uint32_t dst_uv_size;    /* Destination UV buffer capacity in bytes */
    /* Outputs: */
    uint32_t out_status;     /* NEZHA_IRIS_STATUS_* */
    uint32_t out_width;      /* Decoded visible width */
    uint32_t out_height;     /* Decoded visible height */
    uint32_t out_crop_x;
    uint32_t out_crop_y;
    uint32_t out_flags;
    uint64_t out_pts;
    int32_t  hfi_error;
};

struct nezha_iris_session_ctl {
    uint32_t handle;
    uint32_t flags;
    int32_t  status;
};

#define NEZHA_IRIS_IOCTL_GET_INFO       _IOR('V', 1, struct nezha_iris_info)
#define NEZHA_IRIS_IOCTL_SESSION_OPEN   _IOWR('V', 2, struct nezha_iris_session_open)
#define NEZHA_IRIS_IOCTL_SESSION_DECODE _IOWR('V', 3, struct nezha_iris_decode_req)
#define NEZHA_IRIS_IOCTL_SESSION_FLUSH  _IOWR('V', 4, struct nezha_iris_session_ctl)
#define NEZHA_IRIS_IOCTL_SESSION_CLOSE  _IOWR('V', 5, struct nezha_iris_session_ctl)


struct nezha_iris_diag_msg {
    uint32_t handle;
    uint32_t code;
    char     text[120];
};

#define NEZHA_IRIS_IOCTL_LOG_DIAG       _IOW('V', 6, struct nezha_iris_diag_msg)

#endif
