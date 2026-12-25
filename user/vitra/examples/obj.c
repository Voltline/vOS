// vitra_obj - a Wavefront OBJ and glTF 2.0 binary (.glb) model viewer drawn with Vitra.
// Drag with the left button to orbit, scroll to zoom; the model turns slowly until the first drag.
// A line at the top shows the triangle count and frame times.
//   vitra_obj [FILE.obj|FILE.glb] [--seconds N] [--size WxH]   (default /usr/share/vitra/models/knot.obj)
#include "vitra.h"
#include "vitra_math.h"
#include "vos_display.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct { float pos[3], normal[3]; } vertex;

typedef struct {
    vertex *v;
    uint32_t nv, cap_v;
    uint32_t *idx;
    uint32_t ni, cap_i;
} mesh;

typedef struct {
    vitra_mat4 view_proj, model;
    float eye[3];
} scene;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

// ---- loading ----

typedef struct { float *f; uint32_t n, cap; } floats;

static void push3(floats *a, float x, float y, float z)
{
    if (a->n + 3 > a->cap) {
        a->cap = a->cap ? a->cap * 2 : 1024;
        a->f = realloc(a->f, a->cap * sizeof(float));
    }
    a->f[a->n++] = x;
    a->f[a->n++] = y;
    a->f[a->n++] = z;
}

// Each distinct (position, normal) pair becomes one vertex: a small open-addressing table
typedef struct { uint64_t key; uint32_t index; } slot;

static uint32_t vertex_for(mesh *m, slot *table, uint32_t mask, const floats *p, const floats *n, int pi, int ni)
{
    uint64_t key = (uint64_t)(uint32_t)pi << 32 | (uint32_t)(ni + 1);
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 40) & mask;
    while (table[h].key != 0 && table[h].key != key + 1) h = (h + 1) & mask;
    if (table[h].key == key + 1) return table[h].index;
    if (m->nv == m->cap_v) {
        m->cap_v = m->cap_v ? m->cap_v * 2 : 1024;
        m->v = realloc(m->v, m->cap_v * sizeof(vertex));
    }
    vertex *v = &m->v[m->nv];
    memcpy(v->pos, &p->f[pi * 3], sizeof(v->pos));
    if (ni >= 0) memcpy(v->normal, &n->f[ni * 3], sizeof(v->normal));
    else memset(v->normal, 0, sizeof(v->normal));
    table[h].key = key + 1;
    table[h].index = m->nv;
    return m->nv++;
}

static void push_index(mesh *m, uint32_t i)
{
    if (m->ni == m->cap_i) {
        m->cap_i = m->cap_i ? m->cap_i * 2 : 4096;
        m->idx = realloc(m->idx, m->cap_i * sizeof(uint32_t));
    }
    m->idx[m->ni++] = i;
}

static bool finalize_mesh(mesh *m, bool missing_normals)
{
    if (m->nv == 0 || m->ni == 0) return false;
    if (missing_normals) {
        // Smooth normals from the faces around each vertex, for the ones the file left out
        for (uint32_t i = 0; i + 2 < m->ni; i += 3) {
            vertex *a = &m->v[m->idx[i]], *b = &m->v[m->idx[i + 1]], *c = &m->v[m->idx[i + 2]];
            vitra_vec3 e1 = vitra_v3(b->pos[0] - a->pos[0], b->pos[1] - a->pos[1], b->pos[2] - a->pos[2]);
            vitra_vec3 e2 = vitra_v3(c->pos[0] - a->pos[0], c->pos[1] - a->pos[1], c->pos[2] - a->pos[2]);
            vitra_vec3 fn = vitra_v3_cross(e1, e2);
            vertex *vs[3] = {a, b, c};
            for (int k = 0; k < 3; k++) { vs[k]->normal[0] += fn.x; vs[k]->normal[1] += fn.y; vs[k]->normal[2] += fn.z; }
        }
    }
    // Unit normals; centre the model and scale it to a radius of 1
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t i = 0; i < m->nv; i++) {
        vitra_vec3 nn = vitra_v3_normalize(vitra_v3(m->v[i].normal[0], m->v[i].normal[1], m->v[i].normal[2]));
        m->v[i].normal[0] = nn.x; m->v[i].normal[1] = nn.y; m->v[i].normal[2] = nn.z;
        for (int k = 0; k < 3; k++) {
            if (m->v[i].pos[k] < lo[k]) lo[k] = m->v[i].pos[k];
            if (m->v[i].pos[k] > hi[k]) hi[k] = m->v[i].pos[k];
        }
    }
    float c[3], r = 0;
    for (int k = 0; k < 3; k++) c[k] = (lo[k] + hi[k]) * 0.5f;
    for (uint32_t i = 0; i < m->nv; i++) {
        float d = 0;
        for (int k = 0; k < 3; k++) { m->v[i].pos[k] -= c[k]; d += m->v[i].pos[k] * m->v[i].pos[k]; }
        if (d > r) r = d;
    }
    r = r > 0 ? 1.0f / sqrtf(r) : 1.0f;
    for (uint32_t i = 0; i < m->nv; i++) for (int k = 0; k < 3; k++) m->v[i].pos[k] *= r;
    return m->ni > 0;
}

