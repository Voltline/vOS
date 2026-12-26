// virgl_proto.h - Virgl Gallium command stream constants (matches virglrenderer 1.0).
#ifndef VITRA_VIRGL_PROTO_H
#define VITRA_VIRGL_PROTO_H

#include <stdint.h>

#define VIRGL_CMD0(cmd, obj, len) ((uint32_t)(cmd) | ((uint32_t)(obj) << 8) | ((uint32_t)(len) << 16))

// virgl_context_cmd
#define VIRGL_CCMD_CREATE_OBJECT        1U
#define VIRGL_CCMD_BIND_OBJECT          2U
#define VIRGL_CCMD_DESTROY_OBJECT       3U
#define VIRGL_CCMD_SET_VIEWPORT_STATE   4U
#define VIRGL_CCMD_SET_FRAMEBUFFER_STATE 5U
#define VIRGL_CCMD_SET_VERTEX_BUFFERS   6U
#define VIRGL_CCMD_CLEAR                7U
#define VIRGL_CCMD_DRAW_VBO             8U
#define VIRGL_CCMD_SET_SAMPLER_VIEWS    10U
#define VIRGL_CCMD_SET_INDEX_BUFFER     11U
#define VIRGL_CCMD_SET_CONSTANT_BUFFER  12U
#define VIRGL_CCMD_SET_STENCIL_REF      13U
#define VIRGL_CCMD_SET_BLEND_COLOR      14U
#define VIRGL_CCMD_SET_SCISSOR_STATE    15U
#define VIRGL_CCMD_BLIT                 16U
#define VIRGL_CCMD_BIND_SAMPLER_STATES  18U
#define VIRGL_CCMD_BIND_SHADER          31U

// virgl_object_type
#define VIRGL_OBJECT_NULL            0U
#define VIRGL_OBJECT_BLEND           1U
#define VIRGL_OBJECT_RASTERIZER      2U
#define VIRGL_OBJECT_DSA             3U
#define VIRGL_OBJECT_SHADER          4U
#define VIRGL_OBJECT_VERTEX_ELEMENTS 5U
#define VIRGL_OBJECT_SAMPLER_VIEW    6U
#define VIRGL_OBJECT_SAMPLER_STATE   7U
#define VIRGL_OBJECT_SURFACE         8U

// pipe_texture_target
#define PIPE_BUFFER     0U
#define PIPE_TEXTURE_2D 2U

// pipe_bind flags
#define PIPE_BIND_DEPTH_STENCIL (1U << 0)
#define PIPE_BIND_RENDER_TARGET (1U << 1)
#define PIPE_BIND_SAMPLER_VIEW  (1U << 3)
#define PIPE_BIND_VERTEX_BUFFER (1U << 4)
#define PIPE_BIND_INDEX_BUFFER  (1U << 5)
#define VIRGL_BIND_SCANOUT      (1U << 18)  // may be shown on the screen (virglrenderer virgl_hw.h)

// pipe_shader_type
#define PIPE_SHADER_VERTEX   0U
#define PIPE_SHADER_FRAGMENT 1U

// pipe_prim_type
#define PIPE_PRIM_TRIANGLES      4U
#define PIPE_PRIM_TRIANGLE_STRIP 5U

// pipe_clear flags
#define PIPE_CLEAR_DEPTH   (1U << 0)
#define PIPE_CLEAR_STENCIL (1U << 1)
#define PIPE_CLEAR_COLOR0  (1U << 2)

// pipe_face
#define PIPE_FACE_NONE  0U
#define PIPE_FACE_FRONT 1U
#define PIPE_FACE_BACK  2U

// pipe_compare_func
#define PIPE_FUNC_NEVER    0U
#define PIPE_FUNC_LESS     1U
#define PIPE_FUNC_EQUAL    2U
#define PIPE_FUNC_LEQUAL   3U
#define PIPE_FUNC_GREATER  4U
#define PIPE_FUNC_NOTEQUAL 5U
#define PIPE_FUNC_GEQUAL   6U
#define PIPE_FUNC_ALWAYS   7U

// pipe_stencil_op
#define PIPE_STENCIL_OP_KEEP      0U
#define PIPE_STENCIL_OP_ZERO      1U
#define PIPE_STENCIL_OP_REPLACE   2U
#define PIPE_STENCIL_OP_INCR      3U
#define PIPE_STENCIL_OP_DECR      4U
#define PIPE_STENCIL_OP_INCR_WRAP 5U
#define PIPE_STENCIL_OP_DECR_WRAP 6U
#define PIPE_STENCIL_OP_INVERT    7U

// pipe_blend_func
#define PIPE_BLEND_ADD              0U
#define PIPE_BLEND_SUBTRACT         1U
#define PIPE_BLEND_REVERSE_SUBTRACT 2U
#define PIPE_BLEND_MIN              3U
#define PIPE_BLEND_MAX              4U

// pipe_blend_factor
#define PIPE_BLENDFACTOR_ONE               1U
#define PIPE_BLENDFACTOR_SRC_COLOR         2U
#define PIPE_BLENDFACTOR_SRC_ALPHA         3U
#define PIPE_BLENDFACTOR_DST_ALPHA         4U
#define PIPE_BLENDFACTOR_DST_COLOR         5U
#define PIPE_BLENDFACTOR_CONST_COLOR       7U
#define PIPE_BLENDFACTOR_ZERO              17U
#define PIPE_BLENDFACTOR_INV_SRC_COLOR     18U
#define PIPE_BLENDFACTOR_INV_SRC_ALPHA     19U
#define PIPE_BLENDFACTOR_INV_DST_ALPHA     20U
#define PIPE_BLENDFACTOR_INV_DST_COLOR     21U
#define PIPE_BLENDFACTOR_INV_CONST_COLOR   23U

// pipe_tex_filter / mipfilter / wrap
#define PIPE_TEX_FILTER_NEAREST    0U
#define PIPE_TEX_FILTER_LINEAR     1U
#define PIPE_TEX_MIPFILTER_NEAREST 0U
#define PIPE_TEX_MIPFILTER_LINEAR  1U
#define PIPE_TEX_MIPFILTER_NONE    2U

#define PIPE_TEX_WRAP_REPEAT        0U
#define PIPE_TEX_WRAP_CLAMP_TO_EDGE 2U
#define PIPE_TEX_WRAP_MIRROR_REPEAT 4U

// virgl_formats (subset matching Vitra)
#define VIRGL_FORMAT_B8G8R8A8_UNORM      1U
#define VIRGL_FORMAT_R8G8B8A8_UNORM      67U
#define VIRGL_FORMAT_Z24_UNORM_S8_UINT   19U
#define VIRGL_FORMAT_S8_UINT_Z24_UNORM   20U
#define VIRGL_FORMAT_Z32_FLOAT           18U
#define VIRGL_FORMAT_R8_UNORM            64U
#define VIRGL_FORMAT_R8G8_UNORM          65U
#define VIRGL_FORMAT_R32_FLOAT           28U
#define VIRGL_FORMAT_R32G32_FLOAT        29U
#define VIRGL_FORMAT_R32G32B32_FLOAT     30U
#define VIRGL_FORMAT_R32G32B32A32_FLOAT  31U
#define VIRGL_FORMAT_R16G16_UINT         186U

#endif // VITRA_VIRGL_PROTO_H
