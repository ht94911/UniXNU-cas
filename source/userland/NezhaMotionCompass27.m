// SPDX-License-Identifier: BSD-2-Clause-Patent
// NezhaMotionCompass27.m — Compass (Magnetometer + CLLocationManager Heading)
// and Barometer (CMAltimeter) userland bridge reading kernel hw.sensors.* sysctls.
// Cleanly adapted from ios-hyper/components/sensors/motion.m for nezha iOS 27.
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct {
    double t;            // seconds since boot
    double a[3];         // g (Apple sign: face-up = 0,0,-1)
    double w[3];         // rad/s
    bool has_w;
    double m[3];         // uT (calibrated)
    int m_status;        // -1 none, 0..3
    double heading;      // degrees 0..360 magnetic north, -1 unknown
    double pressure_kpa; // kPa, -1 unknown
} NezhaMotionState;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NezhaMotionState g_state = {
    .m_status = -1,
    .heading = -1.0,
    .pressure_kpa = -1.0,
};
static double g_ticks_to_s = 0.0;
static unsigned g_users = 0;
static bool g_sampler_started = false;
static pthread_t g_sampler_thread;
static double g_sample_interval = 0.02;
static uint32_t g_last_seq = 0;
static double g_last_t = 0.0;

// 26-bin 3D sphere-fit hard-iron calibration for raw magnetometer
#define NEZHA_CAL_BINS 26
static double g_cal_dir[NEZHA_CAL_BINS][3];
static double g_cal_raw[NEZHA_CAL_BINS][3];
static bool g_cal_have[NEZHA_CAL_BINS];
static double g_cal_b[3];
static double g_cal_r = 0.0;
static int g_cal_q = -1;
static int g_cal_check_n = 0;
static int g_cal_check_bad = 0;
static double g_cal_fit_t = 0.0;
static double g_cal_last_raw[3];
static char g_cal_path[1024];

static double g_lp_g[3];
static double g_lp_m[3];
static double g_fused_h = -1.0;
static double g_trust_t = 0.0;
static bool g_lp_ok = false;

static bool read_sysctl_text(const char *name, char *buf, size_t size)
{
    size_t len = size - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0) return false;
    buf[len < size ? len : size - 1] = '\0';
    return true;
}

static void cal_save(void)
{
    if (!g_cal_path[0]) return;
    FILE *f = fopen(g_cal_path, "w");
    if (!f) return;
    fprintf(f, "%.3f %.3f %.3f %.3f %d\n", g_cal_b[0], g_cal_b[1], g_cal_b[2], g_cal_r, g_cal_q);
    fclose(f);
}

static void cal_init(void)
{
    int n = 0;
    for (int i = -1; i <= 1; i++) {
        for (int j = -1; j <= 1; j++) {
            for (int k = -1; k <= 1; k++) {
                if (!i && !j && !k) continue;
                double l = sqrt((double)(i * i + j * j + k * k));
                g_cal_dir[n][0] = i / l;
                g_cal_dir[n][1] = j / l;
                g_cal_dir[n][2] = k / l;
                n++;
            }
        }
    }
    NSString *home = NSHomeDirectory();
    if (!home) return;
    snprintf(g_cal_path, sizeof(g_cal_path), "%s/Library/Caches/nezha-compass.txt", home.fileSystemRepresentation);
    FILE *f = fopen(g_cal_path, "r");
    if (!f) return;
    double b0, b1, b2, r;
    int q;
    if (fscanf(f, "%lf %lf %lf %lf %d", &b0, &b1, &b2, &r, &q) == 5 && r >= 25.0 && r <= 75.0 && q >= 1 && q <= 3) {
        g_cal_b[0] = b0; g_cal_b[1] = b1; g_cal_b[2] = b2;
        g_cal_r = r;
        g_cal_q = q;
    }
    fclose(f);
}

static bool solve_4x4(double A[4][4], double rhs[4], double x[4])
{
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int row = col + 1; row < 4; row++) {
            if (fabs(A[row][col]) > fabs(A[piv][col])) piv = row;
        }
        if (fabs(A[piv][col]) < 1e-12) return false;
        if (piv != col) {
            for (int j = col; j < 4; j++) { double tmp = A[col][j]; A[col][j] = A[piv][j]; A[piv][j] = tmp; }
            double tmp = rhs[col]; rhs[col] = rhs[piv]; rhs[piv] = tmp;
        }
        for (int row = col + 1; row < 4; row++) {
            double f = A[row][col] / A[col][col];
            for (int j = col; j < 4; j++) A[row][j] -= f * A[col][j];
            rhs[row] -= f * rhs[col];
        }
    }
    for (int row = 3; row >= 0; row--) {
        double s = rhs[row];
        for (int j = row + 1; j < 4; j++) s -= A[row][j] * x[j];
        x[row] = s / A[row][row];
    }
    return true;
}