// Reads v, vn, and f lines (v, v/t, v//n, v/t/n; polygons become fans; negative indices count back)
static bool load_obj(const char *path, mesh *m)
{
    FILE *f = fopen(path, "r");
    if (!f) return false;
    floats p = {0}, n = {0};
    uint32_t tsize = 1u << 18, mask = tsize - 1;
    slot *table = calloc(tsize, sizeof(slot));
    char line[1024];
    bool missing_normals = false;
    while (fgets(line, sizeof(line), f)) {
        float x, y, z;
        if (line[0] == 'v' && line[1] == ' ' && sscanf(line + 2, "%f %f %f", &x, &y, &z) == 3) push3(&p, x, y, z);
        else if (line[0] == 'v' && line[1] == 'n' && sscanf(line + 3, "%f %f %f", &x, &y, &z) == 3) push3(&n, x, y, z);
        else if (line[0] == 'f' && line[1] == ' ') {
            uint32_t corner[64];
            int nc = 0;
            for (char *s = strtok(line + 2, " \t\r\n"); s && nc < 64; s = strtok(NULL, " \t\r\n")) {
                int pi = 0, ti = 0, ni = 0;
                if (sscanf(s, "%d/%d/%d", &pi, &ti, &ni) == 3 || sscanf(s, "%d//%d", &pi, &ni) == 2) { }
                else if (sscanf(s, "%d/%d", &pi, &ti) == 2 || sscanf(s, "%d", &pi) == 1) ni = 0;
                else continue;
                int np = (int)(p.n / 3), nn = (int)(n.n / 3);
                pi = pi < 0 ? np + pi : pi - 1;
                ni = ni < 0 ? nn + ni : ni - 1;
                if (pi < 0 || pi >= np) continue;
                if (ni >= nn) ni = -1;
                if (ni < 0) missing_normals = true;
                corner[nc++] = vertex_for(m, table, mask, &p, &n, pi, ni);
                if (m->nv > tsize / 2) break;   // the table is full enough: stop adding vertices
            }
            for (int i = 1; i + 1 < nc; i++) {
                push_index(m, corner[0]);
                push_index(m, corner[i]);
                push_index(m, corner[i + 1]);
            }
        }
    }
    fclose(f);
    free(table);
    free(p.f);
    free(n.f);
    return finalize_mesh(m, missing_normals);
}

// ---- glTF 2.0 binary (.glb) loading ----

#define GLB_MAGIC           0x46546C67u
#define GLB_CHUNK_JSON      0x4E4F534Au
#define GLB_CHUNK_BIN       0x004E4942u
#define GLB_COMP_USHORT     5123
#define GLB_COMP_UINT       5125
#define GLB_COMP_FLOAT      5126
#define GLB_MAX_JSON_DEPTH  64
#define GLB_MAX_FILE_SIZE   (256u * 1024u * 1024u)

static uint16_t read_u16_le(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float read_f32_le(const uint8_t *p)
{
    uint32_t u = read_u32_le(p);
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

typedef struct {
    const char *p;
    const char *end;
    int depth;
    bool err;
} jscan;

static void j_ws(jscan *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\r' || *j->p == '\n')) j->p++;
}

static char j_peek(jscan *j)
{
    j_ws(j);
    return j->p < j->end ? *j->p : '\0';
}

static bool j_eat(jscan *j, char c)
{
    if (j_peek(j) != c) {
        j->err = true;
        return false;
    }
    j->p++;
    return true;
}

static int j_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool j_string(jscan *j, char *out, size_t cap)
{
    if (!j_eat(j, '"')) return false;
    size_t len = 0;
    bool trunc = false;
    while (j->p < j->end) {
        unsigned char uc = (unsigned char)*j->p++;
        if (uc == '"') {
            if (out && cap > 0) out[trunc ? 0 : len] = '\0';
            return true;
        }
        if (uc < 0x20u) {
            j->err = true;
            return false;
        }
        char ch = (char)uc;
        if (uc == '\\') {
            if (j->p >= j->end) {
                j->err = true;
                return false;
            }
            char e = *j->p++;
            switch (e) {
            case '"': case '\\': case '/': ch = e; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u': {
                if (j->end - j->p < 4) {
                    j->err = true;
                    return false;
                }
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    int h = j_hex(j->p[k]);
                    if (h < 0) {
                        j->err = true;
                        return false;
                    }
                    cp = (cp << 4) | (unsigned)h;
                }
                j->p += 4;
                ch = cp <= 0x7fu ? (char)cp : '?';
                break;
            }
            default:
                j->err = true;
                return false;
            }
        }
        if (out && cap > 0) {
            if (len + 1 < cap) out[len++] = ch;
            else trunc = true;
        }
    }
    j->err = true;
    return false;
}

static bool j_u64(jscan *j, uint64_t *out)
{
    j_ws(j);
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') {
        j->err = true;
        return false;
    }
    uint64_t v = 0;
    if (*j->p == '0') {
        j->p++;
        if (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            j->err = true;
            return false;
        }
    } else {
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            uint64_t d = (uint64_t)(*j->p++ - '0');
            if (v > (UINT64_MAX - d) / 10u) {
                j->err = true;
                return false;
            }
            v = v * 10u + d;
        }
    }
    if (j->p < j->end && (*j->p == '.' || *j->p == 'e' || *j->p == 'E')) {
        j->err = true;
        return false;
    }
    *out = v;
    return true;
}

static bool j_i32_nonneg(jscan *j, int *out)
{
    uint64_t v = 0;
    if (!j_u64(j, &v) || v > (uint64_t)INT_MAX) {
        j->err = true;
        return false;
    }
    *out = (int)v;
    return true;
}

static bool j_skip_number(jscan *j)
{
    j_ws(j);
    if (j->p < j->end && *j->p == '-') j->p++;
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') {
        j->err = true;
        return false;
    }
    if (*j->p == '0') {
        j->p++;
        if (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
            j->err = true;
            return false;
        }
    } else {
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (j->p < j->end && *j->p == '.') {
        j->p++;
        if (j->p >= j->end || *j->p < '0' || *j->p > '9') {
            j->err = true;
            return false;
        }
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
        if (j->p >= j->end || *j->p < '0' || *j->p > '9') {
            j->err = true;
            return false;
        }
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    return true;
}

static bool j_skip_lit(jscan *j, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, lit, n) != 0) {
        j->err = true;
        return false;
    }
    j->p += n;
    return true;
}

