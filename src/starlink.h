#pragma once

#define MAX_STARLINK 7500

typedef struct {
    char name[24];
    char shell[8];
    double alt_km;
    double incl_deg;
    double vel_kms;
    double r;
    double ci, si;
    double co, so;
    double phase;
    double omega;
    float size;
    int plane;
    int is_train;
    double born;
    double last_listed;
} StarlinkSat;

int starlink_init(StarlinkSat *out, int max_count);
void starlink_state(const StarlinkSat *s, double now, double *px, double *py, double *pz,
                    double *tx, double *ty, double *tz);
