/* SPDX-License-Identifier: MIT */
#include "NezhaCameraProfile.h"
#include <string.h>

/* Local resource format emitted by pack-nezha27-camera-profile.py (N27CAM01..04)
 * and pack-nezha27-multicam-profile.py (N27CAM05 multi-sensor container). */
_Static_assert(sizeof(struct NezhaCameraPhyRegister) == 16, "PHY resource ABI");
_Static_assert(sizeof(struct NezhaCameraSensorRegWrite) == 8, "SensorRegWrite ABI");

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool range(uint32_t offset, uint32_t count, uint32_t stride, size_t header, size_t used)
{
    return offset >= header && (offset & 3u) == 0 &&
        offset <= used && count != 0 && count <= (used - offset) / stride;
}

static bool valid_record(const uint8_t *p, size_t header, size_t used)
{
    const unsigned reg = (unsigned)p[0] | (unsigned)p[1] << 8;
    const uint32_t delay = word(p + 4), offset = word(p + 8), bytes = word(p + 12);
    if (reg == 0x100 || delay > UINT16_MAX) {
        return false;
    }
    if (p[3] == 0) {
        return offset == 0 && bytes == 0;
    }
    return p[3] == 1 && bytes != 0 && bytes <= UINT16_MAX &&
        offset >= header && offset <= used && bytes <= used - offset;
}

static bool is_multicam_container(const uint8_t *bytes, size_t capacity)
{
    static const uint8_t multi_magic[8] = {'N', '2', '7', 'C', 'A', 'M', '0', '5'};
    if (!bytes || (uintptr_t)bytes % 4 != 0 || capacity < 64u || capacity > NezhaCameraProfileCapacity) {
        return false;
    }
    return memcmp(bytes, multi_magic, 8u) == 0 && word(bytes + 8u) == 5u;
}

static bool unwrap_multi_entry(const uint8_t *bytes, size_t capacity, uint32_t sensor_id,
    const uint8_t **sub_bytes, size_t *sub_len)
{
    if (!is_multicam_container(bytes, capacity) || sensor_id >= NezhaCameraMultiSensorMax) {
        return false;
    }
    const uint32_t used = word(bytes + 12u);
    const uint32_t mask = word(bytes + 16u);
    if (used < 64u || used > capacity || !(mask & (1u << sensor_id))) return false;
    const uint32_t off = word(bytes + 24u + sensor_id * 8u);
    const uint32_t len = word(bytes + 28u + sensor_id * 8u);
    if (off < 64u || (off & 3u) != 0 || len == 0 || off > used || len > used - off) return false;
    *sub_bytes = bytes + off;
    *sub_len = len;
    return true;
}

static bool open_wide_v1_4(const uint8_t *bytes, size_t capacity,
    struct NezhaCameraProfile *profile)
{
    static const uint8_t magic[8] = {'N', '2', '7', 'C', 'A', 'M', '0', '1'};
    if (bytes == NULL || profile == NULL || (uintptr_t)bytes % 4 != 0 ||
        capacity < NezhaCameraProfileHeader || capacity > NezhaCameraProfileCapacity) {
        return false;
    }
    for (unsigned i = 0; i < sizeof(magic) - 1; ++i) {
        if (bytes[i] != magic[i]) {
            return false;
        }
    }
    const uint32_t version = word(bytes + 8);
    if (version < 1 || version > 4 || bytes[7] != '0' + version) return false;
    const bool paired = version >= 2;
    const bool combined = version >= 3;
    const size_t header = version == 4 ? 308 : combined ? 304 : paired ? 240 : NezhaCameraProfileHeader;
    const uint32_t used = word(bytes + 12);
    if (used < header || used > capacity ||
        word(bytes + 16) != NezhaCameraOvx10500uId || word(bytes + 20) != 4096 ||
        word(bytes + 24) != 3072 || word(bytes + 28) != 10 || word(bytes + 32) != 0x210 ||
        word(bytes + 36) > UINT16_MAX || word(bytes + 104) != 1 || word(bytes + 108) != 1 ||
        word(bytes + 124) != 0x2b) {
        return false;
    }
    struct NezhaCameraProfile next = {.bytes = bytes, .used_bytes = used,
        .width = word(bytes + 20), .height = word(bytes + 24),
        .data_rate = (uint64_t)word(bytes + 40) | (uint64_t)word(bytes + 44) << 32};
    if (next.data_rate == 0) {
        return false;
    }
    if (version == 4) {
        const uint32_t flags = word(bytes + 304);
        if (flags & ~1u) return false;
        next.epd_mode = (flags & 1u) != 0;
    }
    if (paired) {
        const uint32_t vendor = word(bytes + 200);
        if ((vendor != 3 && vendor != 7) || (combined && vendor != 3) || word(bytes + 204) != 0x41) {
            return false;
        }
        next.vendor = (uint8_t)vendor;
        next.other_vendor = combined ? 7 : 0;
        next.as1_version = 0x41;
    }
    const unsigned descriptors[] = {48, 56, 192};
    size_t *counts[] = {&next.initialization_count, &next.mode_count, &next.alternate_initialization_count};
    for (unsigned table = 0; table < (paired ? 3u : 2u); ++table) {
        const uint32_t offset = word(bytes + descriptors[table]);
        const uint32_t count = word(bytes + descriptors[table] + 4);
        if (!range(offset, count, 16, header, used)) {
            return false;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (!valid_record(bytes + offset + i * 16u, header, used)) {
                return false;
            }
        }
        *counts[table] = count;
    }
    struct NezhaCameraPhyTable *tables[] = {&next.phy.common, &next.phy.reset_enter,
        &next.phy.reset_exit, &next.phy.lane, &next.phy.rate};
    for (unsigned table = 0; table < 5; ++table) {
        const uint32_t offset = word(bytes + 64 + table * 8u);
        const uint32_t count = word(bytes + 68 + table * 8u);
        if (!range(offset, count, 16, header, used)) {
            return false;
        }
        tables[table]->registers = (const struct NezhaCameraPhyRegister *)(bytes + offset);
        tables[table]->count = count;
    }
    for (unsigned lane = 0; lane < 3; ++lane) {
        next.phy.lane_offsets[lane] = word(bytes + 112 + lane * 4u);
    }
    next.phy.settle_count = (uint16_t)word(bytes + 36);
    next.phy.is_dphy = false;
    *profile = next;
    return true;
}

