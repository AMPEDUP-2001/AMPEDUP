#include "../toolkit/src/d3d/amped_resolution.h"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void)
{
    struct amped_resolution state;
    amped_resolution_reset(&state, 50);
    for (int i = 0; i < 100; ++i) CHECK(!amped_resolution_sample(&state, 36));
    for (unsigned target = 30; target <= 60; target += 30) {
        amped_resolution_reset(&state, target);
        const double budget = 1000.0 / target;
        for (int i = 0; i < 120; ++i) {
            CHECK(!amped_resolution_sample(&state, i % 4 ? budget : -1));
            CHECK(!amped_resolution_sample(&state, 200));
        }
        for (int i = 0; i < 5; ++i) CHECK(!amped_resolution_sample(&state, budget));
        CHECK(amped_resolution_sample(&state, budget) && state.step == 15);
        for (int i = 0; i < 300; ++i) amped_resolution_sample(&state, budget);
        CHECK(state.step == 8);
        amped_resolution_gap(&state);
        amped_resolution_gap(&state);
        CHECK(state.step == 8 && state.cooldown >= 3);
        for (int i = 0; i < 3; ++i) CHECK(!amped_resolution_sample(&state, 1));
        CHECK(state.low == 0 && state.inactive == 0);
        amped_resolution_gap(&state);
        amped_resolution_gap(&state);
        amped_resolution_gap(&state);
        CHECK(state.step == 16 && state.cooldown == 8);
        for (int i = 0; i < 300; ++i) amped_resolution_sample(&state, budget);
        CHECK(state.step == 8);
        for (int i = 0; i < 100; ++i) CHECK(!amped_resolution_sample(&state, budget * .8));
        for (int i = 0; i < 44; ++i) CHECK(!amped_resolution_sample(&state, 4));
        CHECK(amped_resolution_sample(&state, 4) && state.step == 9);
        for (int i = 0; i < 550; ++i) amped_resolution_sample(&state, 4);
        CHECK(state.step == 16);
    }
    amped_resolution_reset(&state, 30);
    for (int i = 0; i < 180; ++i) CHECK(!amped_resolution_sample(&state, 20));
    amped_resolution_reset(&state, 60);
    for (int i = 0; i < 180; ++i) amped_resolution_sample(&state, 20);
    CHECK(state.step == 8);
    return 0;
}
