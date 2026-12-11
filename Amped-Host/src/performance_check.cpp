/* AMPEDUP player pacing check. The render thread only timestamps successful
 * new-frame presents during the sample. Formatting runs on the UI thread. */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>
#include <windows.h>
#include <stdint.h>
#include "../toolkit/src/overlay/amped_performance.h"

extern "C" int amped_perf_scene(char *, unsigned);
enum Phase { Idle, Main, Theater, Scan, ReplayLoad, LiveWait, Recording, Finished };
static std::atomic<Phase> phase{Idle};
static std::mutex guard;
static constexpr unsigned duration = 30;
static bool replay, warmup;
static uint64_t deadline, next_poll, first, last, scan_after, warm_until;
static int scans, hz, cap, scale, width, height, marks;
static uint64_t marker[8];
static char gpu[256], quality[128], status[128] = "Ready", report[1536];
static std::vector<float> intervals;

static void stop(const char *reason)
{
    snprintf(status, sizeof status, "%s", reason);
    if (getenv("RECOMP_OVERLAY_TEST"))
        (fprintf)(stderr, "[PERF_CHECK] %s\n", reason);
    phase.store(Idle);
}

extern "C" int amped_perf_start(int snow, int refresh, int fps, int factor, const char *settings)
{
    char scene[32] = {};
    amped_perf_scene(scene, sizeof scene);
    std::lock_guard<std::mutex> lock(guard);
    if (snow && _stricmp(scene, "MainMenu")) {
        snprintf(status, sizeof status, "Start the Snow Summit check at the main menu.");
        return 0;
    }
    replay = snow != 0;
    warmup = replay || _stricmp(scene, "Hud") != 0;
    hz = refresh;
    cap = fps;
    scale = factor;
    scans = marks = 0;
    first = last = next_poll = scan_after = warm_until = 0;
    snprintf(quality, sizeof quality, "%s", settings);
    intervals.clear();
    intervals.reserve(32768);
    report[0] = 0;
    deadline = GetTickCount64() + (snow ? 60000 : 120000);
    snprintf(status, sizeof status, "%s",
             snow ? "Opening Air Addict in Replay Theater..." : "Waiting for a run. F8 marks a hitch.");
    phase.store(snow ? Main : LiveWait);
    return 1;
}