static void cal_fit(double t)
{
    int n = 0;
    double mn[3] = { 1e9, 1e9, 1e9 }, mx[3] = { -1e9, -1e9, -1e9 };
    double A[4][4] = {{0}};
    double rhs[4] = {0};
    for (int i = 0; i < NEZHA_CAL_BINS; i++) {
        if (!g_cal_have[i]) continue;
        n++;
        double x = g_cal_raw[i][0], y = g_cal_raw[i][1], z = g_cal_raw[i][2];
        double v[4] = { 2.0 * x, 2.0 * y, 2.0 * z, 1.0 };
        double yv = x * x + y * y + z * z;
        for (int r = 0; r < 4; r++) {
            rhs[r] += v[r] * yv;
            for (int c = 0; c < 4; c++) A[r][c] += v[r] * v[c];
        }
        for (int k = 0; k < 3; k++) {
            if (g_cal_raw[i][k] < mn[k]) mn[k] = g_cal_raw[i][k];
            if (g_cal_raw[i][k] > mx[k]) mx[k] = g_cal_raw[i][k];
        }
    }
    if (n < 9) return;
    if ((mx[0] - mn[0]) < 20.0 || (mx[1] - mn[1]) < 20.0 || (mx[2] - mn[2]) < 20.0) return;
    double sol[4] = {0};
    if (!solve_4x4(A, rhs, sol)) return;
    double b[3] = { sol[0], sol[1], sol[2] };
    double r2 = sol[3] + b[0] * b[0] + b[1] * b[1] + b[2] * b[2];
    if (r2 <= 0.0) return;
    double r = sqrt(r2);
    double e2 = 0.0;
    for (int i = 0; i < NEZHA_CAL_BINS; i++) {
        if (!g_cal_have[i]) continue;
        double dx = g_cal_raw[i][0] - b[0];
        double dy = g_cal_raw[i][1] - b[1];
        double dz = g_cal_raw[i][2] - b[2];
        double e = sqrt(dx * dx + dy * dy + dz * dz) - r;
        e2 += e * e;
    }
    double rms = sqrt(e2 / (double)n);
    if (r < 25.0 || r > 75.0 || rms > 0.08 * r) return;
    int q = (n >= 14 && rms < 0.04 * r) ? 3 : (n >= 11 && rms < 0.06 * r) ? 2 : 1;
    if (q < g_cal_q && (t - g_cal_fit_t) < 60.0) return;
    memcpy(g_cal_b, b, sizeof(b));
    g_cal_r = r;
    g_cal_q = q;
    g_cal_fit_t = t;
    g_cal_check_n = 30;
    if (q >= 2) cal_save();
}

static bool cal_sample(const double raw[3], const double hub_m[3], int hub_status, double t, double out_m[3], int *out_q)
{
    if (raw[0] != g_cal_last_raw[0] || raw[1] != g_cal_last_raw[1] || raw[2] != g_cal_last_raw[2]) {
        memcpy(g_cal_last_raw, raw, sizeof(g_cal_last_raw));
        double c[3];
        bool have_c = false;
        if (g_cal_q >= 1) {
            memcpy(c, g_cal_b, sizeof(c));
            have_c = true;
        } else if (hub_status >= 1) {
            for (int k = 0; k < 3; k++) c[k] = raw[k] - hub_m[k];
            have_c = true;
        }
        if (have_c) {
            double d[3] = { raw[0] - c[0], raw[1] - c[1], raw[2] - c[2] };
            double dn = sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (dn > 10.0 && dn < 150.0) {
                int best = 0;
                double bd = -2.0;
                for (int i = 0; i < NEZHA_CAL_BINS; i++) {
                    double v = (d[0] * g_cal_dir[i][0] + d[1] * g_cal_dir[i][1] + d[2] * g_cal_dir[i][2]) / dn;
                    if (v > bd) { bd = v; best = i; }
                }
                bool fresh = !g_cal_have[best];
                memcpy(g_cal_raw[best], raw, sizeof(g_cal_raw[best]));
                g_cal_have[best] = true;
                if (fresh || (t - g_cal_fit_t) > 5.0) cal_fit(t);
            }
        }
        if (g_cal_q >= 1 && g_cal_check_n < 30) {
            double e[3] = { raw[0] - g_cal_b[0], raw[1] - g_cal_b[1], raw[2] - g_cal_b[2] };
            double en = sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
            if (fabs(en - g_cal_r) > 0.25 * g_cal_r) g_cal_check_bad++;
            if (++g_cal_check_n == 30 && g_cal_check_bad > 10) g_cal_q = -1;
        }
    }
    if (g_cal_q < 1) return false;
    for (int k = 0; k < 3; k++) out_m[k] = raw[k] - g_cal_b[k];
    *out_q = g_cal_q;
    return true;
}