static bool j_skip_value(jscan *j)
{
    char c = j_peek(j);
    if (c == '"') return j_string(j, NULL, 0);
    if (c == '-' || (c >= '0' && c <= '9')) return j_skip_number(j);
    if (c == 't') return j_skip_lit(j, "true");
    if (c == 'f') return j_skip_lit(j, "false");
    if (c == 'n') return j_skip_lit(j, "null");
    if (c == '{') {
        if (++j->depth > GLB_MAX_JSON_DEPTH) {
            j->err = true;
            return false;
        }
        j->p++;
        if (j_peek(j) == '}') {
            j->p++;
            j->depth--;
            return true;
        }
        for (;;) {
            if (!j_string(j, NULL, 0) || !j_eat(j, ':') || !j_skip_value(j)) {
                j->depth--;
                return false;
            }
            char next = j_peek(j);
            if (next == ',') { j->p++; continue; }
            if (next == '}') { j->p++; j->depth--; return true; }
            j->err = true;
            j->depth--;
            return false;
        }
    }
    if (c == '[') {
        if (++j->depth > GLB_MAX_JSON_DEPTH) {
            j->err = true;
            return false;
        }
        j->p++;
        if (j_peek(j) == ']') {
            j->p++;
            j->depth--;
            return true;
        }
        for (;;) {
            if (!j_skip_value(j)) {
                j->depth--;
                return false;
            }
            char next = j_peek(j);
            if (next == ',') { j->p++; continue; }
            if (next == ']') { j->p++; j->depth--; return true; }
            j->err = true;
            j->depth--;
            return false;
        }
    }
    j->err = true;
    return false;
}

typedef struct {
    int buffer;
    uint64_t byte_offset;
    uint64_t byte_length;
    uint64_t byte_stride;
    bool has_length;
} glb_bufview;

typedef struct {
    int buffer_view;
    uint64_t byte_offset;
    int component_type;
    uint64_t count;
    char type[16];
    bool has_count;
} glb_accessor;

typedef struct {
    int pos_acc;
    int norm_acc;
    int idx_acc;
    int mode;
    bool found;
} glb_prim;

typedef struct {
    glb_bufview *views;
    size_t nviews, cap_views;
    glb_accessor *accs;
    size_t naccs, cap_accs;
    glb_prim prim;
} glb_doc;

static bool glb_parse_bufview(jscan *j, glb_bufview *bv)
{
    bv->buffer = -1;
    bv->byte_offset = 0;
    bv->byte_length = 0;
    bv->byte_stride = 0;
    bv->has_length = false;
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "buffer") == 0) {
            if (!j_i32_nonneg(j, &bv->buffer)) return false;
        } else if (strcmp(key, "byteOffset") == 0) {
            if (!j_u64(j, &bv->byte_offset)) return false;
        } else if (strcmp(key, "byteLength") == 0) {
            if (!j_u64(j, &bv->byte_length)) return false;
            bv->has_length = true;
        } else if (strcmp(key, "byteStride") == 0) {
            if (!j_u64(j, &bv->byte_stride)) return false;
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; return true; }
        j->err = true;
        return false;
    }
}

static bool glb_parse_accessor(jscan *j, glb_accessor *acc)
{
    acc->buffer_view = -1;
    acc->byte_offset = 0;
    acc->component_type = 0;
    acc->count = 0;
    acc->type[0] = '\0';
    acc->has_count = false;
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "bufferView") == 0) {
            if (!j_i32_nonneg(j, &acc->buffer_view)) return false;
        } else if (strcmp(key, "byteOffset") == 0) {
            if (!j_u64(j, &acc->byte_offset)) return false;
        } else if (strcmp(key, "componentType") == 0) {
            if (!j_i32_nonneg(j, &acc->component_type)) return false;
        } else if (strcmp(key, "count") == 0) {
            if (!j_u64(j, &acc->count)) return false;
            acc->has_count = true;
        } else if (strcmp(key, "type") == 0) {
            if (!j_string(j, acc->type, sizeof(acc->type))) return false;
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; return true; }
        j->err = true;
        return false;
    }
}

static bool glb_parse_attributes(jscan *j, glb_prim *prim)
{
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "POSITION") == 0) {
            if (!j_i32_nonneg(j, &prim->pos_acc)) return false;
        } else if (strcmp(key, "NORMAL") == 0) {
            if (!j_i32_nonneg(j, &prim->norm_acc)) return false;
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; return true; }
        j->err = true;
        return false;
    }
}

static bool glb_parse_primitive(jscan *j, glb_prim *prim)
{
    prim->pos_acc = -1;
    prim->norm_acc = -1;
    prim->idx_acc = -1;
    prim->mode = 4; // TRIANGLES
    prim->found = true;
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "attributes") == 0) {
            if (!glb_parse_attributes(j, prim)) return false;
        } else if (strcmp(key, "indices") == 0) {
            if (!j_i32_nonneg(j, &prim->idx_acc)) return false;
        } else if (strcmp(key, "mode") == 0) {
            if (!j_i32_nonneg(j, &prim->mode)) return false;
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; return true; }
        j->err = true;
        return false;
    }
}

static bool glb_parse_mesh0(jscan *j, glb_prim *prim)
{
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "primitives") == 0) {
            if (!j_eat(j, '[')) return false;
            if (j_peek(j) == ']') { j->p++; }
            else {
                size_t idx = 0;
                for (;;) {
                    if (idx == 0) {
                        if (!glb_parse_primitive(j, prim)) return false;
                    } else {
                        if (!j_skip_value(j)) return false;
                    }
                    idx++;
                    char next = j_peek(j);
                    if (next == ',') { j->p++; continue; }
                    if (next == ']') { j->p++; break; }
                    j->err = true;
                    return false;
                }
            }
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; return true; }
        j->err = true;
        return false;
    }
}

