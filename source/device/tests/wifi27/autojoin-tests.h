/* SPDX-License-Identifier: GPL-2.0-only */
static void secret_empty(void)
{
    const unsigned char *p = (const void *)&auto_request;
    for (size_t i = 0; i < sizeof(auto_request); i++) assert(!p[i]);
}
static void reset(void)
{
    auto_prepared = auto_state = auto_scans = auto_rows_lock = 0;
    auto_rearm_enabled = auto_off_completed = 0;
    rearm_missing = 1; rearm_value = 0; rearm_size = 4;
    auto_error = 0; auto_next = auto_deadline = 0;
    memset(&auto_request, 0, sizeof(auto_request)); memset(auto_rows, 0, sizeof(auto_rows));
    memset(&test_info, 0, sizeof(test_info)); memset(&test_network, 0, sizeof(test_network));
    has_bss = requests = scans = 0; request_error = 0;
}
int main(void)
{
    const char config[] = "test\nexample-password\n";
    file_size = sizeof(config) - 1; memcpy(sample, config, file_size);
    assert(SHA256(sample, file_size, digest_input));
    digest_missing = 1; assert(!nezha_wifi_auto_prepare() && auto_prepared && auto_state == AutoDisabled && !opens);
    reset(); digest_missing = 0;
    digest_size = 31; assert(nezha_wifi_auto_prepare() == EINVAL && !opens); digest_size = 32;
    open_error = ENOENT; assert(nezha_wifi_auto_prepare() == ENOENT && !auto_prepared); open_error = 0;
    wrong_type = 1; assert(nezha_wifi_auto_prepare() == EINVAL && !reads && opens == closes); wrong_type = 0;
    file_size = sizeof(sample) + 1; assert(nezha_wifi_auto_prepare() == EINVAL && !reads && opens == closes); file_size = sizeof(config) - 1;
    short_read = 1; assert(nezha_wifi_auto_prepare() == EIO && opens == closes); short_read = 0;
    close_error = EIO; assert(nezha_wifi_auto_prepare() == EIO && opens == closes); close_error = 0;
    digest_input[0] ^= 1; assert(nezha_wifi_auto_prepare() == EAUTH && opens == closes); digest_input[0] ^= 1;
    secret_empty(); assert(!auto_prepared);
    assert(!nezha_wifi_auto_prepare() && auto_state == AutoSearching && opens == closes);
    unsigned old_opens = opens; assert(!nezha_wifi_auto_prepare() && opens == old_opens);
    test_info.state = PeachNetReady;
    nezha_wifi_auto_tick(1); assert(scans == 1 && !requests && auto_state == AutoSearching);
    has_bss = 1; request_error = EBUSY;
    nezha_wifi_auto_tick(6000001); assert(!requests && auto_request.passphrase_bytes == 16);
    request_error = 0; nezha_wifi_auto_tick(12000001);
    assert(requests == 1 && auto_state == AutoQueued && delivered.passphrase_bytes == 16); secret_empty();
    test_info.state = PeachNetHandshake; nezha_wifi_auto_tick(18000001); assert(auto_state == AutoQueued);
    test_info.state = PeachNetOnline; test_network.dhcp_ack = 1;
    memcpy(test_network.offered, "\x0a\x00\x00\x02", 4);
    nezha_wifi_auto_tick(24000001); assert(auto_state == AutoLink); /* ACK does not install IPv4. */
    memcpy(test_network.ipv4, test_network.offered, 4); test_network.valid_ipv4 = 1;
    nezha_wifi_auto_tick(30000001); assert(auto_state == AutoIp);
    char rows[4][120]; memset(rows, 0xa5, sizeof(rows));
    assert(native_wifi27_screen_rows(rows, 2) == 2 && (unsigned char)rows[2][0] == 0xa5);
    assert(strstr(rows[0], "system-IP") && strstr(rows[0], "10.0.0.2"));
    assert(!strstr(rows[0], "password") && !strstr(rows[1], "password"));
    auto_rows_lock = 1; assert(!native_wifi27_screen_rows(rows, 4)); auto_rows_lock = 0;
    test_info.state = PeachNetOff; nezha_wifi_auto_tick(36000001); assert(auto_state == AutoStopped && requests == 1); secret_empty();
    old_opens = opens;
    nezha_wifi_auto_radio_complete(0, 0); nezha_wifi_auto_radio_complete(1, 0);
    assert(opens == old_opens && requests == 1 && auto_state == AutoStopped);
    reset(); assert(!nezha_wifi_auto_prepare()); test_info.state = PeachNetScanning;
    nezha_wifi_auto_tick(1); nezha_wifi_auto_tick(180000002);
    assert(auto_state == AutoFailed && auto_error == ETIMEDOUT && !requests); secret_empty();
    reset(); assert(!nezha_wifi_auto_prepare()); has_bss = 1; test_info.state = PeachNetReady;
    request_error = ENETDOWN; nezha_wifi_auto_tick(1); assert(auto_state == AutoFailed); secret_empty();
    reset(); assert(!nezha_wifi_auto_prepare()); has_bss = 1; test_info.state = PeachNetReady;
    nezha_wifi_auto_tick(1); test_info.error = ECONNREFUSED;
    nezha_wifi_auto_tick(6000001); assert(auto_state == AutoFailed && auto_error == ECONNREFUSED && requests == 1); secret_empty();
    /* Rearm is opt-in, accepts only real successful off/on completions, and
     * revalidates the original local input instead of caching a password. */
    reset(); rearm_missing = 0; rearm_value = 2;
    old_opens = opens; assert(nezha_wifi_auto_prepare() == EINVAL && opens == old_opens);
    rearm_value = 1; rearm_size = 3;
    assert(nezha_wifi_auto_prepare() == EINVAL && opens == old_opens);
    rearm_size = 4; assert(!nezha_wifi_auto_prepare());
    has_bss = 1; test_info.state = PeachNetReady;
    nezha_wifi_auto_tick(1); assert(requests == 1 && auto_state == AutoQueued); secret_empty();
    old_opens = opens;
    nezha_wifi_auto_radio_complete(1, 0); /* No off completion: no replay. */
    assert(opens == old_opens && requests == 1);
    nezha_wifi_auto_radio_complete(0, EIO); nezha_wifi_auto_radio_complete(1, 0);
    assert(opens == old_opens && requests == 1);
    nezha_wifi_auto_radio_complete(0, 0);
    assert(auto_state == AutoStopped && auto_off_completed); secret_empty();
    test_info.state = PeachNetOff; nezha_wifi_auto_tick(6000001);
    assert(requests == 1 && opens == old_opens); /* Radio remains off. */
    nezha_wifi_auto_radio_complete(1, EIO);
    assert(auto_state == AutoFailed && !auto_off_completed && opens == old_opens);
    nezha_wifi_auto_radio_complete(0, 0); nezha_wifi_auto_radio_complete(1, 0);
    assert(auto_state == AutoSearching && opens == old_opens + 1 && !auto_off_completed);
    test_info.state = PeachNetReady; test_info.error = 0;
    nezha_wifi_auto_tick(12000001);
    assert(requests == 2 && auto_state == AutoQueued); secret_empty();
    old_opens = opens;
    nezha_wifi_auto_radio_complete(1, 0); nezha_wifi_auto_radio_complete(2, 0);
    assert(opens == old_opens && requests == 2);
    test_info.state = PeachNetRecovering; nezha_wifi_auto_tick(18000001);
    test_info.state = PeachNetReady; nezha_wifi_auto_tick(24000001);
    assert(opens == old_opens && requests == 2); /* Disconnect alone is not off/on. */
    nezha_wifi_auto_radio_complete(0, 0); digest_input[0] ^= 1;
    nezha_wifi_auto_radio_complete(1, 0);
    assert(auto_state == AutoFailed && auto_error == EAUTH && opens == old_opens + 1);
    nezha_wifi_auto_tick(30000001); nezha_wifi_auto_radio_complete(1, 0);
    assert(requests == 2 && opens == old_opens + 1); secret_empty();
    digest_input[0] ^= 1;
    assert(opens == closes);
    puts("PASS production RAM loader/autojoin: pinned digest, bounded reads/scans, real status gates, one accepted join, zeroed password, no power-off override, nonblocking screen rows");
}
