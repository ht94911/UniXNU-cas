// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for QcomSscClient magnetometer (mag + optional mag_cal) &
// barometer (pressure 1-float and 2-float) + NezhaSensorSysctl formatting.
#include "QcomSscClient.h"
#include "QcomSscWire.h"
#include "NezhaSensors.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int nezha_sensor_sysctl_format_sample(char *buf, size_t cap);
extern int nezha_sensor_sysctl_format_mag(char *buf, size_t cap);
extern int32_t nezha_sensor_sysctl_get_pressure_pa(void);

static uint32_t f32_bits(float f)
{
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    return u;
}

static size_t put_varint(uint8_t *p, uint64_t v)
{
    size_t n = 0;
    do {
        p[n] = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) p[n] |= 0x80u;
        n++;
    } while (v);
    return n;
}

static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static size_t build_qmi_response(uint16_t txn, uint64_t client_id, uint8_t *out)
{
    // QMI header (7B) + TLV 0x02 result(4B: 0,0) + TLV 0x10 client_id(8B)
    uint8_t *p = out + 7;
    *p++ = 0x02; wr16(p, 4); p += 2; wr16(p, 0); wr16(p + 2, 0); p += 4;
    *p++ = 0x10; wr16(p, 8); p += 2; wr64(p, client_id); p += 8;
    size_t body = (size_t)(p - (out + 7));
    out[0] = 2; // response
    wr16(out + 1, txn);
    wr16(out + 3, 32);
    wr16(out + 5, (uint16_t)body);
    return 7 + body;
}

static size_t build_qmi_indication(uint64_t client_id, QsscUid src, uint32_t msg_id, uint64_t ticks,
                                   const uint8_t *ev_payload, size_t ev_len, uint8_t *out)
{
    uint8_t ev[512];
    size_t e = 0;
    ev[e++] = 0x0d; wr32(ev + e, msg_id); e += 4;
    ev[e++] = 0x11; wr64(ev + e, ticks); e += 8;
    ev[e++] = 0x1a; e += put_varint(ev + e, ev_len);
    if (ev_len) {
        memcpy(ev + e, ev_payload, ev_len); e += ev_len;
    }

    uint8_t pb[640];
    size_t at = 0;
    // field 1: source SUID (len 18)
    pb[at++] = 0x0a; pb[at++] = 18;
    pb[at++] = 0x09; wr64(pb + at, src.low); at += 8;
    pb[at++] = 0x11; wr64(pb + at, src.high); at += 8;
    // field 2: event
    pb[at++] = 0x12; at += put_varint(pb + at, e);
    memcpy(pb + at, ev, e); at += e;

    uint8_t *p = out + 7;
    // TLV 0x01: client_id (8B)
    *p++ = 0x01; wr16(p, 8); p += 2; wr64(p, client_id); p += 8;
    // TLV 0x02: payload (2B len + pb)
    *p++ = 0x02; wr16(p, (uint16_t)(at + 2)); p += 2;
    wr16(p, (uint16_t)at); p += 2;
    memcpy(p, pb, at); p += at;

    size_t body = (size_t)(p - (out + 7));
    out[0] = 4; // indication
    wr16(out + 1, 0);
    wr16(out + 3, 33);
    wr16(out + 5, (uint16_t)body);
    return 7 + body;
}

static size_t encode_suid_event(const char *dtype, const QsscUid *uid, uint8_t *out)
{
    size_t at = 0;
    size_t n = strlen(dtype);
    out[at++] = 0x0a; out[at++] = (uint8_t)n; memcpy(out + at, dtype, n); at += n;
    if (uid) {
        out[at++] = 0x12; out[at++] = 18;
        out[at++] = 0x09; wr64(out + at, uid->low); at += 8;
        out[at++] = 0x11; wr64(out + at, uid->high); at += 8;
    }
    return at;
}

static size_t append_attr_str(uint8_t *out, uint32_t id, const char *s)
{
    uint8_t val[96];
    size_t v = 0;
    size_t slen = strlen(s);
    // AttrValue.values[0].str
    val[v++] = 0x0a; val[v++] = (uint8_t)(slen + 2);
    val[v++] = 0x12; val[v++] = (uint8_t)slen; memcpy(val + v, s, slen); v += slen;
    size_t at = 0;
    uint8_t item[128];
    size_t it = 0;
    item[it++] = 0x08; it += put_varint(item + it, id);
    item[it++] = 0x12; it += put_varint(item + it, v); memcpy(item + it, val, v); it += v;
    out[at++] = 0x0a; at += put_varint(out + at, it); memcpy(out + at, item, it); at += it;
    return at;
}