static bool glb_parse_root(jscan *j, glb_doc *doc)
{
    if (!j_eat(j, '{')) return false;
    if (j_peek(j) == '}') { j->p++; return j_peek(j) == '\0'; }
    for (;;) {
        char key[32];
        if (!j_string(j, key, sizeof(key)) || !j_eat(j, ':')) return false;
        if (strcmp(key, "bufferViews") == 0) {
            doc->nviews = 0;
            if (!j_eat(j, '[')) return false;
            if (j_peek(j) == ']') { j->p++; }
            else {
                for (;;) {
                    if (doc->nviews == doc->cap_views) {
                        size_t ncap = doc->cap_views ? doc->cap_views * 2 : 8;
                        glb_bufview *nv = realloc(doc->views, ncap * sizeof(*nv));
                        if (!nv) return false;
                        doc->views = nv;
                        doc->cap_views = ncap;
                    }
                    if (!glb_parse_bufview(j, &doc->views[doc->nviews])) return false;
                    doc->nviews++;
                    char next = j_peek(j);
                    if (next == ',') { j->p++; continue; }
                    if (next == ']') { j->p++; break; }
                    j->err = true;
                    return false;
                }
            }
        } else if (strcmp(key, "accessors") == 0) {
            doc->naccs = 0;
            if (!j_eat(j, '[')) return false;
            if (j_peek(j) == ']') { j->p++; }
            else {
                for (;;) {
                    if (doc->naccs == doc->cap_accs) {
                        size_t ncap = doc->cap_accs ? doc->cap_accs * 2 : 8;
                        glb_accessor *na = realloc(doc->accs, ncap * sizeof(*na));
                        if (!na) return false;
                        doc->accs = na;
                        doc->cap_accs = ncap;
                    }
                    if (!glb_parse_accessor(j, &doc->accs[doc->naccs])) return false;
                    doc->naccs++;
                    char next = j_peek(j);
                    if (next == ',') { j->p++; continue; }
                    if (next == ']') { j->p++; break; }
                    j->err = true;
                    return false;
                }
            }
        } else if (strcmp(key, "meshes") == 0) {
            if (!j_eat(j, '[')) return false;
            if (j_peek(j) == ']') { j->p++; }
            else {
                size_t idx = 0;
                for (;;) {
                    if (idx == 0) {
                        if (!glb_parse_mesh0(j, &doc->prim)) return false;
                    } else {
                        if (!j_skip_value(j)) return false;
                    }
                    idx++;
                    char next = j_peek(j);
                    if (next == ',') { j->p++; continue; }
                    if (next == ']') { j->p++; break; }
                    j->err = true;
                    return false;
                }
            }
        } else {
            if (!j_skip_value(j)) return false;
        }
        char next = j_peek(j);
        if (next == ',') { j->p++; continue; }
        if (next == '}') { j->p++; break; }
        j->err = true;
        return false;
    }
    return !j->err && j_peek(j) == '\0';
}

static bool glb_check_accessor(const glb_doc *doc, int idx, const char *want_type,
                               int want_comp, uint64_t elem_size,
                               const uint8_t *bin_data, size_t bin_len,
                               const uint8_t **out_ptr, uint64_t *out_stride, uint64_t *out_count)
{
    if (idx < 0 || (size_t)idx >= doc->naccs) return false;
    const glb_accessor *acc = &doc->accs[idx];
    if (!acc->has_count || acc->count == 0) return false;
    if (acc->component_type != want_comp) return false;
    if (strcmp(acc->type, want_type) != 0) return false;
    if (acc->buffer_view < 0 || (size_t)acc->buffer_view >= doc->nviews) return false;
    const glb_bufview *bv = &doc->views[acc->buffer_view];
    if (!bv->has_length || bv->buffer != 0) return false;
    if (bv->byte_offset > (uint64_t)bin_len || bv->byte_length > (uint64_t)bin_len - bv->byte_offset) return false;
    if (acc->byte_offset > bv->byte_length) return false;
    uint64_t stride = bv->byte_stride ? bv->byte_stride : elem_size;
    if (stride < elem_size) return false;
    uint64_t avail = bv->byte_length - acc->byte_offset;
    if (avail < elem_size || (acc->count - 1u) > (avail - elem_size) / stride) return false;
    *out_ptr = bin_data + (size_t)(bv->byte_offset + acc->byte_offset);
    *out_stride = stride;
    *out_count = acc->count;
    return true;
}