static double heading_of(const double a[3], const double m[3])
{
    double up[3] = { -a[0], -a[1], -a[2] };
    double e[3] = { m[1] * up[2] - m[2] * up[1], m[2] * up[0] - m[0] * up[2], m[0] * up[1] - m[1] * up[0] };
    double en = sqrt(e[0] * e[0] + e[1] * e[1] + e[2] * e[2]);
    double un = sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
    if (en < 1e-6 || un < 1e-6) return -1.0;
    for (int i = 0; i < 3; i++) { e[i] /= en; up[i] /= un; }
    double n[3] = { up[1] * e[2] - up[2] * e[1], up[2] * e[0] - up[0] * e[2], up[0] * e[1] - up[1] * e[0] };
    double h = atan2(e[1], n[1]) * 180.0 / M_PI;
    return h < 0.0 ? h + 360.0 : h;
}

static double wrap180(double d)
{
    d = fmod(d + 540.0, 360.0);
    return d - 180.0;
}

static void update_heading(NezhaMotionState *s, double dt, int ms)
{
    if (!g_lp_ok) dt = 0.0;
    double ka = dt > 0.0 ? dt / (0.20 + dt) : 1.0;
    double km = dt > 0.0 ? dt / (0.12 + dt) : 1.0;
    for (int i = 0; i < 3; i++) {
        g_lp_g[i] += ka * (s->a[i] - g_lp_g[i]);
        if (ms >= 0) g_lp_m[i] += km * (s->m[i] - g_lp_m[i]);
    }
    g_lp_ok = true;
    if (ms < 0) { g_fused_h = -1.0; s->heading = -1.0; return; }
    double raw = heading_of(g_lp_g, g_lp_m);
    double mn = sqrt(g_lp_m[0] * g_lp_m[0] + g_lp_m[1] * g_lp_m[1] + g_lp_m[2] * g_lp_m[2]);
    double gn = sqrt(g_lp_g[0] * g_lp_g[0] + g_lp_g[1] * g_lp_g[1] + g_lp_g[2] * g_lp_g[2]);
    bool trust = (raw >= 0.0) && (mn > 15.0) && (mn < 90.0);
    if (g_fused_h < 0.0) {
        if (trust) g_fused_h = raw;
    } else {
        if (s->has_w && dt > 0.0 && gn > 1e-3) {
            double up_rate = -(s->w[0] * g_lp_g[0] + s->w[1] * g_lp_g[1] + s->w[2] * g_lp_g[2]) / gn;
            g_fused_h -= up_rate * dt * 180.0 / M_PI;
        }
        if (trust && dt > 0.0) {
            double err = wrap180(raw - g_fused_h);
            double tau = fabs(err) > 45.0 ? 0.15 : (s->has_w ? 0.8 : 0.25);
            g_fused_h += err * dt / (tau + dt);
        }
        g_fused_h = fmod(g_fused_h + 720.0, 360.0);
    }
    if (trust) g_trust_t = s->t;
    s->heading = (g_fused_h >= 0.0 && (s->t - g_trust_t) <= 10.0) ? g_fused_h : -1.0;
}