static size_t append_attr_bool(uint8_t *out, uint32_t id, bool b)
{
    uint8_t val[8] = { 0x0a, 0x02, 0x28, b ? 1 : 0 };
    uint8_t item[16];
    size_t it = 0;
    item[it++] = 0x08; it += put_varint(item + it, id);
    item[it++] = 0x12; item[it++] = 4; memcpy(item + it, val, 4); it += 4;
    size_t at = 0;
    out[at++] = 0x0a; out[at++] = (uint8_t)it; memcpy(out + at, item, it); at += it;
    return at;
}

static size_t append_attr_sint(uint8_t *out, uint32_t id, uint64_t v64)
{
    uint8_t val[16];
    val[0] = 0x0a; val[1] = 9; val[2] = 0x21; wr64(val + 3, v64);
    uint8_t item[32];
    size_t it = 0;
    item[it++] = 0x08; it += put_varint(item + it, id);
    item[it++] = 0x12; item[it++] = 11; memcpy(item + it, val, 11); it += 11;
    size_t at = 0;
    out[at++] = 0x0a; out[at++] = (uint8_t)it; memcpy(out + at, item, it); at += it;
    return at;
}

static size_t append_attr_rate(uint8_t *out, float hz)
{
    uint8_t val[16];
    val[0] = 0x0a; val[1] = 5; val[2] = 0x1d; wr32(val + 3, f32_bits(hz));
    uint8_t item[32];
    size_t it = 0;
    item[it++] = 0x08; it += put_varint(item + it, 6);
    item[it++] = 0x12; item[it++] = 7; memcpy(item + it, val, 7); it += 7;
    size_t at = 0;
    out[at++] = 0x0a; out[at++] = (uint8_t)it; memcpy(out + at, item, it); at += it;
    return at;
}

static size_t encode_vec_event(const float *vals, unsigned count, uint32_t status, uint8_t *out)
{
    size_t at = 0;
    for (unsigned i = 0; i < count; i++) {
        out[at++] = 0x0d;
        wr32(out + at, f32_bits(vals[i]));
        at += 4;
    }
    out[at++] = 0x10;
    at += put_varint(out + at, status);
    return at;
}

static size_t encode_cal_event(const float bias[3], uint32_t status, uint8_t *out)
{
    size_t at = 0;
    for (unsigned i = 0; i < 3; i++) {
        out[at++] = 0x0d;
        wr32(out + at, f32_bits(bias[i]));
        at += 4;
    }
    out[at++] = 0x20;
    at += put_varint(out + at, status);
    return at;
}

typedef struct {
    uint16_t last_txn;
    unsigned sends;
    unsigned samples_seen[QSSC_SENSOR_COUNT];
    QsscSample last_sample[QSSC_SENSOR_COUNT];
} Harness;

static int h_send(void *ctx, QsscEndpoint ep, uint32_t port, const uint8_t *qmi, size_t bytes)
{
    (void)ep; (void)port; (void)bytes;
    Harness *h = ctx;
    h->last_txn = (uint16_t)(qmi[1] | ((uint16_t)qmi[2] << 8));
    h->sends++;
    return QsscOkay;
}

static int h_sample(void *ctx, const QsscSample *s)
{
    Harness *h = ctx;
    h->samples_seen[s->kind]++;
    h->last_sample[s->kind] = *s;
    nezha_sensor_sysctl_update(s);
    return QsscOkay;
}

static int h_state(void *ctx, uint32_t kind, uint64_t epoch, bool ready, int error)
{
    (void)ctx; (void)kind; (void)epoch; (void)ready; (void)error;
    return QsscOkay;
}

static int h_flushed(void *ctx, uint32_t kind, uint64_t epoch, uint64_t serial)
{
    (void)ctx; (void)kind; (void)epoch; (void)serial;
    return QsscOkay;
}

static int h_identity(void *ctx, uint32_t kind, const QsscAttributes *a)
{
    (void)ctx; (void)kind; (void)a;
    return QsscOkay;
}

