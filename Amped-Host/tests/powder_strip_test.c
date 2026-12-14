#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>
#include "nv2a_powder_strip.h"

int main(void)
{
    uint32_t ix[12] = {0,1,3,0,3,2,2,3,5,2,5,4};
    float v[72] = {0}, ref[72];
    for (int j=0; j<3; ++j) {
        float *p=v+j*24;
        p[0]=p[12]=1908.f-j; p[2]=p[14]=-1068.f+j;
        p[12]+=j==1?-1.59f:1.5f;
        p[14]+=j==1?-.65f:1.05f;
        p[13]=2890.7f; p[19]=.68f; p[20]=1.f; p[9]=p[21]=j*.2f;
    }
    memcpy(ref,v,sizeof v);
    assert(!amped_unfold_spray(v,5,ix,12));
    assert(!amped_unfold_spray(v,6,ix,11));
    ix[0]=UINT32_MAX;
    assert(!amped_unfold_spray(v,6,ix,12)); ix[0]=0;
    ix[6]=0;
    assert(!amped_unfold_spray(v,6,ix,12)); ix[6]=2;
    v[33]=0.f;
    assert(!amped_unfold_spray(v,6,ix,12)); v[33]=.2f;
    v[60]-=3.f;
    assert(!amped_unfold_spray(v,6,ix,12)); v[60]+=3.f;
    assert(!memcmp(v,ref,sizeof v));
    assert(amped_unfold_spray(v,6,ix,12)==1);
    assert(v[36]>v[24] && v[38]>v[26]);
    for (int i=0;i<72;++i) if(i!=36 && i!=38) assert(v[i]==ref[i]);
    assert(!amped_unfold_spray(v,6,ix,12));
    return 0;
}