extern "C" int amped_perf_route(int command)
{
    Phase p = phase.load();
    if (command == 20)
        return p == Theater || p == Scan;
    if (command == 16 && p == Main)
        return phase.compare_exchange_strong(p, Theater);
    if (command == 17 && p == Theater)
        return phase.compare_exchange_strong(p, Scan);
    if (command != 18 || p != Scan)
        return 0;
    std::lock_guard<std::mutex> lock(guard);
    if (phase.load() != Scan || GetTickCount64() < scan_after)
        return 0;
    scan_after = GetTickCount64() + 120;
    if (++scans > 40) {
        stop("Air Addict could not be selected. Return to the main menu to retry.");
        return 0;
    }
    return 1;
}
extern "C" int amped_perf_pending(void) { return phase.load() == Main; }
extern "C" int amped_perf_match(const char *a, const char *b, const char *c)
{
    if (phase.load() != Scan)
        return 0;
    for (const char *name : {a, b, c}) {
        if (!name)
            continue;
        const char *leaf = name;
        for (const char *p = name; *p; ++p)
            if (*p == '\\' || *p == '/')
                leaf = p + 1;
        if (!_stricmp(leaf, "Air Addict") || !_stricmp(leaf, "Air Addict.res")) {
            Phase expected = Scan;
            return phase.compare_exchange_strong(expected, ReplayLoad);
        }
    }
    return 0;
}
extern "C" void amped_perf_present(uint64_t t, const char *device, int w, int h)
{
    if (phase.load(std::memory_order_relaxed) != Recording)
        return;
    std::lock_guard<std::mutex> lock(guard);
    if (phase.load() != Recording)
        return;
    if (!first) {
        first = last = t;
        width = w;
        height = h;
        snprintf(gpu, sizeof gpu, "%s", device);
        return;
    }
    if (w != width || h != height) {
        stop("Window size changed. Start a new check.");
        return;
    }
    if (t <= last)
        return;
    intervals.push_back((float)((t - last) / 1e6));
    last = t;
    if (last - first >= duration * 1000000000ull)
        phase.store(Finished);
}
extern "C" int amped_perf_mark(uint64_t now)
{
    std::lock_guard<std::mutex> lock(guard);
    if (phase.load() != Recording || !first || marks == 8)
        return 0;
    marker[marks++] = now >= first ? now - first : 0;
    return 1;
}
static void finish_report()
{
    if (intervals.empty()) {
        stop("No new Vulkan frames recorded.");
        return;
    }
    double sec = (last - first) / 1e9;
    int target = cap > 0 && hz > 0 ? std::min(cap, hz) : std::max(cap, hz);
    if (!target)
        target = 60;
    const double budget = 1000.0 / target;
    char notes[360] = "";
    size_t used = 0;
    for (int i = 0; i < marks; ++i) {
        double clock = 0, peak = 0, at = marker[i] / 1e6;
        for (float ms : intervals) {
            double begin = clock;
            clock += ms;
            if (begin <= at + 500 && clock >= at - 500)
                peak = std::max(peak, (double)ms);
        }
        used += (size_t)snprintf(notes + used, sizeof notes - used, "\nF8 at %.1fs: %.1f ms nearby max",
                                 at / 1000, peak);
    }
    std::sort(intervals.begin(), intervals.end());
    auto percentile = [](double p) { return intervals[(size_t)std::ceil(intervals.size() * p) - 1]; };
    auto count_over = [](double v) {
        return (size_t)(intervals.end() - std::upper_bound(intervals.begin(), intervals.end(), v));
    };
    char captext[24], hztext[24];
    if (cap)
        snprintf(captext, sizeof captext, "%d FPS", cap);
    else
        strcpy(captext, "off");
    if (hz)
        snprintf(hztext, sizeof hztext, "%d Hz", hz);
    else
        strcpy(hztext, "unknown Hz");
    snprintf(report, sizeof report,
             "AMPEDUP! | %s\nGPU: %s\nOutput: %dx%d | %s | cap %s | scale %dx\n"
             "%s\n%zu new-frame intervals in %.1f s | %.1f frames/s\nMedian %.1f ms | p95 %.1f | p99 %.1f | "
             "max %.1f\n"
             "%zu over %.1f ms (target budget + 1 ms)\n%zu over %.1f ms (1.5x budget)\n"
             "Vulkan present-return intervals; monitor scanout unmeasured.%s",
             replay ? "Snow Summit / Air Addict" : "Live run", gpu, width, height, hztext, captext, scale,
             quality, intervals.size(), sec, intervals.size() / sec, percentile(.5), percentile(.95),
             percentile(.99), intervals.back(), count_over(budget + 1), budget + 1, count_over(1.5 * budget),
             1.5 * budget, notes);
    stop("Check complete. Copy report below.");
}
extern "C" int amped_perf_poll(int menu_open, int focused)
{
    Phase p = phase.load(std::memory_order_relaxed);
    if (p == Idle)
        return 0;
    std::unique_lock<std::mutex> lock(guard);
    p = phase.load();
    if (p == Finished) {
        finish_report();
        return replay && *report;
    }
    uint64_t now = GetTickCount64();
    if (now > deadline) {
        stop("Check timed out. Start a new check.");
        return 0;
    }
    if (p == Idle || now < next_poll)
        return 0;
    next_poll = now + 50;
    lock.unlock(); // Do not block a renderer timestamp while reading the game state.
    char scene[32] = {};
    int hud = amped_perf_scene(scene, sizeof scene) && !_stricmp(scene, "Hud");
    lock.lock();
    if (phase.load() != p)
        return 0;
    if (p == Recording) {
        if (menu_open)
            stop("Settings opened before 30 seconds. Start a new check.");
        else if (!focused)
            stop("Game window lost focus. Start a new check.");
        else if (!hud) {
            if (getenv("RECOMP_OVERLAY_TEST"))
                (fprintf)(stderr, "[PERF_CHECK] Left HUD for %.31s\n", scene);
            stop("Riding ended or paused. Start a new check.");
        }
    } else if ((p == ReplayLoad || p == LiveWait) && hud && !menu_open && focused) {
        if (warmup) {
            if (!warm_until)
                warm_until = now + 3000;
            if (now < warm_until)
                return 0;
        }
        snprintf(status, sizeof status, "Recording 30 seconds. Press F8 to mark a hitch.");
        if (getenv("RECOMP_OVERLAY_TEST"))
            (fprintf)(stderr, "[PERF_CHECK] Recording %s\n", replay ? "Air Addict" : "live");
        deadline = now + 55000;
        phase.store(Recording);
    } else if (p == ReplayLoad && warm_until)
        stop("Replay warm-up interrupted. Start a new check.");
    else if (p == LiveWait)
        warm_until = 0;
    return 0;
}
extern "C" void amped_perf_text(char *s, size_t n, char *r, size_t m)
{
    std::lock_guard<std::mutex> lock(guard);
    snprintf(s, n, "%s", status);
    snprintf(r, m, "%s", report);
}
