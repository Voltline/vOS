// vitra_math.h - vectors, 4x4 matrices, and quaternions for Vitra programs, header only.
// Column-major matrices and column vectors, as in GLSL: v' = M * v. View space is right-handed,
// looking down -z; vitra_perspective() maps depth to 0..1 as Vitra's clip space wants.
// (A first version in Vitra V1; V2 completes and tests it.)
#ifndef VITRA_MATH_H
#define VITRA_MATH_H

#include <math.h>

typedef struct { float x, y; } vitra_vec2;
typedef struct { float x, y, z; } vitra_vec3;
typedef struct { float x, y, z, w; } vitra_vec4;
typedef struct { float m[16]; } vitra_mat4;    // m[column * 4 + row]
typedef struct { float x, y, z, w; } vitra_quat;

static inline vitra_vec3 vitra_v3(float x, float y, float z) { vitra_vec3 v = {x, y, z}; return v; }
static inline vitra_vec3 vitra_v3_add(vitra_vec3 a, vitra_vec3 b) { return vitra_v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline vitra_vec3 vitra_v3_sub(vitra_vec3 a, vitra_vec3 b) { return vitra_v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline vitra_vec3 vitra_v3_scale(vitra_vec3 a, float s) { return vitra_v3(a.x * s, a.y * s, a.z * s); }
static inline float vitra_v3_dot(vitra_vec3 a, vitra_vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline vitra_vec3 vitra_v3_cross(vitra_vec3 a, vitra_vec3 b)
{
    return vitra_v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline float vitra_v3_length(vitra_vec3 a) { return sqrtf(vitra_v3_dot(a, a)); }
static inline vitra_vec3 vitra_v3_normalize(vitra_vec3 a)
{
    float l = vitra_v3_length(a);
    return l > 0.0f ? vitra_v3_scale(a, 1.0f / l) : a;
}

static inline vitra_mat4 vitra_mat4_identity(void)
{
    vitra_mat4 r = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
    return r;
}

static inline vitra_mat4 vitra_mat4_mul(vitra_mat4 a, vitra_mat4 b)
{
    vitra_mat4 r;
    for (int c = 0; c < 4; c++) {
        for (int row = 0; row < 4; row++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    }
    return r;
}

static inline vitra_vec4 vitra_mat4_apply(vitra_mat4 a, vitra_vec4 v)
{
    vitra_vec4 r;
    r.x = a.m[0] * v.x + a.m[4] * v.y + a.m[8] * v.z + a.m[12] * v.w;
    r.y = a.m[1] * v.x + a.m[5] * v.y + a.m[9] * v.z + a.m[13] * v.w;
    r.z = a.m[2] * v.x + a.m[6] * v.y + a.m[10] * v.z + a.m[14] * v.w;
    r.w = a.m[3] * v.x + a.m[7] * v.y + a.m[11] * v.z + a.m[15] * v.w;
    return r;
}

static inline vitra_mat4 vitra_translate(float x, float y, float z)
{
    vitra_mat4 r = vitra_mat4_identity();
    r.m[12] = x; r.m[13] = y; r.m[14] = z;
    return r;
}

static inline vitra_mat4 vitra_scale(float x, float y, float z)
{
    vitra_mat4 r = vitra_mat4_identity();
    r.m[0] = x; r.m[5] = y; r.m[10] = z;
    return r;
}

// A rotation of `angle` radians about the axis (x, y, z), counter-clockwise looking down the axis
static inline vitra_mat4 vitra_rotate(float angle, float x, float y, float z)
{
    vitra_vec3 a = vitra_v3_normalize(vitra_v3(x, y, z));
    float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
    vitra_mat4 r = vitra_mat4_identity();
    r.m[0] = t * a.x * a.x + c;       r.m[4] = t * a.x * a.y - s * a.z; r.m[8] = t * a.x * a.z + s * a.y;
    r.m[1] = t * a.x * a.y + s * a.z; r.m[5] = t * a.y * a.y + c;       r.m[9] = t * a.y * a.z - s * a.x;
    r.m[2] = t * a.x * a.z - s * a.y; r.m[6] = t * a.y * a.z + s * a.x; r.m[10] = t * a.z * a.z + c;
    return r;
}

// fovy in radians; depth 0 at `near` and 1 at `far`
static inline vitra_mat4 vitra_perspective(float fovy, float aspect, float near, float far)
{
    float f = 1.0f / tanf(fovy * 0.5f);
    vitra_mat4 r = {{0}};
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[10] = far / (near - far);
    r.m[11] = -1.0f;
    r.m[14] = near * far / (near - far);
    return r;
}

static inline vitra_mat4 vitra_look_at(vitra_vec3 eye, vitra_vec3 center, vitra_vec3 up)
{
    vitra_vec3 f = vitra_v3_normalize(vitra_v3_sub(center, eye));
    vitra_vec3 s = vitra_v3_normalize(vitra_v3_cross(f, up));
    vitra_vec3 u = vitra_v3_cross(s, f);
    vitra_mat4 r = vitra_mat4_identity();
    r.m[0] = s.x; r.m[4] = s.y; r.m[8] = s.z;
    r.m[1] = u.x; r.m[5] = u.y; r.m[9] = u.z;
    r.m[2] = -f.x; r.m[6] = -f.y; r.m[10] = -f.z;
    r.m[12] = -vitra_v3_dot(s, eye);
    r.m[13] = -vitra_v3_dot(u, eye);
    r.m[14] = vitra_v3_dot(f, eye);
    return r;
}

#endif