static void poll_once(void)
{
    char text[160];
    unsigned seq = 0;
    unsigned long long when = 0;
    int ax = 0, ay = 0, az = -1000, gx = 0, gy = 0, gz = 0;
    int got = 0;
    if (read_sysctl_text("hw.sensors.sample", text, sizeof(text))) {
        got = sscanf(text, "%u %llu %d %d %d %d %d %d", &seq, &when, &ax, &ay, &az, &gx, &gy, &gz);
    }
    int mx = 0, my = 0, mz = 0, ms = -1, rx = 0, ry = 0, rz = 0, mgot = 0;
    char mtext[128];
    if (read_sysctl_text("hw.sensors.mag", mtext, sizeof(mtext))) {
        mgot = sscanf(mtext, "%d %d %d %d %d %d %d", &mx, &my, &mz, &ms, &rx, &ry, &rz);
    }
    int32_t pa = -1;
    size_t plen = sizeof(pa);
    if (sysctlbyname("hw.sensors.pressure", &pa, &plen, NULL, 0) != 0) pa = -1;

    double now_t = (when > 0) ? (when * g_ticks_to_s) : ((double)mach_absolute_time() * g_ticks_to_s);

    pthread_mutex_lock(&g_lock);
    NezhaMotionState *s = &g_state;
    if (got >= 5 && seq != 0) {
        s->a[0] = ax / 1000.0; s->a[1] = ay / 1000.0; s->a[2] = az / 1000.0;
        s->has_w = (got >= 8);
        if (s->has_w) {
            s->w[0] = gx / 1000.0; s->w[1] = gy / 1000.0; s->w[2] = gz / 1000.0;
        }
    }
    if (mgot >= 4 && ms >= 0) {
        s->m[0] = mx / 1000.0; s->m[1] = my / 1000.0; s->m[2] = mz / 1000.0;
    }
    if (mgot == 7 && (rx | ry | rz) != 0) {
        double raw[3] = { rx / 1000.0, ry / 1000.0, rz / 1000.0 };
        double own[3];
        int q = -1;
        if (cal_sample(raw, s->m, ms, now_t, own, &q)) {
            memcpy(s->m, own, sizeof(own));
            ms = q;
        }
    }
    s->m_status = ms;
    s->pressure_kpa = (pa > 0) ? ((double)pa / 1000.0) : -1.0;

    double dt = (g_last_t > 0.0) ? (now_t - g_last_t) : 0.0;
    if (dt < 0.0 || dt > 0.5) dt = 0.0;
    g_last_t = now_t;
    g_last_seq = seq;
    s->t = now_t;
    update_heading(s, dt, ms);
    pthread_mutex_unlock(&g_lock);
}

static void *sampler_loop(void *arg)
{
    (void)arg;
    pthread_setname_np("nezha-compass-baro");
    for (;;) {
        pthread_mutex_lock(&g_lock);
        bool run = (g_users > 0);
        double iv = g_sample_interval;
        pthread_mutex_unlock(&g_lock);
        if (run) poll_once();
        usleep(run ? (useconds_t)(fmax(iv, 0.01) * 1e6) : 200000);
    }
    return NULL;
}

static void want_sampler(double interval)
{
    pthread_mutex_lock(&g_lock);
    g_users++;
    if (interval > 0.0 && interval < g_sample_interval) g_sample_interval = interval;
    if (!g_sampler_started) {
        g_sampler_started = true;
        pthread_create(&g_sampler_thread, NULL, sampler_loop, NULL);
    }
    pthread_mutex_unlock(&g_lock);
    poll_once();
}

static void unwant_sampler(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_users > 0 && --g_users == 0) g_sample_interval = 0.02;
    pthread_mutex_unlock(&g_lock);
}

static NezhaMotionState get_snapshot(void)
{
    pthread_mutex_lock(&g_lock);
    NezhaMotionState s = g_state;
    pthread_mutex_unlock(&g_lock);
    return s;
}

static void hook_method(Class c, const char *sel_name, id block, const char *types)
{
    SEL s = sel_registerName(sel_name);
    IMP imp = imp_implementationWithBlock(block);
    Method m = class_getInstanceMethod(c, s);
    if (m) method_setImplementation(m, imp);
    else class_addMethod(c, s, imp, types);
}

static void hook_class_method(Class c, const char *sel_name, id block, const char *types)
{
    hook_method(object_getClass(c), sel_name, block, types);
}

