/* SPDX-License-Identifier: GPL-2.0-only */
static void reset(void)
{
    for (unsigned i = 0; i < NEZHA_WIFI_FIRMWARE_FILES; i++) {
        if (firmware[i].bytes) kfree_data(firmware[i].bytes, firmware[i].length);
        firmware[i].bytes = NULL; firmware[i].length = 0;
    }
    manifest_ready = 0; manifest_size = sizeof(manifest_data);
    for (unsigned i = 0; i < NEZHA_WIFI_FIRMWARE_FILES; i++) SHA256(sample, sizeof(sample), manifest_data + i * 32);
    file_size = sizeof(sample); opens = closes = 0;
    open_error = attr_error = short_read = close_error = wrong_type = absent_size = alloc_error = 0;
    assert(!allocations);
}
int main(void)
{
    for (unsigned i = 0; i < sizeof(sample); i++) sample[i] = (uint8_t)i;
    reset(); manifest_size = sizeof(manifest_data) - 1;
    assert(nezha_wifi_firmware_prepare() == ENOENT && !opens && !allocations);
    reset(); memset(manifest_data, 0, 32);
    assert(nezha_wifi_firmware_prepare() == EINVAL && !opens);
    reset(); open_error = ENOENT;
    assert(nezha_wifi_firmware_prepare() == ENOENT && !opens && !closes);
    reset(); attr_error = EIO;
    assert(nezha_wifi_firmware_prepare() == EIO && opens == 1 && closes == 1 && !allocations);
    reset(); wrong_type = 1;
    assert(nezha_wifi_firmware_prepare() == EINVAL && opens == closes && !allocations);
    reset(); absent_size = 1;
    assert(nezha_wifi_firmware_prepare() == EINVAL && opens == closes && !allocations);
    reset(); file_size = 0;
    assert(nezha_wifi_firmware_prepare() == EINVAL && opens == closes && !allocations);
    reset(); file_size = 32u * 1024 * 1024 + 1;
    assert(nezha_wifi_firmware_prepare() == EINVAL && opens == closes && !allocations);
    reset(); alloc_error = 1;
    assert(nezha_wifi_firmware_prepare() == ENOMEM && opens == closes && !allocations);
    reset(); short_read = 1;
    assert(nezha_wifi_firmware_prepare() == EIO && opens == closes && !allocations);
    reset(); close_error = EIO;
    assert(nezha_wifi_firmware_prepare() == EIO && opens == closes && !allocations);
    reset(); manifest_data[31] ^= 1;
    assert(nezha_wifi_firmware_prepare() == EAUTH && opens == closes && !allocations);
    reset(); assert(!nezha_wifi_firmware_prepare() && opens == NEZHA_WIFI_FIRMWARE_FILES &&
                    closes == NEZHA_WIFI_FIRMWARE_FILES && allocations == NEZHA_WIFI_FIRMWARE_FILES);
    assert(!nezha_wifi_firmware_prepare() && opens == NEZHA_WIFI_FIRMWARE_FILES && allocations == NEZHA_WIFI_FIRMWARE_FILES);
    unsigned char readback[512]; uint64_t bytes = 0;
    assert(!nezha_wifi_firmware_pread("peach/amss20.bin", 0, readback, sizeof(readback), &bytes));
    assert(bytes == sizeof(sample) && !memcmp(sample, readback, sizeof(sample)));
    /* The unmodified upstream bootstrap must read this before FW_INIT_DONE. */
    assert(!nezha_wifi_firmware_pread("peach/qdss_trace_config_v2.cfg", 0, readback, sizeof(readback), &bytes));
    assert(bytes == sizeof(sample) && !memcmp(sample, readback, sizeof(sample)));
    assert(nezha_wifi_firmware_pread("peach/amss20.bin", UINT64_MAX, readback, 1, NULL) == EINVAL);
    assert(nezha_wifi_firmware_pread("peach/amss20.bin", 500, readback, 13, NULL) == EINVAL);
    assert(nezha_wifi_firmware_pread("../amss20.bin", 0, readback, 1, NULL) == ENOENT);
    assert(nezha_wifi_firmware_pread("peach/amss20.bin", 0, NULL, 1, NULL) == EINVAL);
    reset(); assert(nezha_wifi_firmware_pread("peach/amss20.bin", 0, readback, 1, NULL) == ENXIO);
    puts("PASS production VFS firmware loader: fixed RAM path, no-follow read-only open, exact DT digest table, full reads/SHA, type/size/alloc/read/close failures, balanced vnode lifetime, cached retention and pread bounds");
}
