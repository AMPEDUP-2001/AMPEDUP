#ifndef AMPED_PERFORMANCE_H
#define AMPED_PERFORMANCE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int amped_perf_start(int snow, int refresh, int cap, int scale, const char *quality);
int amped_perf_mark(uint64_t now_ns);
int amped_perf_poll(int menu_open, int focused);
void amped_perf_text(char *status, size_t status_size, char *report, size_t report_size);
void amped_perf_present(uint64_t ns, const char *gpu, int width, int height);
int amped_perf_route(int command);
int amped_perf_pending(void);
int amped_perf_match(const char *path, const char *file, const char *title);
#ifdef __cplusplus
}
#endif
#endif
