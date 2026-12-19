// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lock-free integer sysctl export for nezha SSC accel/gyro/mag/pressure samples.
// Exposes hw.sensors.sample, hw.sensors.mag, hw.sensors.pressure (read-only) so
// userland CoreMotion/CoreLocation bridges can read real compass & barometer
// values without AppleSPUFastpathDriverUserClient.
#include "NezhaSensors.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#ifndef NEZHA_SENSOR_SYSCTL_HOST
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <kern/locks.h>
#else
#include <stdio.h>
#endif

typedef struct {
    uint32_t seq;
    uint64_t host_time;
    int32_t accel_mg[3];    // Apple sign: face-up = (0, 0, -1000)
    int32_t gyro_mrad[3];   // milli-rad/s
    bool has_gyro;
    int32_t mag_mut[3];     // milli-uT (bias-removed when available)
    int32_t mag_raw_mut[3]; // milli-uT (raw SEE field)
    int32_t mag_status;     // -1 none, 0..3
    bool has_mag_raw;
    int32_t pressure_pa;    // Pascals, -1 if unavailable
} NezhaSensorSnapshot;

static NezhaSensorSnapshot g_snap = {
    .mag_status = -1,
    .pressure_pa = -1,
};

#ifndef NEZHA_SENSOR_SYSCTL_HOST
static LCK_GRP_DECLARE(g_sensor_sysctl_grp, "nezha-sensor-sysctl");
static LCK_SPIN_DECLARE(g_sensor_sysctl_lock, &g_sensor_sysctl_grp);
#define SNAP_LOCK() lck_spin_lock(&g_sensor_sysctl_lock)
#define SNAP_UNLOCK() lck_spin_unlock(&g_sensor_sysctl_lock)
#else
#define SNAP_LOCK() ((void)0)
#define SNAP_UNLOCK() ((void)0)
#endif

static int32_t q16_scale_round(int32_t q16, int64_t num, int64_t den)
{
    int64_t v = (int64_t)q16 * num;
    int64_t denom = den * 65536LL;
    if (v >= 0) {
        v += denom / 2;
    } else {
        v -= denom / 2;
    }
    int64_t r = v / denom;
    if (r > INT32_MAX) return INT32_MAX;
    if (r < INT32_MIN) return INT32_MIN;
    return (int32_t)r;
}

void nezha_sensor_sysctl_reset(void)
{
    SNAP_LOCK();
    memset(&g_snap, 0, sizeof(g_snap));
    g_snap.mag_status = -1;
    g_snap.pressure_pa = -1;
    SNAP_UNLOCK();
}

void nezha_sensor_sysctl_update(const QsscSample *s)
{
    if (!s || !s->valid) return;
    SNAP_LOCK();
    if (s->kind == QsscAccel) {
        g_snap.seq++;
        if (g_snap.seq == 0) g_snap.seq = 1;
        g_snap.host_time = s->timestamp;
        // SEE accel is upward m/s^2 in Q16.16; Apple convention is -Z for face-up, in milli-g.
        // 1000 / 9.80665 = 100000000 / 980665
        for (unsigned i = 0; i < 3; i++) {
            g_snap.accel_mg[i] = -q16_scale_round(s->value[i], 100000000LL, 980665LL);
        }
    } else if (s->kind == QsscGyro) {
        g_snap.seq++;
        if (g_snap.seq == 0) g_snap.seq = 1;
        g_snap.host_time = s->timestamp;
        for (unsigned i = 0; i < 3; i++) {
            g_snap.gyro_mrad[i] = q16_scale_round(s->value[i], 1000LL, 1LL);
        }
        g_snap.has_gyro = true;
    } else if (s->kind == QsscMag) {
        for (unsigned i = 0; i < 3; i++) {
            g_snap.mag_mut[i] = q16_scale_round(s->value[i], 1000LL, 1LL);
            if (s->has_raw) {
                g_snap.mag_raw_mut[i] = q16_scale_round(s->raw_value[i], 1000LL, 1LL);
            }
        }
        g_snap.mag_status = (int32_t)s->status;
        g_snap.has_mag_raw = s->has_raw;
#ifndef NEZHA_SENSOR_SYSCTL_HOST
        static int32_t last_cal_status = -1;
        if ((int32_t)s->status >= 1 && (int32_t)s->status != last_cal_status) {
            last_cal_status = (int32_t)s->status;
            printf("NEZHA SENSORS MAG_CAL: active status=%d cal=(%d,%d,%d) raw=(%d,%d,%d) mUT\n",
                last_cal_status, g_snap.mag_mut[0], g_snap.mag_mut[1], g_snap.mag_mut[2],
                g_snap.mag_raw_mut[0], g_snap.mag_raw_mut[1], g_snap.mag_raw_mut[2]);
        }
#endif
    } else if (s->kind == QsscPressure) {
        // SEE pressure is hPa (1 hPa = 100 Pa) in Q16.16.
        int32_t pa = q16_scale_round(s->value[0], 100LL, 1LL);
        g_snap.pressure_pa = pa > 0 ? pa : -1;
    }
    SNAP_UNLOCK();
}

