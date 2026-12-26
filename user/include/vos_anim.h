// vos_anim.h - Header-only C11 animation helpers mirroring user/display/anim.vl
// (analytical damped springs, cubic Bezier curves, linear-light sRGB color mixing).
#ifndef VOS_ANIM_H
#define VOS_ANIM_H

#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    double stiffness;
    double damping;
    double mass;
} vos_spring_spec;

typedef struct {
    double value;
    double target;
    double velocity;
    vos_spring_spec spec;
    double eps;
    double eps_v;
    int settled;
    int reduce_motion;
} vos_spring;

typedef struct {
    double x1, y1, x2, y2;
} vos_bezier;

static inline vos_spring_spec vos_spring_response(double response, double damping_fraction)
{
    const double pi = 3.14159265358979323846;
    if (response < 0.01) response = 0.01;
    if (damping_fraction < 0.0) damping_fraction = 0.0;
    double omega = (2.0 * pi) / response;
    vos_spring_spec s = {omega * omega, 2.0 * damping_fraction * omega, 1.0};
    return s;
}

static inline void vos_spring_init(vos_spring *s, double initial, vos_spring_spec spec)
{
    s->value = initial;
    s->target = initial;
    s->velocity = 0.0;
    s->spec = spec;
    s->eps = 0.001;
    s->eps_v = 0.01;
    s->settled = 1;
    s->reduce_motion = 0;
}

static inline void vos_spring_set_target(vos_spring *s, double target)
{
    if (s->reduce_motion) {
        s->value = s->target = target;
        s->velocity = 0.0;
        s->settled = 1;
        return;
    }
    s->target = target;
    s->settled = 0;
}

static inline double vos_spring_step(vos_spring *s, double dt)
{
    if (s->settled) return s->value;
    if (s->reduce_motion) {
        s->value = s->target;
        s->velocity = 0.0;
        s->settled = 1;
        return s->value;
    }
    if (dt < 0.0) dt = 0.0;
    if (dt > 0.05) dt = 0.05;
    if (dt <= 0.0) return s->value;

    double x0 = s->value - s->target;
    double v0 = s->velocity;
    double m = s->spec.mass > 0.0001 ? s->spec.mass : 1.0;
    double k = s->spec.stiffness > 1.0 ? s->spec.stiffness : 1.0;
    double c = s->spec.damping >= 0.0 ? s->spec.damping : 0.0;
    double w0 = sqrt(k / m);
    double zeta = c / (2.0 * sqrt(k * m));
    double x = 0.0, v = 0.0;

    if (zeta < 0.9999) {
        double wd = w0 * sqrt(1.0 - zeta * zeta);
        double e = exp(-zeta * w0 * dt);
        double a = x0;
        double b = (v0 + zeta * w0 * x0) / wd;
        double cs = cos(wd * dt), sn = sin(wd * dt);
        x = e * (a * cs + b * sn);
        v = e * ((b * wd - a * zeta * w0) * cs - (a * wd + b * zeta * w0) * sn);
    } else if (zeta > 1.0001) {
        double sq = sqrt(zeta * zeta - 1.0);
        double r1 = -w0 * (zeta - sq);
        double r2 = -w0 * (zeta + sq);
        double c2 = (v0 - r1 * x0) / (r2 - r1);
        double c1 = x0 - c2;
        double e1 = exp(r1 * dt), e2 = exp(r2 * dt);
        x = c1 * e1 + c2 * e2;
        v = c1 * r1 * e1 + c2 * r2 * e2;
    } else {
        double e = exp(-w0 * dt);
        double c1 = x0;
        double c2 = v0 + w0 * x0;
        x = e * (c1 + c2 * dt);
        v = e * (c2 - w0 * (c1 + c2 * dt));
    }

    if (fabs(x) < s->eps && fabs(v) < s->eps_v) {
        s->value = s->target;
        s->velocity = 0.0;
        s->settled = 1;
    } else {
        s->value = s->target + x;
        s->velocity = v;
        s->settled = 0;
    }
    return s->value;
}

static inline double vos_bezier_sample_(double p1, double p2, double u)
{
    double inv = 1.0 - u;
    return 3.0 * inv * inv * u * p1 + 3.0 * inv * u * u * p2 + u * u * u;
}

static inline double vos_bezier_deriv_(double p1, double p2, double u)
{
    double inv = 1.0 - u;
    return 3.0 * inv * inv * p1 + 6.0 * inv * u * (p2 - p1) + 3.0 * u * u * (1.0 - p2);
}

static inline double vos_bezier_eval(vos_bezier cb, double t)
{
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    double u = t;
    for (int i = 0; i < 6; i++) {
        double err = vos_bezier_sample_(cb.x1, cb.x2, u) - t;
        if (fabs(err) < 1e-6) return vos_bezier_sample_(cb.y1, cb.y2, u);
        double d = vos_bezier_deriv_(cb.x1, cb.x2, u);
        if (fabs(d) < 1e-6) break;
        u -= err / d;
        if (u < 0.0) u = 0.0;
        if (u > 1.0) u = 1.0;
    }
    double lo = 0.0, hi = 1.0;
    u = t;
    for (int i = 0; i < 16; i++) {
        double x = vos_bezier_sample_(cb.x1, cb.x2, u);
        if (fabs(x - t) < 1e-6) break;
        if (x < t) lo = u; else hi = u;
        u = 0.5 * (lo + hi);
    }
    return vos_bezier_sample_(cb.y1, cb.y2, u);
}

static inline double vos_srgb_to_lin_(double c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static inline double vos_lin_to_srgb_(double c)
{
    if (c <= 0.0) return 0.0;
    if (c >= 1.0) return 1.0;
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

static inline uint32_t vos_mix_color_linear(uint32_t a, uint32_t b, double t)
{
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    double inv = 1.0 - t;
    double ar = vos_srgb_to_lin_((double)((a >> 16) & 0xff) / 255.0);
    double ag = vos_srgb_to_lin_((double)((a >> 8) & 0xff) / 255.0);
    double ab = vos_srgb_to_lin_((double)(a & 0xff) / 255.0);
    double br = vos_srgb_to_lin_((double)((b >> 16) & 0xff) / 255.0);
    double bg = vos_srgb_to_lin_((double)((b >> 8) & 0xff) / 255.0);
    double bb = vos_srgb_to_lin_((double)(b & 0xff) / 255.0);
    int rr = (int)(vos_lin_to_srgb_(ar * inv + br * t) * 255.0 + 0.5);
    int rg = (int)(vos_lin_to_srgb_(ag * inv + bg * t) * 255.0 + 0.5);
    int rb = (int)(vos_lin_to_srgb_(ab * inv + bb * t) * 255.0 + 0.5);
    if (rr < 0) rr = 0; if (rr > 255) rr = 255;
    if (rg < 0) rg = 0; if (rg > 255) rg = 255;
    if (rb < 0) rb = 0; if (rb > 255) rb = 255;
    return ((uint32_t)rr << 16) | ((uint32_t)rg << 8) | (uint32_t)rb;
}

#ifdef __cplusplus
}
#endif

#endif // VOS_ANIM_H