// --- Data Objects ---
@interface NezhaMagData : CMMagnetometerData { @public CMMagneticField field; NSTimeInterval ts; } @end
@implementation NezhaMagData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
- (CMMagneticField)magneticField { return field; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface NezhaAltitudeData : CMAltitudeData { @public NSNumber *alt, *press; NSTimeInterval ts; } @end
@implementation NezhaAltitudeData
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
- (NSNumber *)relativeAltitude { return alt; }
- (NSNumber *)pressure { return press; }
- (NSTimeInterval)timestamp { return ts; }
@end

@interface NezhaHeading : CLHeading { @public double magH, acc, x, y, z; NSDate *ts; } @end
@implementation NezhaHeading
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
- (CLLocationDirection)magneticHeading { return magH; }
- (CLLocationDirection)trueHeading { return magH; }
- (CLLocationDirection)headingAccuracy { return acc; }
- (CLHeadingComponentValue)x { return x; }
- (CLHeadingComponentValue)y { return y; }
- (CLHeadingComponentValue)z { return z; }
- (NSDate *)timestamp { return ts; }
@end

// --- CMAltimeter ---
static const void *kAltKey = &kAltKey;
@interface NezhaAltBox : NSObject { @public dispatch_source_t timer; double p0; bool on; } @end
@implementation NezhaAltBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant_sampler(); }
@end

static void install_altimeter_hooks(void)
{
    Class c = objc_getClass("CMAltimeter");
    if (!c) return;
    hook_class_method(c, "isRelativeAltitudeAvailable", ^BOOL(id self) {
        (void)self;
        int32_t pa = -1;
        size_t len = sizeof(pa);
        return (sysctlbyname("hw.sensors.pressure", &pa, &len, NULL, 0) == 0 && pa > 0);
    }, "B@:");
    hook_method(c, "startRelativeAltitudeUpdatesToQueue:withHandler:", ^void(id self, NSOperationQueue *q, id h) {
        NezhaAltBox *b = objc_getAssociatedObject(self, kAltKey);
        if (!b) { b = [[NezhaAltBox alloc] init]; objc_setAssociatedObject(self, kAltKey, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (!b->on) { want_sampler(0.1); b->on = true; }
        b->p0 = 0.0;
        id handler = [h copy];
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 200000000ull, 20000000ull);
        dispatch_source_set_event_handler(t, ^{
            NezhaMotionState s = get_snapshot();
            if (s.pressure_kpa <= 0.0) return;
            if (b->p0 <= 0.0) b->p0 = s.pressure_kpa;
            double rel_m = 44330.0 * (1.0 - pow(s.pressure_kpa / b->p0, 0.1903));
            NezhaAltitudeData *d = [NezhaAltitudeData alloc];
            d->alt = @(rel_m);
            d->press = @(s.pressure_kpa);
            d->ts = s.t;
            [q addOperationWithBlock:^{ ((void (^)(CMAltitudeData *, NSError *))handler)(d, nil); }];
        });
        b->timer = t;
        dispatch_resume(t);
    }, "v@:@@?");
    hook_method(c, "stopRelativeAltitudeUpdates", ^void(id self) {
        NezhaAltBox *b = objc_getAssociatedObject(self, kAltKey);
        if (!b) return;
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (b->on) { unwant_sampler(); b->on = false; }
    }, "v@:");
}

// --- CLLocationManager Heading ---
static const void *kHeadKey = &kHeadKey;
@interface NezhaHeadBox : NSObject { @public dispatch_source_t timer; NezhaHeading *last; bool on; } @end
@implementation NezhaHeadBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant_sampler(); }
@end