int nezha_sensor_sysctl_format_sample(char *buf, size_t cap)
{
    if (!buf || cap == 0) return 0;
    NezhaSensorSnapshot snap;
    SNAP_LOCK();
    snap = g_snap;
    SNAP_UNLOCK();
    if (snap.has_gyro) {
        return snprintf(buf, cap, "%u %llu %d %d %d %d %d %d",
                        snap.seq, (unsigned long long)snap.host_time,
                        snap.accel_mg[0], snap.accel_mg[1], snap.accel_mg[2],
                        snap.gyro_mrad[0], snap.gyro_mrad[1], snap.gyro_mrad[2]);
    }
    return snprintf(buf, cap, "%u %llu %d %d %d",
                    snap.seq, (unsigned long long)snap.host_time,
                    snap.accel_mg[0], snap.accel_mg[1], snap.accel_mg[2]);
}

int nezha_sensor_sysctl_format_mag(char *buf, size_t cap)
{
    if (!buf || cap == 0) return 0;
    NezhaSensorSnapshot snap;
    SNAP_LOCK();
    snap = g_snap;
    SNAP_UNLOCK();
    const int32_t rx = snap.has_mag_raw ? snap.mag_raw_mut[0] : snap.mag_mut[0];
    const int32_t ry = snap.has_mag_raw ? snap.mag_raw_mut[1] : snap.mag_mut[1];
    const int32_t rz = snap.has_mag_raw ? snap.mag_raw_mut[2] : snap.mag_mut[2];
    return snprintf(buf, cap, "%d %d %d %d %d %d %d",
                    snap.mag_mut[0], snap.mag_mut[1], snap.mag_mut[2], snap.mag_status,
                    rx, ry, rz);
}

int32_t nezha_sensor_sysctl_get_pressure_pa(void)
{
    int32_t pa;
    SNAP_LOCK();
    pa = g_snap.pressure_pa;
    SNAP_UNLOCK();
    return pa;
}

#ifndef NEZHA_SENSOR_SYSCTL_HOST
SYSCTL_NODE(_hw, OID_AUTO, sensors, CTLFLAG_RD | CTLFLAG_LOCKED, 0, "nezha SSC sensors");

static int nezha_sensors_sample_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[160];
    int n = nezha_sensor_sysctl_format_sample(buf, sizeof(buf));
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

static int nezha_sensors_mag_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    char buf[128];
    int n = nezha_sensor_sysctl_format_mag(buf, sizeof(buf));
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

static int nezha_sensors_pressure_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
    int32_t pa = nezha_sensor_sysctl_get_pressure_pa();
    return SYSCTL_OUT(req, &pa, sizeof(pa));
}

SYSCTL_PROC(_hw_sensors, OID_AUTO, sample, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, nezha_sensors_sample_sysctl, "A", "nezha SSC accel/gyro sample");
SYSCTL_PROC(_hw_sensors, OID_AUTO, mag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, nezha_sensors_mag_sysctl, "A", "nezha SSC magnetometer (milli-uT)");
SYSCTL_PROC(_hw_sensors, OID_AUTO, pressure, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, nezha_sensors_pressure_sysctl, "I", "nezha SSC barometric pressure (Pa)");
#endif