static bool load_glb(const char *path, mesh *m)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long fsize = ftell(f);
    if (fsize < 12 || (unsigned long)fsize > GLB_MAX_FILE_SIZE || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }
    size_t total = (size_t)fsize;
    uint8_t *buf = malloc(total);
    if (!buf) { fclose(f); return false; }
    bool read_ok = fread(buf, 1, total, f) == total;
    fclose(f);
    if (!read_ok) { free(buf); return false; }

    uint32_t magic = read_u32_le(buf + 0);
    uint32_t version = read_u32_le(buf + 4);
    uint32_t glb_len = read_u32_le(buf + 8);
    if (magic != GLB_MAGIC || version != 2u || glb_len < 12u || (size_t)glb_len > total) {
        free(buf);
        return false;
    }

    const uint8_t *json_data = NULL, *bin_data = NULL;
    size_t json_len = 0, bin_len = 0;
    size_t off = 12;
    while (off < (size_t)glb_len) {
        if ((size_t)glb_len - off < 8u) { free(buf); return false; }
        uint32_t clen = read_u32_le(buf + off);
        uint32_t ctype = read_u32_le(buf + off + 4);
        off += 8;
        if ((size_t)clen > (size_t)glb_len - off) { free(buf); return false; }
        if (ctype == GLB_CHUNK_JSON && !json_data) {
            json_data = buf + off;
            json_len = clen;
        } else if (ctype == GLB_CHUNK_BIN && !bin_data) {
            bin_data = buf + off;
            bin_len = clen;
        }
        off += clen;
    }
    if (!json_data || json_len == 0 || !bin_data || bin_len == 0) {
        free(buf);
        return false;
    }

    glb_doc doc;
    memset(&doc, 0, sizeof(doc));
    doc.prim.pos_acc = -1;
    doc.prim.norm_acc = -1;
    doc.prim.idx_acc = -1;
    doc.prim.mode = 4;

    jscan js = {(const char *)json_data, (const char *)json_data + json_len, 0, false};
    bool ok = glb_parse_root(&js, &doc) && doc.prim.found && doc.prim.mode == 4;

    const uint8_t *pos_ptr = NULL, *norm_ptr = NULL, *idx_ptr = NULL;
    uint64_t pos_stride = 0, pos_count = 0;
    uint64_t norm_stride = 0, norm_count = 0;
    uint64_t idx_stride = 0, idx_count = 0;
    bool has_normals = false;
    int idx_comp = 0;

    if (ok) {
        ok = glb_check_accessor(&doc, doc.prim.pos_acc, "VEC3", GLB_COMP_FLOAT, 12u,
                                bin_data, bin_len, &pos_ptr, &pos_stride, &pos_count) &&
             pos_count <= (uint64_t)UINT32_MAX;
    }
    if (ok && doc.prim.norm_acc >= 0) {
        ok = glb_check_accessor(&doc, doc.prim.norm_acc, "VEC3", GLB_COMP_FLOAT, 12u,
                                bin_data, bin_len, &norm_ptr, &norm_stride, &norm_count) &&
             norm_count == pos_count;
        has_normals = ok;
    }
    if (ok && doc.prim.idx_acc >= 0) {
        if ((size_t)doc.prim.idx_acc >= doc.naccs) {
            ok = false;
        } else {
            idx_comp = doc.accs[doc.prim.idx_acc].component_type;
            if (idx_comp == GLB_COMP_USHORT) {
                ok = glb_check_accessor(&doc, doc.prim.idx_acc, "SCALAR", GLB_COMP_USHORT, 2u,
                                        bin_data, bin_len, &idx_ptr, &idx_stride, &idx_count);
            } else if (idx_comp == GLB_COMP_UINT) {
                ok = glb_check_accessor(&doc, doc.prim.idx_acc, "SCALAR", GLB_COMP_UINT, 4u,
                                        bin_data, bin_len, &idx_ptr, &idx_stride, &idx_count);
            } else {
                ok = false;
            }
            if (ok && idx_count > (uint64_t)UINT32_MAX) ok = false;
        }
    } else if (ok) {
        idx_count = pos_count;
    }

    if (ok && idx_count < 3u) ok = false;

    if (ok) {
        m->v = calloc((size_t)pos_count, sizeof(vertex));
        m->idx = malloc((size_t)idx_count * sizeof(uint32_t));
        if (!m->v || !m->idx) {
            ok = false;
        } else {
            m->nv = m->cap_v = (uint32_t)pos_count;
            m->ni = m->cap_i = (uint32_t)idx_count;
            for (uint32_t i = 0; i < m->nv; i++) {
                const uint8_t *p = pos_ptr + (size_t)i * (size_t)pos_stride;
                m->v[i].pos[0] = read_f32_le(p + 0);
                m->v[i].pos[1] = read_f32_le(p + 4);
                m->v[i].pos[2] = read_f32_le(p + 8);
                if (has_normals) {
                    const uint8_t *n = norm_ptr + (size_t)i * (size_t)norm_stride;
                    m->v[i].normal[0] = read_f32_le(n + 0);
                    m->v[i].normal[1] = read_f32_le(n + 4);
                    m->v[i].normal[2] = read_f32_le(n + 8);
                }
            }
            if (idx_ptr) {
                for (uint32_t i = 0; i < m->ni; i++) {
                    const uint8_t *ip = idx_ptr + (size_t)i * (size_t)idx_stride;
                    uint32_t vi = idx_comp == GLB_COMP_USHORT ? (uint32_t)read_u16_le(ip) : read_u32_le(ip);
                    if (vi >= m->nv) {
                        ok = false;
                        break;
                    }
                    m->idx[i] = vi;
                }
            } else {
                for (uint32_t i = 0; i < m->ni; i++) m->idx[i] = i;
            }
        }
    }

    free(doc.views);
    free(doc.accs);
    free(buf);

    if (!ok) {
        free(m->v);
        free(m->idx);
        memset(m, 0, sizeof(*m));
        return false;
    }
    return finalize_mesh(m, !has_normals);
}

static bool load_model(const char *path, mesh *m)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t magic[4];
    size_t n = fread(magic, 1, sizeof(magic), f);
    fclose(f);
    if (n == sizeof(magic) && read_u32_le(magic) == GLB_MAGIC) return load_glb(path, m);
    return load_obj(path, m);
}

// ---- shaders: Blinn-Phong per vertex, in a warm key light and a cool fill light ----

static void obj_vs(void *user, const vitra_bindings *b, const float *const *attrs, uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi; (void)ii;
    const scene *s = b->uniforms[0];
    vitra_vec4 w = vitra_mat4_apply(s->model, (vitra_vec4){attrs[0][0], attrs[0][1], attrs[0][2], 1.0f});
    vitra_vec4 c = vitra_mat4_apply(s->view_proj, w);
    pos[0] = c.x; pos[1] = c.y; pos[2] = c.z; pos[3] = c.w;
    vitra_vec4 n4 = vitra_mat4_apply(s->model, (vitra_vec4){attrs[1][0], attrs[1][1], attrs[1][2], 0.0f});
    vitra_vec3 n = vitra_v3_normalize(vitra_v3(n4.x, n4.y, n4.z));
    vitra_vec3 l = vitra_v3_normalize(vitra_v3(0.5f, 0.8f, 0.6f));
    vitra_vec3 v = vitra_v3_normalize(vitra_v3(s->eye[0] - w.x, s->eye[1] - w.y, s->eye[2] - w.z));
    vitra_vec3 h = vitra_v3_normalize(vitra_v3_add(l, v));
    float diff = fmaxf(0.0f, vitra_v3_dot(n, l));
    float fill = fmaxf(0.0f, -n.x * 0.6f - n.y * 0.2f + n.z * 0.3f) * 0.35f;
    float spec = powf(fmaxf(0.0f, vitra_v3_dot(n, h)), 40.0f) * 0.6f;
    var[0] = 0.08f + 0.85f * diff + fill * 0.55f + spec;
    var[1] = 0.10f + 0.55f * diff + fill * 0.70f + spec;
    var[2] = 0.14f + 0.32f * diff + fill * 1.00f + spec;
}

static void obj_fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user; (void)b;
    for (int l = 0; l < 4; l++) {
        out->color[0][l] = q->var[0][l];
        out->color[1][l] = q->var[1][l];
        out->color[2][l] = q->var[2][l];
        out->color[3][l] = 1.0f;
    }
}