static void install_heading_hooks(void)
{
    Class c = objc_getClass("CLLocationManager");
    if (!c) return;
    hook_class_method(c, "headingAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
    hook_method(c, "heading", ^CLHeading *(id self) {
        NezhaHeadBox *b = objc_getAssociatedObject(self, kHeadKey);
        return b ? b->last : nil;
    }, "@@:");
    hook_method(c, "startUpdatingHeading", ^void(id self) {
        NezhaHeadBox *b = objc_getAssociatedObject(self, kHeadKey);
        if (!b) { b = [[NezhaHeadBox alloc] init]; objc_setAssociatedObject(self, kHeadKey, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (!b->on) { want_sampler(0.05); b->on = true; }
        __weak id weakSelf = self;
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(t, DISPATCH_TIME_NOW, 50000000ull, 10000000ull);
        dispatch_source_set_event_handler(t, ^{
            id mgr = weakSelf;
            if (!mgr) return;
            NezhaMotionState s = get_snapshot();
            if (s.heading < 0.0) return;
            NezhaHeading *h = [NezhaHeading alloc];
            h->magH = s.heading;
            h->acc = (s.m_status >= 3) ? 5.0 : (s.m_status == 2) ? 15.0 : 25.0;
            h->x = s.m[0]; h->y = s.m[1]; h->z = s.m[2];
            h->ts = [NSDate date];
            b->last = h;
            id del = ((id (*)(id, SEL))objc_msgSend)(mgr, @selector(delegate));
            if (del && [del respondsToSelector:@selector(locationManager:didUpdateHeading:)]) {
                ((void (*)(id, SEL, id, id))objc_msgSend)(del, @selector(locationManager:didUpdateHeading:), mgr, h);
            }
        });
        b->timer = t;
        dispatch_resume(t);
    }, "v@:");
    hook_method(c, "stopUpdatingHeading", ^void(id self) {
        NezhaHeadBox *b = objc_getAssociatedObject(self, kHeadKey);
        if (!b) return;
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (b->on) { unwant_sampler(); b->on = false; }
    }, "v@:");
}

// --- CMMotionManager Magnetometer ---
static const void *kMagKey = &kMagKey;
@interface NezhaMagBox : NSObject { @public dispatch_source_t timer; double iv; bool on; } @end
@implementation NezhaMagBox
- (void)dealloc { if (timer) dispatch_source_cancel(timer); if (on) unwant_sampler(); }
@end

static void install_mag_hooks(void)
{
    Class c = objc_getClass("CMMotionManager");
    if (!c) return;
    hook_method(c, "isMagnetometerAvailable", ^BOOL(id self) { (void)self; return YES; }, "B@:");
    hook_method(c, "isMagnetometerActive", ^BOOL(id self) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        return b ? b->on : NO;
    }, "B@:");
    hook_method(c, "magnetometerUpdateInterval", ^NSTimeInterval(id self) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        return b ? b->iv : 0.02;
    }, "d@:");
    hook_method(c, "setMagnetometerUpdateInterval:", ^void(id self, NSTimeInterval iv) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        if (!b) { b = [[NezhaMagBox alloc] init]; b->iv = 0.02; objc_setAssociatedObject(self, kMagKey, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        b->iv = (iv > 0.005) ? iv : 0.02;
    }, "v@:d");
    hook_method(c, "magnetometerData", ^CMMagnetometerData *(id self) {
        (void)self;
        NezhaMotionState s = get_snapshot();
        NezhaMagData *d = [NezhaMagData alloc];
        d->field = (CMMagneticField){ s.m[0], s.m[1], s.m[2] };
        d->ts = s.t;
        return d;
    }, "@@:");
    hook_method(c, "startMagnetometerUpdates", ^void(id self) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        if (!b) { b = [[NezhaMagBox alloc] init]; b->iv = 0.02; objc_setAssociatedObject(self, kMagKey, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        if (!b->on) { want_sampler(b->iv); b->on = true; }
    }, "v@:");
    hook_method(c, "startMagnetometerUpdatesToQueue:withHandler:", ^void(id self, NSOperationQueue *q, id h) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        if (!b) { b = [[NezhaMagBox alloc] init]; b->iv = 0.02; objc_setAssociatedObject(self, kMagKey, b, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (!b->on) { want_sampler(b->iv); b->on = true; }
        id handler = [h copy];
        uint64_t ns = (uint64_t)(fmax(b->iv, 0.01) * 1e9);
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
            dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), ns, ns / 10);
        dispatch_source_set_event_handler(t, ^{
            NezhaMotionState s = get_snapshot();
            NezhaMagData *d = [NezhaMagData alloc];
            d->field = (CMMagneticField){ s.m[0], s.m[1], s.m[2] };
            d->ts = s.t;
            [q addOperationWithBlock:^{ ((void (^)(CMMagnetometerData *, NSError *))handler)(d, nil); }];
        });
        b->timer = t;
        dispatch_resume(t);
    }, "v@:@@?");
    hook_method(c, "stopMagnetometerUpdates", ^void(id self) {
        NezhaMagBox *b = objc_getAssociatedObject(self, kMagKey);
        if (!b) return;
        if (b->timer) { dispatch_source_cancel(b->timer); b->timer = nil; }
        if (b->on) { unwant_sampler(); b->on = false; }
    }, "v@:");
}

__attribute__((constructor))
static void nezha_motion_compass_init(void)
{
    char probe[64];
    if (!read_sysctl_text("hw.sensors.mag", probe, sizeof(probe))) {
        return; // Older kernel without hw.sensors.* sysctls; keep Apple defaults.
    }
    mach_timebase_info_data_t tb = {0};
    mach_timebase_info(&tb);
    g_ticks_to_s = (tb.denom != 0) ? ((double)tb.numer / (double)tb.denom * 1e-9) : (1.0 / 24e6);
    cal_init();
    install_altimeter_hooks();
    install_heading_hooks();
    install_mag_hooks();
}
