#include "../toolkit/src/d3d/amped_temporal_vertices.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    uint64_t serial=0;
    float defaults[64], vertices[24];
    for (int i=0; i<64; ++i) defaults[i]=(float)-i;
    for (int i=0; i<24; ++i) vertices[i]=(float)(10+i);
    int slots[]={15,2};
    TemporalVertexStore *s=temporal_vertices_make(NULL,&serial,3,2,slots,defaults,vertices);
    CHECK(s && s->references==1 && s->revision==1);
    for (int i=0; i<3; ++i) for (int k=0; k<64; ++k)
        CHECK(s->expanded[i*64+k] == (k/4==15 ? vertices[8*i+k%4] :
              k/4==2 ? vertices[8*i+4+k%4] : defaults[k]));
    for (unsigned frame=0; frame<300; ++frame) {
        TemporalVertexStore *next=temporal_vertices_make(s,&serial,3,2,slots,defaults,vertices);
        CHECK(next==s && next->references==2 && serial==1);
        temporal_vertices_drop(s);
        s=next;
    }
    for (int change=0; change<6; ++change) {
        vertices[23]=change==0 ? -1.f : 33.f;
        defaults[42]=change==1 ? -5.f : -42.f;
        slots[1]=change==2 ? 15 : 2;
        TemporalVertexStore *t=temporal_vertices_make(s,change==3 ? NULL : &serial,
            change==4 ? 2 : 3,change==5 ? 1 : 2,slots,defaults,vertices);
        CHECK(t && s!=t && t->revision!=s->revision && s->references==1);
        if (change==2) CHECK(t->expanded[60]==vertices[4]);
        if (change==3) CHECK(!t->revision && !memcmp(t->expanded,s->expanded,3*64*sizeof(float)));
        temporal_vertices_drop(t);
    }
    slots[1]=-1;
    CHECK(!temporal_vertices_make(s,&serial,3,2,slots,defaults,vertices));
    CHECK(!temporal_vertices_make(s,&serial,8193,2,slots,defaults,vertices));
    serial=UINT64_MAX;
    TemporalVertexStore *uncached=temporal_vertices_make(s,&serial,3,1,slots,defaults,vertices);
    CHECK(uncached && !uncached->revision);
    temporal_vertices_drop(uncached);
    temporal_vertices_drop(s);
    temporal_vertices_drop(NULL);
    return 0;
}
