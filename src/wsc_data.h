// Built-in WSC race scenario (generated into wsc_data.c by tools/gen_wsc_data.py):
// the Darwin -> Adelaide GPX track, the team's clear-sky speed plan and NASA POWER
// clear-sky weather along the route.
#ifndef WSC_DATA_H
#define WSC_DATA_H

typedef struct {
    unsigned char day;     // race day (1 = start day)
    unsigned short minute; // local clock minute of the day (ACST)
    unsigned char status;  // 0 driving, 1 control stop, 2 charging
    unsigned char pointed; // array tilted toward the sun
    float km0, km1;        // route km at the start and end of the minute
} WscPlanRow;

extern const int WSC_ROUTE_N;
extern const float WSC_ROUTE[][2]; // lat, lon

extern const int WSC_PLAN_START[3]; // y, m, d of race day 1
extern const int WSC_PLAN_N;
extern const WscPlanRow WSC_PLAN[];

extern const int WSC_WX_NPTS;
extern const int WSC_WX_NH;
extern const long long WSC_WX_T0;
extern const float WSC_WX_LATLON[][2];
extern const float WSC_WX_DNI[][288];
extern const float WSC_WX_DHI[][288];
extern const float WSC_WX_GHI[][288];
extern const float WSC_WX_TEMP[][288];

#endif
