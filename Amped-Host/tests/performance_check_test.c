#include "../toolkit/src/overlay/amped_performance.h"
#include <stdio.h>
#include <string.h>
#include <windows.h>
static const char *scene = "Hud";
int amped_perf_scene(char *s, unsigned n)
{
    snprintf(s, n, "%s", scene);
    return 1;
}
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #x);                                        \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)
int main(void)
{
    char status[128], report[1536];
    CHECK(!amped_perf_start(1, 100, 60, 4, "Native"));
    CHECK(amped_perf_start(0, 100, 60, 4, "Native"));
    amped_perf_poll(0, 1);
    uint64_t t = 1000000000;
    amped_perf_present(t, "Test GPU", 1920, 1080);
    for (int i = 0; i < 1498; i++) {
        t += 20000000;
        amped_perf_present(t, "Test GPU", 1920, 1080);
    }
    CHECK(amped_perf_mark(t + 1000000));
    amped_perf_present(t + 40000000, "Test GPU", 1920, 1080);
    amped_perf_poll(0, 1);
    amped_perf_text(status, sizeof status, report, sizeof report);
    CHECK(strstr(report, "1499 new-frame intervals in 30.0 s"));
    CHECK(strstr(report, "p99 20.0 | max 40.0"));
    CHECK(strstr(report, "1 over 25.0 ms"));
    CHECK(strstr(report, "F8 at 30.0s: 40.0 ms nearby max"));
    CHECK(amped_perf_start(0, 60, 0, 1, "Native"));
    amped_perf_poll(0, 1);
    amped_perf_present(t, "Test GPU", 800, 600);
    amped_perf_present(t + 20000000, "Test GPU", 1024, 768);
    amped_perf_text(status, sizeof status, report, sizeof report);
    CHECK(strstr(status, "Window size changed") && !*report);
    scene = "MainMenu";
    CHECK(amped_perf_start(1, 60, 60, 1, "Native"));
    CHECK(amped_perf_pending() && amped_perf_route(16) && amped_perf_route(17));
    CHECK(!amped_perf_match("other.res", NULL, "Air Addict 2"));
    CHECK(amped_perf_match("D:\\resource\\DVDReplays\\AIR ADDICT.res", NULL, ""));
    CHECK(!amped_perf_route(20));
    return 0;
}
