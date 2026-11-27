#include "starlink.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define PI 3.14159265358979323846
#define EARTH_RADIUS_KM 6371.0
#define EARTH_MU_KM3S2 398600.4418

typedef struct {
    const char *shell;
    double alt_km;
    double incl_deg;
    double visual_r;
    double raan_offset_deg;
    int planes;
    int per_plane;
    int phasing_f;
    int id_base;
    int id_step;
    int is_train;
} ShellSpec;

/* Full-scale offline Walker-Delta constellation matching SpaceX Starlink Gen1,
   Gen2 v2 Mini, polar/sun-synchronous, Direct-to-Cell, and a launch train (~7,082 sats). */
static const ShellSpec shells[] = {
    /* Shell 1: Gen1 53.0 deg @ 550 km (72 x 22 = 1,584) */
    {"S1", 550.0, 53.0, 1.130, 4.0, 72, 22, 17, 1007, 1, 0},
    /* Shell 4: Gen1 53.2 deg @ 540 km (72 x 22 = 1,584) */
    {"S4", 540.0, 53.2, 1.122, 11.0, 72, 22, 23, 3001, 1, 0},
    /* Gen2-A: v2 Mini 43.0 deg @ 530 km (28 x 56 = 1,568) */
    {"G2A", 530.0, 43.0, 1.114, 7.0, 28, 56, 11, 30001, 1, 0},
    /* Gen2-B: v2 Mini 53.0 deg @ 525 km (28 x 40 = 1,120) */
    {"G2B", 525.0, 53.0, 1.110, 19.0, 28, 40, 13, 31601, 1, 0},
    /* Shell 2: High-latitude 70.0 deg @ 570 km (36 x 20 = 720) */
    {"S2", 570.0, 70.0, 1.146, 26.0, 36, 20, 7, 5001, 1, 0},
    /* Shell 3: Sun-synchronous polar 97.6 deg @ 560 km (10 x 34 = 340) */
    {"S3", 560.0, 97.6, 1.138, 42.0, 10, 34, 3, 3501, 1, 0},
    /* Direct-to-Cell operational shell: 53.2 deg @ 360 km (12 x 12 = 144) */
    {"DTC", 360.0, 53.2, 1.088, 33.0, 12, 12, 5, 33501, 1, 0},
    /* Freshly deployed Starlink launch train: 53.2 deg @ 350 km (22 tight sats) */
    {"DTC", 350.0, 53.2, 1.084, 118.0, 1, 22, 0, 34201, 1, 1},
};

int starlink_init(StarlinkSat *out, int max_count) {
    int count = 0;
    int n_shells = (int)(sizeof shells / sizeof shells[0]);
    for (int si = 0; si < n_shells; si++) {
        const ShellSpec *sh = &shells[si];
        double incl = sh->incl_deg * PI / 180.0;
        double ci = cos(incl), sin_i = sin(incl);
        /* Real-time Keplerian orbital period T = 2*pi*sqrt(a^3 / mu) (~91.5 to 96 min). */
        double a_km = EARTH_RADIUS_KM + sh->alt_km;
        double sat_period = 2.0 * PI * sqrt((a_km * a_km * a_km) / EARTH_MU_KM3S2);
        double omega = 2.0 * PI / sat_period;
        double vel_kms = sqrt(EARTH_MU_KM3S2 / a_km);
        for (int p = 0; p < sh->planes; p++) {
            double raan = (sh->raan_offset_deg + 360.0 * p / sh->planes) * PI / 180.0;
            double co = cos(raan), so = sin(raan);
            for (int j = 0; j < sh->per_plane; j++) {
                if (count >= max_count)
                    return count;
                StarlinkSat *s = &out[count++];
                int sat_num = sh->id_base + (p * sh->per_plane + j) * sh->id_step;
                snprintf(s->name, sizeof s->name, "STARLINK-%d", sat_num);
                snprintf(s->shell, sizeof s->shell, "%s", sh->shell);
                s->alt_km = sh->alt_km;
                s->incl_deg = sh->incl_deg;
                s->vel_kms = vel_kms;
                s->r = sh->visual_r;
                s->ci = ci;
                s->si = sin_i;
                s->co = co;
                s->so = so;
                if (sh->is_train) {
                    /* Tightly spaced launch train (1.3 deg separation along one plane). */
                    s->phase = (36.0 + j * 1.3) * PI / 180.0;
                    s->size = 4.2f;
                } else {
                    double frac =
                        ((double)j + (double)(p * sh->phasing_f) / sh->planes) / sh->per_plane;
                    s->phase = fmod(frac * 2.0 * PI + si * 0.73, 2.0 * PI);
                    s->size = (sh->alt_km <= 535.0) ? 3.1f : 2.85f;
                }
                s->omega = omega;
                s->plane = p + 1;
                s->is_train = sh->is_train;
                s->born = -1.0;
                s->last_listed = -1000.0;
            }
        }
    }
    return count;
}

void starlink_state(const StarlinkSat *s, double now, double *px, double *py, double *pz,
                    double *tx, double *ty, double *tz) {
    double u = s->phase + now * s->omega;
    double cu = cos(u), su = sin(u);
    /* Unit basis vectors for the orbital plane in Earth-centered frame */
    double ax = s->so, ay = 0.0, az = s->co;
    double bx = s->ci * s->co, by = s->si, bz = -s->ci * s->so;
    *px = s->r * (cu * ax + su * bx);
    *py = s->r * (cu * ay + su * by);
    *pz = s->r * (cu * az + su * bz);
    /* Unit tangent along orbital motion (d/du of unit position) */
    *tx = -su * ax + cu * bx;
    *ty = -su * ay + cu * by;
    *tz = -su * az + cu * bz;
}
