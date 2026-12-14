#pragma once

/* Quantize to sixteenths of the selected maximum. Bound the floor at
 * half scale and never drop below the original world size. */
struct amped_resolution {
    unsigned target, step, high, low, cooldown, inactive;
};

static inline void amped_resolution_reset(struct amped_resolution *r, unsigned target)
{
    *r = (struct amped_resolution){ .target = target == 30 || target == 60 ? target : 0,
                                    .step = 16, .cooldown = 8 };
}

/* The replay camera can drop the world marker for two flips. Keep the
 * last scale in reserve without scaling those frames. Discard delayed
 * timestamps after a cut and forget the scale on longer interruptions. */
static inline void amped_resolution_gap(struct amped_resolution *r)
{
    r->high = r->low = 0;
    if (r->inactive < 3) ++r->inactive;
    if (r->inactive == 3) {
        r->step = 16;
        r->cooldown = 8;
    } else if (r->cooldown < 3) r->cooldown = 3;
}

/* GPU queue time only. CPU stalls, paused intervals, and missing samples
 * should never cause the world to lose detail. Allow the last three
 * delayed queries to drain after each transition. */
static inline int amped_resolution_sample(struct amped_resolution *r, double gpu_ms)
{
    r->inactive = 0;
    if (!r->target || !(gpu_ms > 0 && gpu_ms < 100)) {
        r->high = r->low = 0;
        return 0;
    }
    if (r->cooldown) {
        --r->cooldown;
        return 0;
    }
    const double budget = 1000.0 / r->target;
    if (gpu_ms > budget * 0.90 && r->step > 8) {
        r->low = 0;
        if (++r->high < 6) return 0;
        --r->step;
    } else if (gpu_ms < budget * 0.65 && r->step < 16) {
        r->high = 0;
        if (++r->low < 45) return 0;
        ++r->step;
    } else {
        r->high = r->low = 0;
        return 0;
    }
    r->high = r->low = 0;
    r->cooldown = 12;
    return 1;
}