// ---- HUD overlay: textured glyph atlas drawn inside the same Vitra pass ----

#define HUD_ATLAS_W 256
#define HUD_ATLAS_H 128
#define HUD_MAX_CHARS 160

typedef struct { float x, y, u, v; } hud_vtx;
typedef struct { float u0, v0, u1, v1; float w, h, adv; } hud_glyph;
typedef struct {
    hud_glyph g[128];
    float line_h;
    vitra_texture *tex;
    vitra_sampler *smp;
    vitra_pipeline *pipe, *pipe4;
    vitra_buffer *vb;
    char last_text[HUD_MAX_CHARS];
    uint32_t nverts;
} hud_overlay;

static void hud_vs(void *user, const vitra_bindings *b, const float *const *attrs,
                   uint32_t vi, uint32_t ii, float *pos, float *var)
{
    (void)user; (void)vi; (void)ii;
    const float *inv = b->uniforms[0]; // {2/w, 2/h}
    pos[0] = attrs[0][0] * inv[0] - 1.0f;
    pos[1] = 1.0f - attrs[0][1] * inv[1];
    pos[2] = 0.0f;
    pos[3] = 1.0f;
    var[0] = attrs[1][0];
    var[1] = attrs[1][1];
}

static void hud_fs(void *user, const vitra_bindings *b, const vitra_fs_quad *q, vitra_fs_out *out)
{
    (void)user;
    float c[4][4];
    vitra_sample_quad(b->tex[0], b->smp[0], q->var[0], q->var[1], c);
    for (int l = 0; l < 4; l++) {
        out->color[0][l] = (float)0xd8 / 255.0f;
        out->color[1][l] = (float)0xdc / 255.0f;
        out->color[2][l] = (float)0xe4 / 255.0f;
        out->color[3][l] = c[l][3];
    }
}

static bool hud_init(hud_overlay *h, vitra_device *dev, vd_font *font)
{
    memset(h, 0, sizeof(*h));
    int lh = vd_font_line_height(font);
    if (lh < 8) lh = 16;
    if (lh > 32) lh = 32;
    h->line_h = (float)lh;

    uint8_t *atlas = calloc((size_t)HUD_ATLAS_W * HUD_ATLAS_H * 4, 1);
    uint32_t cell[32 * 32];
    if (!atlas) return false;

    int px = 1, py = 1;
    for (int ch = 32; ch <= 126; ch++) {
        char s[2] = {(char)ch, '\0'};
        int adv = vd_text_width(font, s);
        int cw = adv > 0 ? adv + 2 : 6;
        if (cw > 32) cw = 32;
        if (px + cw + 1 > HUD_ATLAS_W) {
            px = 1;
            py += lh + 2;
        }
        if (py + lh + 1 > HUD_ATLAS_H) break;
        memset(cell, 0, sizeof(cell));
        vd_draw_text(cell, cw, lh, 0, 0, 0xffffffffu, font, s);
        for (int y = 0; y < lh; y++) {
            for (int x = 0; x < cw; x++) {
                uint8_t a = (uint8_t)((cell[y * cw + x] >> 16) & 0xffu);
                size_t idx = ((size_t)(py + y) * HUD_ATLAS_W + (px + x)) * 4;
                atlas[idx] = 255;
                atlas[idx + 1] = 255;
                atlas[idx + 2] = 255;
                atlas[idx + 3] = a;
            }
        }
        h->g[ch].u0 = (float)px / (float)HUD_ATLAS_W;
        h->g[ch].v0 = (float)py / (float)HUD_ATLAS_H;
        h->g[ch].u1 = (float)(px + cw) / (float)HUD_ATLAS_W;
        h->g[ch].v1 = (float)(py + lh) / (float)HUD_ATLAS_H;
        h->g[ch].w = (float)cw;
        h->g[ch].h = (float)lh;
        h->g[ch].adv = (float)(adv > 0 ? adv : cw);
        px += cw + 1;
    }

    vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_RGBA8, HUD_ATLAS_W, HUD_ATLAS_H, 1, 1, VITRA_TEXTURE_SAMPLED};
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_LINEAR, VITRA_FILTER_LINEAR, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_CLAMP, 0, 0, 0};
    vitra_buffer_desc bd = {sizeof(bd), (size_t)HUD_MAX_CHARS * 6 * sizeof(hud_vtx), VITRA_BUFFER_VERTEX};
    bool ok = vitra_texture_create(dev, &td, &h->tex) == VITRA_OK &&
              vitra_texture_write(h->tex, 0, 0, 0, HUD_ATLAS_W, HUD_ATLAS_H, atlas, HUD_ATLAS_W * 4) == VITRA_OK &&
              vitra_sampler_create(dev, &sd, &h->smp) == VITRA_OK &&
              vitra_buffer_create(dev, &bd, NULL, &h->vb) == VITRA_OK;
    free(atlas);
    if (!ok) return false;

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = hud_vs;
    pd.fragment_fn = hud_fs;
    pd.nvaryings = 2;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 8};
    pd.buffers[0].stride = sizeof(hud_vtx);
    pd.cull = VITRA_CULL_NONE;
    pd.blend = 1;
    pd.src_color = VITRA_BLEND_SRC_ALPHA;
    pd.dst_color = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.src_alpha = VITRA_BLEND_ONE;
    pd.dst_alpha = VITRA_BLEND_ONE_MINUS_SRC_ALPHA;
    pd.color_op = VITRA_BLEND_ADD;
    pd.alpha_op = VITRA_BLEND_ADD;
    pd.write_mask = VITRA_WRITE_ALL;
    pd.samples = 1;
    if (vitra_pipeline_create(dev, &pd, &h->pipe) != VITRA_OK) return false;
    pd.samples = 4;
    return vitra_pipeline_create(dev, &pd, &h->pipe4) == VITRA_OK;
}

