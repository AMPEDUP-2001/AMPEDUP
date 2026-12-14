/* AMPEDUP r14 title state, isolated from the reusable renderer. These anchors
 * are already used by the shipped HUD/aspect implementation. Never jitter a
 * preview/menu just because it happens to reuse the main world depth target. */
#include "../toolkit/src/d3d/nv2a_temporal_sdk.h"
#include "../toolkit/src/kernel/nv2a_backend_common.h"
#include <windows.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
extern ptrdiff_t g_xbox_mem_offset;
static int title_read(uint32_t address, void *out, size_t size)
{
    uint64_t end = (uint64_t)address + size;
    if (!g_xbox_mem_offset || !((address >= 0x10000 && end <= 0x04000000)
                              || (address >= 0x80000000 && end <= 0x84000000))) return 0;
    SIZE_T copied = 0;
    return ReadProcessMemory(GetCurrentProcess(), (void *)((uintptr_t)g_xbox_mem_offset + address), out, size, &copied)
        && copied == size;
}
int amped_perf_scene(char *label, unsigned capacity)
{
    uint32_t manager, name;
    if (capacity < 2 || !title_read(0x19e8b0,&manager,4) || manager > UINT32_MAX-0x38 ||
        !title_read(manager+0x38,&name,4) || !title_read(name,label,capacity-1)) return 0;
    label[capacity-1]=0;
    return 1;
}
static int title_gameplay(uint32_t frame, uint64_t *epoch)
{
    static uint32_t previous = UINT32_MAX, last_camera;
    static uint64_t scene = 1;
    static unsigned consecutive;
    static int eligible;
    if (frame != previous) {
        uint32_t manager = 0, name = 0, engine = 0, camera = 0;
        char label[32] = {0};
        int next = frame == previous + 1u;
        previous = frame;
        int valid = title_read(0x19e8b0, &manager, 4) && manager <= UINT32_MAX-0x38
            && title_read(manager+0x38, &name, 4) && title_read(name,label,sizeof label-1)
            && title_read(0x18f7c8,&engine,4) && engine <= UINT32_MAX-0x10
            && title_read(engine+0x10,&camera,4) && camera && !_stricmp(label,"HUD");
        int changed = last_camera && camera != last_camera;
        /* Within an already confirmed run a camera cut must invalidate
         * history, but current-frame lighting should survive the cut. */
        int lit_cut = changed && eligible && valid && next
            && (nv2a_host_world_fx() & NV2A_WORLD_LIGHT_MASK);
        if (!valid || !next || (changed && !lit_cut)) consecutive = 0;
        if (valid && consecutive < 3) ++consecutive;
        int current = valid && consecutive == 3;
        if (current != eligible || lit_cut) {
            ++scene;
            (fprintf)(stderr,"[TEMPORAL_TITLE] gameplay=%d epoch=%llu frame=%u camera=%08X\n",
                current,(unsigned long long)scene,frame,camera);
        }
        eligible = current; last_camera = camera;
    }
    if (epoch) *epoch = scene;
    return eligible;
}
__attribute__((constructor)) static void temporal_register_title(void)
{
    nvk_temporal_sdk_set_gameplay_query(title_gameplay);
}
