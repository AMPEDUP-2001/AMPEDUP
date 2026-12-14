#ifndef AMPED_TEMPORAL_VERTICES_H
#define AMPED_TEMPORAL_VERTICES_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Immutable after publication. Only the executor holds references, at most
 * one from each consecutive frame list. GPU slots have their own copies. */
typedef struct {
    uint64_t revision;
    unsigned references, count, nf4;
    int slots[16];
    float defaults[64];
    float expanded[]; /* followed by compact attributes when nf4 != 0 */
} TemporalVertexStore;

static void temporal_vertices_drop(TemporalVertexStore *s)
{
    if (s && !--s->references) free(s);
}

/* Exact input comparison avoids trusting guest addresses or topology. Reuse
 * can be disabled by passing a null serial. Never recycle a revision even
 * after a camera cut. Revision zero always forces an upload. */
static TemporalVertexStore *temporal_vertices_make(TemporalVertexStore *old,
    uint64_t *serial, unsigned count, unsigned nf4, const int *slots,
    const void *defaults, const float *vertices)
{
    if (!count || count > 8192 || !nf4 || nf4 > 16 || !slots || !vertices || !defaults) return NULL;
    for (unsigned k=0; k<nf4; ++k)
        if ((unsigned)slots[k] >= 16) return NULL;
    const size_t expanded=(size_t)count*64;
    const size_t packed=serial ? (size_t)count*nf4*4*sizeof(float) : 0;
    if (serial && old && old->revision && old->count==count && old->nf4==nf4 &&
        !memcmp(old->slots,slots,nf4*sizeof(int)) &&
        !memcmp(old->defaults,defaults,sizeof old->defaults) &&
        !memcmp(old->expanded+expanded,vertices,packed)) {
        ++old->references;
        return old;
    }
    TemporalVertexStore *s=malloc(sizeof *s+expanded*sizeof(float)+packed);
    if (!s) return NULL;
    s->references=1;
    s->count=count;
    s->nf4=serial ? nf4 : 0;
    s->revision=serial && *serial<UINT64_MAX ? ++*serial : 0;
    if (serial) {
        memcpy(s->defaults,defaults,sizeof s->defaults);
        memcpy(s->slots,slots,nf4*sizeof(int));
        memcpy(s->expanded+expanded,vertices,packed);
    }
    for (unsigned i=0; i<count; ++i) {
        float *out=s->expanded+(size_t)i*64;
        memcpy(out,defaults,sizeof s->defaults);
        for (unsigned k=0; k<nf4; ++k)
            memcpy(out+slots[k]*4,vertices+((size_t)i*nf4+k)*4,4*sizeof(float));
    }
    return s;
}
#endif
