/* AMPEDUP! Render-only repair for an isolated inside-out spray7 ribbon row.
 * Each pair starts at the carve and ends at the airborne edge. Some turns
 * reverse a single edge horizontally, folding both adjacent quads. */
#ifndef NV2A_POWDER_STRIP_H
#define NV2A_POWDER_STRIP_H
#include <stdint.h>

static inline unsigned amped_unfold_spray(float *vertices, unsigned count,
                                         const uint32_t *idx, unsigned nidx)
{
    unsigned repaired = 0;
    for (unsigned k = 0; k <= nidx && nidx - k >= 12; k += 6) {
        uint32_t a = idx[k];
        if (count < 6 || a > count - 6 || (a & 1u)) continue;
        const uint32_t *ix = idx + k;
        if (ix[1]!=a+1 || ix[2]!=a+3 || ix[3]!=a || ix[4]!=a+3 || ix[5]!=a+2 ||
            ix[6]!=a+2 || ix[7]!=a+3 || ix[8]!=a+5 || ix[9]!=a+2 || ix[10]!=a+5 || ix[11]!=a+4)
            continue;
        float *p = vertices + 12*a, *q = p + 24, *r = q + 24;
        if (p[8]!=0 || p[20]!=1 || q[8]!=0 || q[20]!=1 || r[8]!=0 || r[20]!=1 ||
            !(p[9]<q[9] && q[9]<r[9])) continue;
        float ax=p[12]-p[0], az=p[14]-p[2], bx=q[12]-q[0], bz=q[14]-q[2];
        float cx=r[12]-r[0], cz=r[14]-r[2];
        float ac=ax*cx+az*cz, ab=ax*bx+az*bz, bc=bx*cx+bz*cz;
        if (!(ac>0.f && ab<0.f && bc<0.f)) continue;
        float aa=ax*ax+az*az, bb=bx*bx+bz*bz, cc=cx*cx+cz*cz;
        if (ac*ac < .75f*aa*cc || ab*ab < .5f*aa*bb || bc*bc < .5f*bb*cc) continue;
        /* Keep the base, vertical lift, UVs and vertex opacity untouched. */
        q[12]=q[0]+.5f*(ax+cx);
        q[14]=q[2]+.5f*(az+cz);
        ++repaired;
        k += 6;
    }
    return repaired;
}
#endif