bool nezha_camera_profile_open(const uint8_t *bytes, size_t capacity,
    struct NezhaCameraProfile *profile)
{
    if (is_multicam_container(bytes, capacity)) {
        const uint8_t *sub = NULL;
        size_t sub_len = 0;
        if (!unwrap_multi_entry(bytes, capacity, 0u, &sub, &sub_len)) return false;
        return open_wide_v1_4(sub, sub_len, profile);
    }
    return open_wide_v1_4(bytes, capacity, profile);
}

/* N27SEN01 auxiliary sensor sub-profile layout (header = 128 bytes):
 *   [0..7]   "N27SEN01"
 *   [8]      version (1)
 *   [12]     used_bytes
 *   [16]     sensor_id (1..3)
 *   [20]     chip_id (16-bit) | (slave7 << 16) | (val_bytes << 24)
 *   [24]     width
 *   [28]     height
 *   [32]     stride
 *   [36]     bayer | (is_dphy << 8) | (settle_count << 16)
 *   [40..47] data_rate (u64)
 *   [48..55] init_offset, init_count (stride 8)
 *   [56..63] mode_offset, mode_count (stride 8)
 *   [64..103] 5 PHY tables (common, reset_enter, reset_exit, lane, rate): off, count (stride 16)
 *   [104..123] 5 lane offsets (3 used for C-PHY, 5 used for D-PHY)
 */
bool nezha_camera_profile_open_sensor(const uint8_t *bytes, size_t capacity,
    uint32_t sensor_id, struct NezhaCameraSensorProfile *out)
{
    static const uint8_t sen_magic[8] = {'N', '2', '7', 'S', 'E', 'N', '0', '1'};
    if (!out || sensor_id == 0 || sensor_id >= NezhaCameraMultiSensorMax) return false;
    const uint8_t *sub = NULL;
    size_t sub_len = 0;
    if (!unwrap_multi_entry(bytes, capacity, sensor_id, &sub, &sub_len)) return false;
    if (sub_len < 128u || memcmp(sub, sen_magic, 8u) != 0 || word(sub + 8u) != 1u) return false;
    const uint32_t used = word(sub + 12u);
    if (used < 128u || used > sub_len || word(sub + 16u) != sensor_id) return false;

    const uint32_t id_pack = word(sub + 20u);
    const uint32_t flags_pack = word(sub + 36u);
    const uint8_t val_bytes = (uint8_t)((id_pack >> 24) & 0xffu);
    if (val_bytes != 1u && val_bytes != 2u) return false;

    struct NezhaCameraSensorProfile p;
    memset(&p, 0, sizeof(p));
    p.bytes = sub;
    p.used_bytes = used;
    p.sensor_id = sensor_id;
    p.chip_id = (uint16_t)(id_pack & 0xffffu);
    p.slave7 = (uint8_t)((id_pack >> 16) & 0x7fu);
    p.val_bytes = val_bytes;
    p.width = word(sub + 24u);
    p.height = word(sub + 28u);
    p.stride = word(sub + 32u);
    p.bayer = flags_pack & 0x3u;
    p.phy.is_dphy = ((flags_pack >> 8) & 1u) != 0;
    p.phy.settle_count = (uint16_t)((flags_pack >> 16) & 0xffffu);
    p.data_rate = (uint64_t)word(sub + 40u) | ((uint64_t)word(sub + 44u) << 32);
    if (!p.width || !p.height || !p.stride || !p.data_rate || !p.phy.settle_count) return false;

    const uint32_t init_off = word(sub + 48u), init_cnt = word(sub + 52u);
    const uint32_t mode_off = word(sub + 56u), mode_cnt = word(sub + 60u);
    if (!range(init_off, init_cnt, 8u, 128u, used) || !range(mode_off, mode_cnt, 8u, 128u, used)) {
        return false;
    }
    p.init_writes = (const struct NezhaCameraSensorRegWrite *)(sub + init_off);
    p.init_count = init_cnt;
    p.mode_writes = (const struct NezhaCameraSensorRegWrite *)(sub + mode_off);
    p.mode_count = mode_cnt;
    for (size_t i = 0; i < init_cnt; ++i) {
        if ((p.init_writes[i].val_bytes != 1u && p.init_writes[i].val_bytes != 2u) ||
            (p.init_writes[i].val_bytes == 1u && p.init_writes[i].reg == 0x0100u)) return false;
    }
    for (size_t i = 0; i < mode_cnt; ++i) {
        if ((p.mode_writes[i].val_bytes != 1u && p.mode_writes[i].val_bytes != 2u) ||
            (p.mode_writes[i].val_bytes == 1u && p.mode_writes[i].reg == 0x0100u)) return false;
    }

    struct NezhaCameraPhyTable *tables[] = {
        &p.phy.common, &p.phy.reset_enter, &p.phy.reset_exit, &p.phy.lane, &p.phy.rate
    };
    for (unsigned t = 0; t < 5u; ++t) {
        const uint32_t toff = word(sub + 64u + t * 8u);
        const uint32_t tcnt = word(sub + 68u + t * 8u);
        if (!range(toff, tcnt, 16u, 128u, used)) return false;
        tables[t]->registers = (const struct NezhaCameraPhyRegister *)(sub + toff);
        tables[t]->count = tcnt;
    }
    if (p.phy.is_dphy) {
        for (unsigned i = 0; i < 5u; ++i) p.phy.dphy_lane_offsets[i] = word(sub + 104u + i * 4u);
    } else {
        for (unsigned i = 0; i < 3u; ++i) p.phy.lane_offsets[i] = word(sub + 104u + i * 4u);
    }
    *out = p;
    return true;
}