static void hud_update_text(hud_overlay *h, float start_x, float start_y, const char *text)
{
    if (strcmp(h->last_text, text) == 0) return;
    strncpy(h->last_text, text, HUD_MAX_CHARS - 1);
    h->last_text[HUD_MAX_CHARS - 1] = '\0';

    hud_vtx verts[HUD_MAX_CHARS * 6];
    uint32_t nv = 0;
    float x = start_x, y = start_y;
    for (const char *p = h->last_text; *p && nv + 6 <= HUD_MAX_CHARS * 6; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 32 || c > 126) continue;
        const hud_glyph *g = &h->g[c];
        if (c != ' ' && g->w > 0 && g->h > 0) {
            float x0 = x, y0 = y, x1 = x + g->w, y1 = y + g->h;
            verts[nv++] = (hud_vtx){x0, y0, g->u0, g->v0};
            verts[nv++] = (hud_vtx){x0, y1, g->u0, g->v1};
            verts[nv++] = (hud_vtx){x1, y0, g->u1, g->v0};
            verts[nv++] = (hud_vtx){x1, y0, g->u1, g->v0};
            verts[nv++] = (hud_vtx){x0, y1, g->u0, g->v1};
            verts[nv++] = (hud_vtx){x1, y1, g->u1, g->v1};
        }
        x += g->adv;
    }
    h->nverts = nv;
    if (nv > 0) vitra_buffer_write(h->vb, 0, verts, nv * sizeof(hud_vtx));
}

static void hud_destroy(hud_overlay *h)
{
    vitra_pipeline_destroy(h->pipe);
    vitra_pipeline_destroy(h->pipe4);
    vitra_buffer_destroy(h->vb);
    vitra_sampler_destroy(h->smp);
    vitra_texture_destroy(h->tex);
    memset(h, 0, sizeof(*h));
}