static void ack_pending(QsscClient *c, Harness *h, uint64_t *now, uint64_t *rcpt)
{
    uint8_t buf[64];
    size_t n = build_qmi_response(h->last_txn, 0x12345678ULL, buf);
    *now += 1000;
    *rcpt += 19200;
    assert(qssc_client_receive(c, 5, 10, buf, n, *now, *rcpt) == QsscOkay);
}

int main(void)
{
    nezha_sensor_sysctl_reset();
    QsscClient c = {0};
    Harness h = {0};
    QsscClientOps ops = { &h, h_send, h_sample, h_state, h_flushed, h_identity, true, true };
    QsscEndpoint ep = { 5, 10, QSSC_IDL_MAJOR };
    QsscClock clk = {0};
    assert(qssc_clock_anchor(&clk, 1, 1000000ULL, 5000000ULL, 1000100ULL, 19200000u, 24000000u) == QsscOkay);

    uint64_t now = 1000000ULL;
    uint64_t rcpt = 1000100ULL;
    assert(qssc_client_begin(&c, &ops, ep, 0x4000, 1, &clk, now) == QsscOkay);

    // Demand mag (50Hz) and pressure (50Hz, which must clamp to barometer max 10Hz).
    QsscDemand d = { .interval_us = 20000, .batch_us = 0, .active = true, .wakeup = false };
    assert(qssc_client_demand(&c, QsscMag, 0, d) == QsscOkay);
    assert(qssc_client_demand(&c, QsscPressure, 0, d) == QsscOkay);

    QsscUid lookup_uid = { QSSC_LOOKUP_WORD, QSSC_LOOKUP_WORD };
    QsscUid mag_cal_uid = { 0x1111ULL, 0x2222ULL };
    QsscUid mag_uid = { 0x3333ULL, 0x4444ULL };
    QsscUid baro_uid = { 0x5555ULL, 0x6666ULL };

    // 1) mag_cal lookup
    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMagCal && c.tx_id == QsscLookupRequest);
    ack_pending(&c, &h, &now, &rcpt);
    uint8_t ev[512], ind[768];
    size_t el = encode_suid_event("mag_cal", &mag_cal_uid, ev);
    size_t il = build_qmi_indication(0x12345678ULL, lookup_uid, QsscLookupEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    // 2) mag_cal attr
    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMagCal && c.tx_id == QsscAttrRequest);
    ack_pending(&c, &h, &now, &rcpt);
    el = 0;
    el += append_attr_str(ev + el, 0, "mag_cal");
    el += append_attr_str(ev + el, 2, "mag_cal");
    el += append_attr_str(ev + el, 5, "sns_cal.proto");
    el += append_attr_bool(ev + el, 3, true);
    el += append_attr_sint(ev + el, 16, 1); // on-change
    il = build_qmi_indication(0x12345678ULL, mag_cal_uid, QsscAttrEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    // 3) mag lookup, attr, enable (optional mag_cal defers OnChangeRequest until mag is streaming!)
    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMag && c.tx_id == QsscLookupRequest);
    ack_pending(&c, &h, &now, &rcpt);
    el = encode_suid_event("mag", &mag_uid, ev);
    il = build_qmi_indication(0x12345678ULL, lookup_uid, QsscLookupEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMag && c.tx_id == QsscAttrRequest);
    ack_pending(&c, &h, &now, &rcpt);
    el = 0;
    el += append_attr_str(ev + el, 0, "ak0991x");
    el += append_attr_str(ev + el, 2, "mag");
    el += append_attr_str(ev + el, 5, "sns_mag.proto");
    el += append_attr_bool(ev + el, 3, true);
    el += append_attr_sint(ev + el, 16, 0);
    el += append_attr_rate(ev + el, 50.0f);
    il = build_qmi_indication(0x12345678ULL, mag_uid, QsscAttrEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMag && c.tx_id == QsscStreamRequest);
    ack_pending(&c, &h, &now, &rcpt);

    // 4) Now that mag is enabled, optional mag_cal subscribes cleanly
    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscMagCal && c.tx_id == QsscOnChangeRequest);
    ack_pending(&c, &h, &now, &rcpt);

    // 5) pressure lookup, attr (max rate 10Hz < 50Hz requested -> must clamp cleanly!), enable
    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscPressure && c.tx_id == QsscLookupRequest);
    ack_pending(&c, &h, &now, &rcpt);
    el = encode_suid_event("pressure", &baro_uid, ev);
    il = build_qmi_indication(0x12345678ULL, lookup_uid, QsscLookupEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscPressure && c.tx_id == QsscAttrRequest);
    ack_pending(&c, &h, &now, &rcpt);
    el = 0;
    el += append_attr_str(ev + el, 0, "bmp585");
    el += append_attr_str(ev + el, 2, "pressure");
    el += append_attr_str(ev + el, 5, "sns_pressure.proto");
    el += append_attr_bool(ev + el, 3, true);
    el += append_attr_sint(ev + el, 16, 0);
    el += append_attr_rate(ev + el, 10.0f);
    il = build_qmi_indication(0x12345678ULL, baro_uid, QsscAttrEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    assert(qssc_client_poll(&c, now) == QsscOkay);
    assert(c.tx_kind == QsscPressure && c.tx_id == QsscStreamRequest);
    ack_pending(&c, &h, &now, &rcpt);

    // 6) Send raw mag BEFORE mag_cal arrives (status 0) -> must still deliver raw field!
    now += 20000; rcpt += 384000;
    float raw_m1[3] = { 120.0f, -50.0f, 30.0f };
    el = encode_vec_event(raw_m1, 3, 0, ev);
    il = build_qmi_indication(0x12345678ULL, mag_uid, QsscSampleEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);
    assert(h.samples_seen[QsscMag] == 1);
    assert(h.last_sample[QsscMag].has_raw);

    // 7) Send mag_cal bias (100, -60, 0), status 3, then next mag sample -> calibrated=(20, 10, 30), raw=(120, -50, 30)
    now += 1000; rcpt += 19200;
    float bias[3] = { 100.0f, -60.0f, 0.0f };
    el = encode_cal_event(bias, 3, ev);
    il = build_qmi_indication(0x12345678ULL, mag_cal_uid, QsscCalibrationEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);

    now += 20000; rcpt += 384000;
    el = encode_vec_event(raw_m1, 3, 1, ev);
    il = build_qmi_indication(0x12345678ULL, mag_uid, QsscSampleEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);
    assert(h.samples_seen[QsscMag] == 2);
    char mag_buf[128];
    nezha_sensor_sysctl_format_mag(mag_buf, sizeof(mag_buf));
    int mx, my, mz, ms, rx, ry, rz;
    assert(sscanf(mag_buf, "%d %d %d %d %d %d %d", &mx, &my, &mz, &ms, &rx, &ry, &rz) == 7);
    assert(mx == 20000 && my == 10000 && mz == 30000 && ms == 3);
    assert(rx == 120000 && ry == -50000 && rz == 30000);

    // 8) Send 1-float barometer sample (1013.25 hPa = 101325 Pa) and 2-float (1005.50 hPa, 26.2 C)
    now += 100000; rcpt += 1920000;
    float p1[1] = { 1013.25f };
    el = encode_vec_event(p1, 1, 3, ev);
    il = build_qmi_indication(0x12345678ULL, baro_uid, QsscSampleEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);
    assert(h.samples_seen[QsscPressure] == 1);
    assert(nezha_sensor_sysctl_get_pressure_pa() == 101325);

    now += 100000; rcpt += 1920000;
    float p2[2] = { 1005.50f, 26.2f };
    el = encode_vec_event(p2, 2, 3, ev);
    il = build_qmi_indication(0x12345678ULL, baro_uid, QsscSampleEvent, rcpt, ev, el, ind);
    assert(qssc_client_receive(&c, 5, 10, ind, il, now, rcpt) == QsscOkay);
    assert(h.samples_seen[QsscPressure] == 2);
    assert(nezha_sensor_sysctl_get_pressure_pa() == 100550);

    // 9) Clean stop & drain
    assert(qssc_client_stop(&c) == QsscOkay);
    for (int i = 0; i < 6; i++) {
        int pr = qssc_client_poll(&c, now);
        if (pr == QsscNoData) break;
        assert(pr == QsscOkay);
        ack_pending(&c, &h, &now, &rcpt);
    }
    assert(qssc_client_drained(&c));
    printf("PASS sensors_mag_baro_test (mag+mag_cal+raw+pressure1/2+rate-clamp+sysctl+drain)\n");
    return 0;
}