uint32_t nezha_camera_profile_sensor_mask(const uint8_t *bytes, size_t capacity)
{
    uint32_t mask = 0u;
    struct NezhaCameraProfile wide;
    if (nezha_camera_profile_open(bytes, capacity, &wide)) {
        mask |= (1u << 0);
    }
    if (is_multicam_container(bytes, capacity)) {
        for (uint32_t id = 1u; id < NezhaCameraMultiSensorMax; ++id) {
            struct NezhaCameraSensorProfile sp;
            if (nezha_camera_profile_open_sensor(bytes, capacity, id, &sp)) {
                mask |= (1u << id);
            }
        }
    }
    return mask;
}

static bool write_tables(const struct NezhaCameraProfile *profile, unsigned initial_descriptor,
    size_t initial_count, struct NezhaCameraOvxModeWrite *out, size_t capacity)
{
    if (out == NULL || initial_count + profile->mode_count > capacity) {
        return false;
    }
    size_t cursor = 0;
    for (unsigned table = 0; table < 2; ++table) {
        const unsigned descriptor = table == 0 ? initial_descriptor : 56;
        const uint32_t offset = word(profile->bytes + descriptor);
        const size_t count = table == 0 ? initial_count : profile->mode_count;
        for (size_t i = 0; i < count; ++i) {
            const uint8_t *p = profile->bytes + offset + i * 16u;
            out[cursor++] = (struct NezhaCameraOvxModeWrite){
                .reg = (uint16_t)((unsigned)p[0] | (unsigned)p[1] << 8),
                .value = p[2], .delay_ms = (uint16_t)word(p + 4),
                .burst = p[3] == 1 ? profile->bytes + word(p + 8) : NULL,
                .burst_bytes = word(p + 12)};
        }
    }
    return true;
}

bool nezha_camera_profile_writes(const struct NezhaCameraProfile *profile,
    struct NezhaCameraOvxModeWrite *out, size_t capacity)
{
    struct NezhaCameraProfile verified;
    return profile != NULL && open_wide_v1_4(profile->bytes, profile->used_bytes, &verified) &&
        verified.vendor == 0 && write_tables(&verified, 48, verified.initialization_count, out, capacity);
}

bool nezha_camera_profile_revision_writes(const struct NezhaCameraProfile *profile,
    uint8_t vendor, uint8_t revision, struct NezhaCameraOvxModeWrite *out,
    size_t capacity, size_t *count)
{
    if (count == NULL) return false;
    *count = 0;
    struct NezhaCameraProfile verified;
    if (profile == NULL || !open_wide_v1_4(profile->bytes, profile->used_bytes, &verified) ||
        verified.vendor == 0 || vendor == 0 || (vendor != verified.vendor && vendor != verified.other_vendor) ||
        revision < verified.as1_version ||
        revision == UINT8_MAX) {
        return false;
    }
    const bool as1 = revision == verified.as1_version;
    const size_t initial_count = as1 ? verified.alternate_initialization_count : verified.initialization_count;
    if (!write_tables(&verified, as1 ? 192 : 48, initial_count, out, capacity)) {
        return false;
    }
    *count = initial_count + verified.mode_count;
    return true;
}
