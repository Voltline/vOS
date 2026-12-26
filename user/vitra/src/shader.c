// shader.c - runtime .vsl shader compilation via vslc + clang + dlopen().
#define _GNU_SOURCE
#include "internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

typedef void (*vsl_sample_quad_fn)(const vitra_texture *, const vitra_sampler *,
                                   const float [4], const float [4], float [4][4]);
typedef void (*vsl_bind_rt_fn)(vsl_sample_quad_fn);

struct vitra_shader {
    void *dl;
    vitra_vertex_fn vs;
    vitra_fragment_fn fs;
    uint32_t nvaryings;
    uint32_t flags;
    char so_path[128];
};

static int run_tool(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

vitra_result vitra_shader_compile(vitra_device *dev, const char *vsl_source, vitra_shader **out)
{
    if (!dev || !vsl_source || !out) return VITRA_ERROR_INVALID;
    *out = NULL;

    static _Atomic uint32_t seq = 0;
    uint32_t id = atomic_fetch_add(&seq, 1u) + 1u;
    unsigned pid = (unsigned)getpid();
    char vsl_path[128], c_path[128], so_path[128];
    snprintf(vsl_path, sizeof(vsl_path), "/tmp/vitra_vsl_%u_%u.vsl", pid, id);
    snprintf(c_path, sizeof(c_path), "/tmp/vitra_vsl_%u_%u.c", pid, id);
    snprintf(so_path, sizeof(so_path), "/tmp/vitra_vsl_%u_%u.so", pid, id);

    FILE *f = fopen(vsl_path, "wb");
    if (!f) return VITRA_ERROR_OUT_OF_MEMORY;
    size_t len = strlen(vsl_source);
    if (len > 0 && fwrite(vsl_source, 1, len, f) != len) {
        fclose(f);
        unlink(vsl_path);
        return VITRA_ERROR_INVALID;
    }
    fclose(f);

    const char *vslc = getenv("VSL_VSLC");
    if (!vslc || !vslc[0]) vslc = "/usr/bin/vslc";
    const char *cc = getenv("VSL_CC");
    if (!cc || !cc[0]) cc = "/usr/bin/clang";

    char *vslc_argv[] = {(char *)vslc, vsl_path, "-o", c_path, "--shared", NULL};
    if (run_tool(vslc_argv) != 0) {
        vt_warn(dev, "vitra_shader_compile", "vslc failed");
        unlink(vsl_path);
        unlink(c_path);
        return VITRA_ERROR_INVALID;
    }

    char *cc_argv[] = {(char *)cc, "-std=gnu11", "-O2", "-shared", "-fPIC",
                       "-I/usr/include", c_path, "-lm", "-o", so_path, NULL};
    if (run_tool(cc_argv) != 0) {
        vt_warn(dev, "vitra_shader_compile", "clang failed to compile generated shader");
        unlink(vsl_path);
        unlink(c_path);
        unlink(so_path);
        return VITRA_ERROR_INVALID;
    }
    unlink(vsl_path);
    unlink(c_path);

    void *dl = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        vt_warn(dev, "vitra_shader_compile", "dlopen failed: %s", dlerror());
        unlink(so_path);
        return VITRA_ERROR_UNSUPPORTED;
    }

    vsl_bind_rt_fn bind = (vsl_bind_rt_fn)dlsym(dl, "vitra_vsl_bind_rt");
    vitra_vertex_fn *vs_sym = (vitra_vertex_fn *)dlsym(dl, "vitra_vsl_vs");
    vitra_fragment_fn *fs_sym = (vitra_fragment_fn *)dlsym(dl, "vitra_vsl_fs");
    uint32_t *nv_sym = (uint32_t *)dlsym(dl, "vitra_vsl_nvaryings");
    uint32_t *fl_sym = (uint32_t *)dlsym(dl, "vitra_vsl_flags");
    if (!bind || !vs_sym || !fs_sym || !nv_sym || !fl_sym) {
        vt_warn(dev, "vitra_shader_compile", "missing exported shader symbols");
        dlclose(dl);
        unlink(so_path);
        return VITRA_ERROR_INVALID;
    }
    bind(vitra_sample_quad);
    const char **vs_tgsi = (const char **)dlsym(dl, "vitra_vsl_vs_tgsi");
    const char **fs_tgsi = (const char **)dlsym(dl, "vitra_vsl_fs_tgsi");
    if (vs_tgsi && fs_tgsi && *vs_tgsi && *fs_tgsi) {
        vitra_register_shader_ir(*vs_sym, *fs_sym, *vs_tgsi, *fs_tgsi);
    }

    vitra_shader *s = calloc(1, sizeof(*s));
    if (!s) {
        dlclose(dl);
        unlink(so_path);
        return VITRA_ERROR_OUT_OF_MEMORY;
    }
    s->dl = dl;
    s->vs = *vs_sym;
    s->fs = *fs_sym;
    s->nvaryings = *nv_sym;
    s->flags = *fl_sym;
    snprintf(s->so_path, sizeof(s->so_path), "%s", so_path);
    *out = s;
    return VITRA_OK;
}

vitra_vertex_fn vitra_shader_vertex(const vitra_shader *s) { return s ? s->vs : NULL; }
vitra_fragment_fn vitra_shader_fragment(const vitra_shader *s) { return s ? s->fs : NULL; }
uint32_t vitra_shader_nvaryings(const vitra_shader *s) { return s ? s->nvaryings : 0; }
uint32_t vitra_shader_flags(const vitra_shader *s) { return s ? s->flags : 0; }

void vitra_shader_destroy(vitra_shader *s)
{
    if (!s) return;
    if (s->dl) dlclose(s->dl);
    if (s->so_path[0]) unlink(s->so_path);
    free(s);
}
