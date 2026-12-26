// pipeline.c - pipelines: a copy of the description with its defaults filled in, checked once
#include "internal.h"

#include <stdlib.h>
#include <string.h>

vitra_result vitra_pipeline_create(vitra_device *dev, const vitra_pipeline_desc *d, vitra_pipeline **out)
{
    if (!dev || !d || !out) return VITRA_ERROR_INVALID;
    *out = NULL;
    vitra_pipeline *p = calloc(1, sizeof(*p));
    if (!p) return VITRA_ERROR_OUT_OF_MEMORY;
    p->dev = dev;
    memcpy(&p->d, d, d->struct_size && d->struct_size < sizeof(p->d) ? d->struct_size : sizeof(p->d));
    vitra_pipeline_desc *q = &p->d;
    q->struct_size = sizeof(*q);
    if (!q->vertex_fn || !q->fragment_fn || q->nvaryings > VITRA_MAX_VARYINGS) {
        vt_warn(dev, "vitra_pipeline_create", "a pipeline needs both shaders and at most %d varyings", VITRA_MAX_VARYINGS);
        free(p);
        return VITRA_ERROR_INVALID;
    }
    while (p->nattributes < VITRA_MAX_ATTRIBUTES && q->attributes[p->nattributes].format != VITRA_ATTR_NONE) {
        const vitra_attribute *a = &q->attributes[p->nattributes];
        if (a->format > VITRA_ATTR_UINT16X2 || a->buffer >= VITRA_MAX_VERTEX_BUFFERS) {
            vt_warn(dev, "vitra_pipeline_create", "attribute %u: bad format or buffer slot", p->nattributes);
            free(p);
            return VITRA_ERROR_INVALID;
        }
        p->nattributes++;
    }
    if (q->write_mask == 0) q->write_mask = VITRA_WRITE_ALL;
    if (q->stencil_read_mask == 0) q->stencil_read_mask = 0xff;
    if (q->stencil_write_mask == 0) q->stencil_write_mask = 0xff;
    if (q->samples == 0) q->samples = 1;
    *out = p;
    return VITRA_OK;
}

void vitra_pipeline_destroy(vitra_pipeline *p)
{
    if (!p) return;
    vt_virgl_pipe_destroy(p);
    free(p);
}