int main(int argc, char **argv)
{
    const char *path = "/usr/share/vitra/models/knot.obj";
    int seconds = -1, width = 720, height = 540;
    bool msaa = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc) sscanf(argv[++i], "%dx%d", &width, &height);
        else if (!strcmp(argv[i], "--msaa")) msaa = true;
        else if (argv[i][0] != '-') path = argv[i];
        else { fprintf(stderr, "usage: vitra_obj [FILE.obj|FILE.glb] [--seconds N] [--size WxH] [--msaa]\n"); return 2; }
    }
    mesh m = {0};
    if (!load_model(path, &m)) { fprintf(stderr, "vitra_obj: cannot read a model from %s\n", path); return 1; }
    vd_connection *conn = vd_connect();
    if (!conn) { fprintf(stderr, "vitra_obj: no window server\n"); return 1; }
    const char *base = strrchr(path, '/');
    char title[128];
    snprintf(title, sizeof(title), "%s", base ? base + 1 : path);
    vd_window *win = vd_create_window(conn, width, height, title);
    vitra_device *dev;
    if (!win || vitra_device_create(NULL, &dev) != VITRA_OK) { fprintf(stderr, "vitra_obj: cannot start\n"); return 1; }
    vd_font *font = vd_font_open(VD_FONT_SANS, 13);
    if (!font) font = vd_font_builtin(1);

    vitra_buffer *vb, *ib;
    vitra_buffer_desc vd = {sizeof(vd), m.nv * sizeof(vertex), VITRA_BUFFER_VERTEX};
    vitra_buffer_desc id = {sizeof(id), m.ni * sizeof(uint32_t), VITRA_BUFFER_INDEX};
    vitra_buffer_create(dev, &vd, m.v, &vb);
    vitra_buffer_create(dev, &id, m.idx, &ib);
    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = obj_vs;
    pd.fragment_fn = obj_fs;
    pd.nvaryings = 3;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT3, 0, 12};
    pd.buffers[0].stride = sizeof(vertex);
    pd.cull = VITRA_CULL_BACK;
    pd.depth_test = pd.depth_write = 1;
    pd.depth_compare = VITRA_COMPARE_LESS;
    pd.samples = 1;
    vitra_pipeline *pipe, *pipe4;
    vitra_swapchain_desc sd = {sizeof(sd), VITRA_SURFACE_WINDOW, win, 0, 0, 0};
    vitra_swapchain *sc;
    vitra_cmdlist *list;
    if (vitra_pipeline_create(dev, &pd, &pipe) != VITRA_OK) return 1;
    pd.samples = 4;
    if (vitra_pipeline_create(dev, &pd, &pipe4) != VITRA_OK || vitra_swapchain_create(dev, &sd, &sc) != VITRA_OK ||
        vitra_cmdlist_create(dev, &list) != VITRA_OK) {
        fprintf(stderr, "vitra_obj: cannot set up Vitra\n");
        return 1;
    }
    hud_overlay hud;
    bool has_hud = hud_init(&hud, dev, font);
    vd_font_close(font);
    font = NULL;

    printf("vitra_obj: %s: %u vertices, %u triangles\n", path, m.nv, m.ni / 3);
    printf("vitra_obj: ready\n");
    fflush(stdout);

    vitra_texture *depth1 = NULL, *depth4 = NULL, *ms_color = NULL;
    int dw = 0, dh = 0;
    float yaw = 0.6f, pitch = 0.35f, dist = 3.2f;
    bool dragging = false, spin = true;
    int lastx = 0, lasty = 0;
    double start = now(), last = start, render_ms = 0, shown_ms = 0, fps = 0;
    int frames = 0;
    bool running = true;
    vd_event ev;
    while (running && (seconds < 0 || now() - start < seconds)) {
        double t0 = now();
        if (spin) yaw = 0.6f + (float)(t0 - start) * 0.5f;
        vitra_texture *target;
        vitra_swapchain_acquire(sc, &target);
        int w, h;
        vitra_texture_size(target, &w, &h);
        if (w != dw || h != dh) {
            vitra_texture_destroy(depth1);
            vitra_texture_destroy(depth4);
            vitra_texture_destroy(ms_color);
            vitra_texture_desc td = {sizeof(td), VITRA_FORMAT_D32F, w, h, 1, 1, VITRA_TEXTURE_DEPTH};
            vitra_texture_create(dev, &td, &depth1);
            td.samples = 4;
            vitra_texture_create(dev, &td, &depth4);
            vitra_texture_desc md = {sizeof(md), VITRA_FORMAT_BGRA8, w, h, 1, 4, VITRA_TEXTURE_TARGET};
            vitra_texture_create(dev, &md, &ms_color);
            dw = w;
            dh = h;
        }
        scene s;
        s.eye[0] = dist * cosf(pitch) * sinf(yaw);
        s.eye[1] = dist * sinf(pitch);
        s.eye[2] = dist * cosf(pitch) * cosf(yaw);
        vitra_mat4 view = vitra_look_at(vitra_v3(s.eye[0], s.eye[1], s.eye[2]), vitra_v3(0, 0, 0), vitra_v3(0, 1, 0));
        s.view_proj = vitra_mat4_mul(vitra_perspective(0.8f, (float)w / (float)h, 0.1f, 50.0f), view);
        s.model = vitra_mat4_identity();
        vitra_cmd_reset(list);
        vitra_pass_desc p;
        memset(&p, 0, sizeof(p));
        p.struct_size = sizeof(p);
        p.color = msaa ? ms_color : target;
        p.color_load = VITRA_LOAD_CLEAR;
        p.color_store = msaa ? VITRA_STORE_DONT_CARE : VITRA_STORE_KEEP;
        p.resolve = msaa ? target : NULL;
        p.clear_color[0] = 0.11f; p.clear_color[1] = 0.12f; p.clear_color[2] = 0.15f; p.clear_color[3] = 1.0f;
        p.depth = msaa ? depth4 : depth1;
        p.depth_load = VITRA_LOAD_CLEAR;
        p.depth_store = VITRA_STORE_DONT_CARE;
        p.clear_depth = 1.0f;
        vitra_cmd_begin_pass(list, &p);
        vitra_cmd_set_pipeline(list, msaa ? pipe4 : pipe);
        vitra_cmd_set_uniforms(list, 0, &s, sizeof(s));
        vitra_cmd_set_vertex_buffer(list, 0, vb, 0);
        vitra_cmd_set_index_buffer(list, ib, 0, VITRA_INDEX_U32);
        vitra_cmd_draw_indexed(list, m.ni, 1, 0, 0, 0);
        if (has_hud) {
            char info[HUD_MAX_CHARS];
            snprintf(info, sizeof(info), "%u tris  %.1f ms  %.0f fps  %s",
                     m.ni / 3, shown_ms, fps, msaa ? "4x MSAA" : "1x (M:MSAA)");
            hud_update_text(&hud, 12.0f, 8.0f, info);
            if (hud.nverts > 0) {
                float inv_size[2] = {2.0f / (float)w, 2.0f / (float)h};
                vitra_cmd_set_pipeline(list, msaa ? hud.pipe4 : hud.pipe);
                vitra_cmd_set_uniforms(list, 0, inv_size, sizeof(inv_size));
                vitra_cmd_set_texture(list, 0, hud.tex, hud.smp);
                vitra_cmd_set_vertex_buffer(list, 0, hud.vb, 0);
                vitra_cmd_draw(list, hud.nverts, 1, 0, 0);
            }
        }
        vitra_cmd_end_pass(list);
        if (vitra_submit(dev, &list, 1, NULL) != VITRA_OK) { fprintf(stderr, "vitra_obj: submit failed\n"); break; }
        render_ms += (now() - t0) * 1000.0;
        vitra_swapchain_present(sc);
        frames++;
        for (bool shown = false; !shown && running;) {
            if (vd_next_event(conn, &ev, 1000) <= 0) break;
            switch (ev.type) {
            case VD_FRAME: shown = true; break;
            case VD_CLOSE: running = false; break;
            case VD_CONFIGURE: vd_resize(win, ev.width, ev.height); break;
            case VD_POINTER_BUTTON:
                if (ev.button == VD_BTN_LEFT) { dragging = ev.pressed; lastx = ev.x; lasty = ev.y; if (dragging) spin = false; }
                break;
            case VD_POINTER_MOTION:
                if (dragging) {
                    yaw -= (ev.x - lastx) * 0.01f;
                    pitch += (ev.y - lasty) * 0.01f;
                    if (pitch > 1.5f) pitch = 1.5f;
                    if (pitch < -1.5f) pitch = -1.5f;
                    lastx = ev.x;
                    lasty = ev.y;
                }
                break;
            case VD_SCROLL:
                dist *= ev.dy > 0 ? 1.1f : 1.0f / 1.1f;
                if (dist < 1.3f) dist = 1.3f;
                if (dist > 20.0f) dist = 20.0f;
                break;
            case VD_KEY:
                if (ev.pressed == 1 && (ev.code == 50 || ev.ch == 'm' || ev.ch == 'M')) {
                    msaa = !msaa;
                    printf("vitra_obj: %s\n", msaa ? "4x MSAA on" : "4x MSAA off");
                    fflush(stdout);
                }
                break;
            default: break;
            }
        }
        double tn = now();
        if (tn - last >= 1.0) {
            fps = frames / (tn - last);
            shown_ms = render_ms / frames;
            printf("vitra_obj: %.1f fps, %.2f ms per frame in Vitra (%s)\n", fps, shown_ms, msaa ? "4x MSAA" : "1x");
            fflush(stdout);
            frames = 0;
            render_ms = 0;
            last = tn;
        }
    }
    hud_destroy(&hud);
    vitra_cmdlist_destroy(list);
    vitra_texture_destroy(depth1);
    vitra_texture_destroy(depth4);
    vitra_texture_destroy(ms_color);
    vitra_swapchain_destroy(sc);
    vitra_pipeline_destroy(pipe);
    vitra_pipeline_destroy(pipe4);
    vitra_buffer_destroy(vb);
    vitra_buffer_destroy(ib);
    vitra_device_destroy(dev);
    vd_destroy_window(win);
    vd_disconnect(conn);
    free(m.v);
    free(m.idx);
    return 0;
}
