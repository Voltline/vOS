// vitra_vsl_test - tests runtime Vitra Shader Language (.vsl) compilation via
// vitra_shader_compile() (vslc --shared + clang -shared + dlopen).
#include "vitra.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *SRC =
    "uniform Tint : 0 {\n"
    "    color: vec3;\n"
    "    alpha: f32;\n"
    "}\n"
    "texture albedo : 0;\n"
    "in 0 a_pos: vec2;\n"
    "in 1 a_uv: vec2;\n"
    "varying 0 v_uv: vec2;\n"
    "@vertex\n"
    "func vs_main() -> vec4 {\n"
    "    v_uv = a_uv;\n"
    "    return vec4(a_pos, 0.0, 1.0);\n"
    "}\n"
    "@fragment\n"
    "func fs_main() -> vec4 {\n"
    "    let texel: vec4 = sample(albedo, v_uv);\n"
    "    if (v_uv.x > 0.75) { discard; }\n"
    "    return vec4(texel.rgb * Tint.color, Tint.alpha);\n"
    "}\n";

int main(void)
{
    vitra_device *dev = NULL;
    if (vitra_device_create(NULL, &dev) != VITRA_OK) {
        fprintf(stderr, "vitra_vsl_test: device create failed\n");
        return 1;
    }
    vitra_shader *sh = NULL;
    vitra_result r = vitra_shader_compile(dev, SRC, &sh);
    if (r != VITRA_OK) {
        fprintf(stderr, "vitra_vsl_test: compile failed (%s)\n", vitra_result_name(r));
        vitra_device_destroy(dev);
        return 1;
    }
    if (vitra_shader_nvaryings(sh) != 2 || (vitra_shader_flags(sh) & VITRA_PIPELINE_DISCARDS) == 0) {
        fprintf(stderr, "vitra_vsl_test: unexpected metadata (nv=%u flags=%u)\n",
                vitra_shader_nvaryings(sh), vitra_shader_flags(sh));
        vitra_shader_destroy(sh);
        vitra_device_destroy(dev);
        return 1;
    }

    vitra_texture *rt = NULL, *tex = NULL;
    vitra_texture_desc rtd = {sizeof(rtd), VITRA_FORMAT_RGBA8, 32, 32, 1, 1, VITRA_TEXTURE_TARGET};
    vitra_texture_desc ttd = {sizeof(ttd), VITRA_FORMAT_RGBA8, 2, 2, 1, 1, VITRA_TEXTURE_SAMPLED};
    if (vitra_texture_create(dev, &rtd, &rt) != VITRA_OK ||
        vitra_texture_create(dev, &ttd, &tex) != VITRA_OK) return 1;
    uint8_t white[16] = {
        255, 255, 255, 255,  255, 255, 255, 255,
        255, 255, 255, 255,  255, 255, 255, 255,
    };
    vitra_texture_write(tex, 0, 0, 0, 2, 2, white, 8);
    vitra_sampler *smp = NULL;
    vitra_sampler_desc sd = {sizeof(sd), VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST, VITRA_FILTER_NEAREST,
                             VITRA_ADDRESS_CLAMP, VITRA_ADDRESS_CLAMP, 0, 0, 0};
    if (vitra_sampler_create(dev, &sd, &smp) != VITRA_OK) return 1;

    float verts[16] = {
        -1.0f,  1.0f, 0.0f, 0.0f,
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
    };
    vitra_buffer *vb = NULL;
    vitra_buffer_desc bd = {sizeof(bd), sizeof(verts), VITRA_BUFFER_VERTEX};
    if (vitra_buffer_create(dev, &bd, verts, &vb) != VITRA_OK) return 1;

    vitra_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.struct_size = sizeof(pd);
    pd.vertex_fn = vitra_shader_vertex(sh);
    pd.fragment_fn = vitra_shader_fragment(sh);
    pd.nvaryings = vitra_shader_nvaryings(sh);
    pd.flags = vitra_shader_flags(sh);
    pd.topology = VITRA_TRIANGLE_STRIP;
    pd.attributes[0] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 0};
    pd.attributes[1] = (vitra_attribute){VITRA_ATTR_FLOAT2, 0, 8};
    pd.buffers[0].stride = 16;
    vitra_pipeline *pipe = NULL;
    if (vitra_pipeline_create(dev, &pd, &pipe) != VITRA_OK) return 1;

    struct { float color[3]; float alpha; } tint = {{0.5f, 1.0f, 0.25f}, 1.0f};
    vitra_cmdlist *l = NULL;
    if (vitra_cmdlist_create(dev, &l) != VITRA_OK) return 1;
    vitra_pass_desc pass = {
        .struct_size = sizeof(pass),
        .color = rt, .color_load = VITRA_LOAD_CLEAR, .clear_color = {0, 0, 0, 1},
        .depth_load = VITRA_LOAD_CLEAR, .clear_depth = 1.0f,
    };
    vitra_cmd_begin_pass(l, &pass);
    vitra_cmd_set_pipeline(l, pipe);
    vitra_cmd_set_uniforms(l, 0, &tint, sizeof(tint));
    vitra_cmd_set_texture(l, 0, tex, smp);
    vitra_cmd_set_vertex_buffer(l, 0, vb, 0);
    vitra_cmd_draw(l, 4, 1, 0, 0);
    vitra_cmd_end_pass(l);
    if (vitra_submit(dev, &l, 1, NULL) != VITRA_OK) return 1;

    uint32_t left = 0, right = 0;
    vitra_texture_read(rt, 0, 8, 16, 1, 1, &left, 0);
    vitra_texture_read(rt, 0, 28, 16, 1, 1, &right, 0);
    int lr = (int)(left & 0xff), lg = (int)((left >> 8) & 0xff), lb = (int)((left >> 16) & 0xff);
    int ok = (lr >= 125 && lr <= 130 && lg >= 253 && lb >= 62 && lb <= 66 && (right & 0xffffffu) == 0);
    if (!ok) {
        fprintf(stderr, "vitra_vsl_test: FAIL left=(%d,%d,%d) right=0x%x\n", lr, lg, lb, right);
    } else {
        printf("[TEST] vitra_vsl_runtime: PASS\n");
    }

    vitra_cmdlist_destroy(l);
    vitra_pipeline_destroy(pipe);
    vitra_shader_destroy(sh);
    vitra_buffer_destroy(vb);
    vitra_sampler_destroy(smp);
    vitra_texture_destroy(tex);
    vitra_texture_destroy(rt);
    vitra_device_destroy(dev);
    return ok ? 0 : 1;
}
