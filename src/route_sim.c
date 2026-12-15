// Route simulation: drive the Darwin -> Adelaide route day by day with the car's
// heading taken from the road, sun position from the car's actual location and
// clock time, control stops, and optional static charging (flat or tilted)
// before 08:00 and after 17:00. Clear-sky irradiance (sim_settings.irradiance knob).

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "raymath.h"

typedef struct {
    float lat, lon, km;
} RoutePoint;

// Built-in route: town-to-town waypoints along the Stuart Highway and Highway 1
// (approximate coordinates). Real road bends between towns are ignored, so this
// gives the right overall heading mix but not every curve; load a GPS track CSV
// for more detail. Distances are scaled so the total matches the 3,022 km route.
static const struct {
    const char *name;
    float lat, lon;
    bool control_stop; // assumed BWSC control stop (check the 2027 route notes)
} BUILTIN_ROUTE[] = {
    {"Darwin", -12.4634f, 130.8456f, false},      {"Adelaide River", -13.2370f, 131.1050f, false},
    {"Pine Creek", -13.8230f, 131.8340f, false},  {"Katherine", -14.4650f, 132.2635f, true},
    {"Mataranka", -14.9230f, 133.0670f, false},   {"Larrimah", -15.5750f, 133.2150f, false},
    {"Daly Waters", -16.2540f, 133.3690f, true},  {"Dunmarra", -16.6800f, 133.4130f, false},
    {"Elliott", -17.5510f, 133.5400f, false},     {"Renner Springs", -18.3110f, 133.7970f, false},
    {"Three Ways", -19.4370f, 134.2070f, false},  {"Tennant Creek", -19.6480f, 134.1910f, true},
    {"Wauchope", -20.6410f, 134.2240f, false},    {"Barrow Creek", -21.5300f, 133.8900f, true},
    {"Ti Tree", -22.1310f, 133.4180f, false},     {"Aileron", -22.6420f, 133.3480f, false},
    {"Alice Springs", -23.6980f, 133.8800f, true}, {"Erldunda", -25.2000f, 133.2000f, false},
    {"Kulgera", -25.8420f, 133.3000f, true},      {"Marla", -27.3040f, 133.6220f, false},
    {"Cadney Park", -27.9050f, 134.0720f, false}, {"Coober Pedy", -29.0130f, 134.7540f, true},
    {"Glendambo", -30.9700f, 135.7490f, true},    {"Pimba", -31.2560f, 136.8040f, false},
    {"Port Augusta", -32.4920f, 137.7650f, true}, {"Crystal Brook", -33.3500f, 138.2100f, false},
    {"Port Wakefield", -34.1910f, 138.1460f, false}, {"Adelaide", -34.9285f, 138.6007f, false},
};
#define BUILTIN_N ((int)(sizeof(BUILTIN_ROUTE) / sizeof(BUILTIN_ROUTE[0])))
#define ROUTE_TOTAL_KM 3022.0f
#define CONTROL_STOP_MIN 30.0f

static RoutePoint g_builtin[BUILTIN_N];
static bool g_builtin_ready = false;

static float HaversineKm(float lat1, float lon1, float lat2, float lon2) {
    float p1 = lat1 * DEG2RAD, p2 = lat2 * DEG2RAD, dp = (lat2 - lat1) * DEG2RAD, dl = (lon2 - lon1) * DEG2RAD;
    float a = sinf(dp / 2) * sinf(dp / 2) + cosf(p1) * cosf(p2) * sinf(dl / 2) * sinf(dl / 2);
    return 6371.0f * 2.0f * atan2f(sqrtf(a), sqrtf(1 - a));
}

static float BearingDeg(float lat1, float lon1, float lat2, float lon2) {
    float p1 = lat1 * DEG2RAD, p2 = lat2 * DEG2RAD, dl = (lon2 - lon1) * DEG2RAD;
    float y = sinf(dl) * cosf(p2);
    float x = cosf(p1) * sinf(p2) - sinf(p1) * cosf(p2) * cosf(dl);
    float b = atan2f(y, x) * RAD2DEG;
    return b < 0 ? b + 360.0f : b;
}

static void FillKm(RoutePoint *pts, int n, float scale_to_km) {
    pts[0].km = 0;
    for (int i = 1; i < n; i++)
        pts[i].km = pts[i - 1].km + HaversineKm(pts[i - 1].lat, pts[i - 1].lon, pts[i].lat, pts[i].lon);
    if (scale_to_km > 0 && pts[n - 1].km > 0) {
        float k = scale_to_km / pts[n - 1].km;
        for (int i = 0; i < n; i++)
            pts[i].km *= k;
    }
}

static const RoutePoint *GetRoute(AppState *app, int *n) {
    if (app->route_points && app->route_point_count >= 2) {
        *n = app->route_point_count;
        return (const RoutePoint *)app->route_points;
    }
    if (!g_builtin_ready) {
        for (int i = 0; i < BUILTIN_N; i++)
            g_builtin[i] = (RoutePoint){BUILTIN_ROUTE[i].lat, BUILTIN_ROUTE[i].lon, 0};
        FillKm(g_builtin, BUILTIN_N, ROUTE_TOTAL_KM);
        g_builtin_ready = true;
    }
    *n = BUILTIN_N;
    return g_builtin;
}

// Position and road bearing at a distance along the route
static void RouteAt(const RoutePoint *pts, int n, float km, float *lat, float *lon, float *bearing) {
    int i = 0;
    while (i < n - 2 && pts[i + 1].km < km)
        i++;
    float seg = pts[i + 1].km - pts[i].km;
    float t = seg > 0 ? (km - pts[i].km) / seg : 0;
    t = t < 0 ? 0 : (t > 1 ? 1 : t);
    *lat = pts[i].lat + t * (pts[i + 1].lat - pts[i].lat);
    *lon = pts[i].lon + t * (pts[i + 1].lon - pts[i].lon);
    *bearing = BearingDeg(pts[i].lat, pts[i].lon, pts[i + 1].lat, pts[i + 1].lon);
}

// Control stop distances: built-in flags, matched to the nearest route point (within 15 km)
static int ControlStopKms(const RoutePoint *pts, int n, float *out, int max_out) {
    int k = 0;
    for (int b = 0; b < BUILTIN_N && k < max_out; b++) {
        if (!BUILTIN_ROUTE[b].control_stop) continue;
        float best = 1e9f, best_km = 0;
        for (int i = 0; i < n; i++) {
            float d = HaversineKm(pts[i].lat, pts[i].lon, BUILTIN_ROUTE[b].lat, BUILTIN_ROUTE[b].lon);
            if (d < best) {
                best = d;
                best_km = pts[i].km;
            }
        }
        if (best < 15.0f) out[k++] = best_km;
    }
    return k;
}

void RouteSimDefaults(RouteSimSettings *rs) {
    memset(rs, 0, sizeof(*rs));
    rs->speed_kmh = 80.0f;
    for (int h = 0; h < ROUTE_PROFILE_HOURS; h++)
        rs->profile_kmh[h] = 80.0f;
    rs->static_charging = true;
    rs->tilt_max_deg = 75.0f;
    rs->skip_day1_morning = true;
    rs->tz_hours = 9.5f; // ACST: NT, and SA before daylight saving starts in October
    rs->step_min = 10.0f;
}

bool LoadRouteCSV(AppState *app, const char *path) {
    if (!path || !path[0]) {
        free(app->route_points);
        app->route_points = NULL;
        app->route_point_count = 0;
        app->route_path[0] = 0;
        return true;
    }
    FILE *f = fopen(path, "r");
    if (!f) return false;
    int cap = 1024, n = 0;
    RoutePoint *pts = (RoutePoint *)malloc(cap * sizeof(RoutePoint));
    char line[256];
    while (pts && fgets(line, sizeof(line), f)) {
        float lat, lon;
        if (sscanf(line, " %f , %f", &lat, &lon) != 2 && sscanf(line, " %f %f", &lat, &lon) != 2) continue;
        if (n == cap) {
            cap *= 2;
            RoutePoint *np = (RoutePoint *)realloc(pts, cap * sizeof(RoutePoint));
            if (!np) break;
            pts = np;
        }
        pts[n++] = (RoutePoint){lat, lon, 0};
    }
    fclose(f);
    if (!pts || n < 2) {
        free(pts);
        return false;
    }
    FillKm(pts, n, 0); // a GPS track already follows the road: keep its own length
    free(app->route_points);
    app->route_points = pts;
    app->route_point_count = n;
    strncpy(app->route_path, path, MAX_PATH_LENGTH - 1);
    app->route_path[MAX_PATH_LENGTH - 1] = 0;
    return true;
}

bool LoadSpeedProfileCSV(AppState *app, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    RouteSimSettings *rs = &app->route_settings;
    char line[256];
    int got = 0;
    while (fgets(line, sizeof(line), f)) {
        float hour, v;
        if (sscanf(line, " %f , %f", &hour, &v) == 2 || sscanf(line, " %f %f", &hour, &v) == 2) {
            int h = (int)floorf(hour) - 8;
            if (h >= 0 && h < ROUTE_PROFILE_HOURS && v >= 0) {
                rs->profile_kmh[h] = v;
                got++;
            }
        }
    }
    fclose(f);
    if (got > 0) rs->use_profile = true;
    return got > 0;
}

// Race log: one row per clock hour with the car's position (the team's strategy
// output). Columns found by header name: race_day, local_hour ("YYYY-MM-DD HH:MM"),
// status, start_km, end_km, and optionally solar_in_wh (the team's own estimate).
typedef struct {
    int day;
    int y, m, d;
    float hour, start_km, end_km, ref_solar_wh;
    bool charging; // a "charging" hour in which the car barely moves: static charging
} RouteLogRow;

static int ColumnIndex(char **cols, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (strcmp(cols[i], name) == 0) return i;
    return -1;
}

static int SplitCSV(char *line, char **cols, int max_cols) {
    int n = 0;
    char *p = line;
    while (n < max_cols) {
        cols[n++] = p;
        char *c = strchr(p, ',');
        if (!c) break;
        *c = 0;
        p = c + 1;
    }
    for (int i = 0; i < n; i++) {
        char *e = cols[i] + strlen(cols[i]);
        while (e > cols[i] && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
        while (*cols[i] == ' ') cols[i]++;
    }
    return n;
}

bool LoadRouteLogCSV(AppState *app, const char *path) {
    if (!path || !path[0]) {
        free(app->route_log);
        app->route_log = NULL;
        app->route_log_count = 0;
        app->route_log_path[0] = 0;
        app->route_settings.use_log = false;
        return true;
    }
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[1024];
    char *cols[32];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return false;
    }
    int nh = SplitCSV(line, cols, 32);
    int c_day = ColumnIndex(cols, nh, "race_day"), c_hour = ColumnIndex(cols, nh, "local_hour"),
        c_status = ColumnIndex(cols, nh, "status"), c_s = ColumnIndex(cols, nh, "start_km"),
        c_e = ColumnIndex(cols, nh, "end_km"), c_sol = ColumnIndex(cols, nh, "solar_in_wh");
    if (c_day < 0 || c_hour < 0 || c_s < 0 || c_e < 0) {
        fclose(f);
        return false;
    }
    int cap = 128, n = 0;
    RouteLogRow *rows = (RouteLogRow *)malloc(cap * sizeof(RouteLogRow));
    while (rows && fgets(line, sizeof(line), f)) {
        int nc = SplitCSV(line, cols, 32);
        if (nc <= c_e || nc <= c_hour) continue;
        RouteLogRow r = {0};
        int hh = 0, mm = 0;
        if (sscanf(cols[c_hour], "%d-%d-%d %d:%d", &r.y, &r.m, &r.d, &hh, &mm) < 4) continue;
        r.day = atoi(cols[c_day]);
        r.hour = hh + mm / 60.0f;
        r.start_km = (float)atof(cols[c_s]);
        r.end_km = (float)atof(cols[c_e]);
        r.ref_solar_wh = (c_sol >= 0 && c_sol < nc) ? (float)atof(cols[c_sol]) : 0;
        bool has_charging = c_status >= 0 && c_status < nc && strstr(cols[c_status], "charging") != NULL;
        r.charging = has_charging && fabsf(r.end_km - r.start_km) < 1.0f;
        if (r.day < 1) continue;
        if (n == cap) {
            cap *= 2;
            RouteLogRow *nr = (RouteLogRow *)realloc(rows, cap * sizeof(RouteLogRow));
            if (!nr) break;
            rows = nr;
        }
        rows[n++] = r;
    }
    fclose(f);
    if (!rows || n == 0) {
        free(rows);
        return false;
    }
    free(app->route_log);
    app->route_log = rows;
    app->route_log_count = n;
    strncpy(app->route_log_path, path, MAX_PATH_LENGTH - 1);
    app->route_log_path[MAX_PATH_LENGTH - 1] = 0;
    app->route_settings.use_log = true;
    return true;
}

//------------------------------------------------------------------------------
// One instant: net power with the car at (lat, lon) facing `heading`
//------------------------------------------------------------------------------
typedef struct {
    float *poa;    // per-cell irradiance scratch (W/m2)
    float *wire_r; // per-string wiring resistance (ohm)
    float diode_cond_wh, diode_leak_wh, hotspot_w; // diode energy weighted by step length
    RouteStepSink sink; // optional: receives each step's irradiance instead of the power model
    void *sink_user;
} StepCtx;

static void AddDays(int *y, int *m, int *d, int add) {
    static const int dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (int i = 0; i < add; i++) {
        int days = dim[*m - 1] + ((*m == 2 && (*y % 4 == 0 && (*y % 100 != 0 || *y % 400 == 0))) ? 1 : 0);
        if (++(*d) > days) {
            *d = 1;
            if (++(*m) > 12) {
                *m = 1;
                (*y)++;
            }
        }
    }
}

// Sun altitude (deg) at a place and clock time
static float SunAltitude(AppState *app, float lat, float lon, int y, int m, int d, float hour) {
    SimSettings s = app->sim_settings;
    s.latitude = lat;
    s.longitude = lon;
    s.year = y;
    s.month = m;
    s.day = d;
    s.hour = hour;
    s.heading = 0;
    s.tz_hours = app->route_settings.tz_hours;
    float alt, az;
    CalculateSunDirection(&s, &alt, &az);
    return alt;
}

// Fill ctx->poa for the car at (lat, lon) facing `heading` (rolled toward the sun up
// to tilt_max_deg when static charging). Returns the sun altitude (deg, <= 0 = night).
static float StepIrradiance(AppState *app, StepCtx *ctx, float lat, float lon, int y, int m, int d, float hour,
                            float heading, float tilt_max_deg) {
    SimSettings s = app->sim_settings;
    s.latitude = lat;
    s.longitude = lon;
    s.year = y;
    s.month = m;
    s.day = d;
    s.hour = hour;
    s.heading = heading;
    s.tz_hours = app->route_settings.tz_hours;
    float alt, az;
    Vector3 sun = CalculateSunDirection(&s, &alt, &az); // already in the car frame
    if (alt <= 0) return alt;

    // Static charging: roll the car about its long axis toward the sun (car-frame Z)
    float roll = 0;
    if (tilt_max_deg > 0) {
        roll = atan2f(sun.x, sun.y);
        float lim = tilt_max_deg * DEG2RAD;
        roll = roll > lim ? lim : (roll < -lim ? -lim : roll);
        Vector3 r = {sun.x * cosf(roll) - sun.y * sinf(roll), sun.x * sinf(roll) + sun.y * cosf(roll), sun.z};
        sun = r;
    }

    for (int c = 0; c < app->cell_count; c++) {
        SolarCell *cell = &app->cells[c];
        Vector3 pos = CellGetWorldPosition(app, cell);
        Vector3 n = CellGetWorldNormal(app, cell);
        float facing = Vector3DotProduct(n, sun);
        bool shaded = true;
        if (facing > 0) {
            Ray ray = {Vector3Add(pos, Vector3Scale(n, 0.01f)), sun};
            RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
            shaded = (hit.hit && hit.distance > 0.02f);
        }
        float up = -n.x * sinf(roll) + n.y * cosf(roll); // sky view of the tilted cell
        ctx->poa[c] = ComputeCellIrradiance(app->sim_settings.irradiance, alt, facing, shaded, up);
    }
    return alt;
}

// Net power (W) at one instant; diode losses are added to ctx weighted by step_h.
// With a sink (optimiser), the sink sees the irradiance and returns the power instead.
static float StepNetPower(AppState *app, StepCtx *ctx, float lat, float lon, int y, int m, int d, float hour,
                          float heading, float tilt_max_deg, float step_h) {
    if (StepIrradiance(app, ctx, lat, lon, y, m, d, hour, heading, tilt_max_deg) <= 0) return 0;
    if (ctx->sink) return ctx->sink(ctx->sink_user, ctx->poa, step_h);
    float cond = 0, leak = 0;
    float p = SimAllStringsNetPower(app, ctx->poa, ctx->wire_r, &cond, &leak, &ctx->hotspot_w);
    ctx->diode_cond_wh += cond * step_h;
    ctx->diode_leak_wh += leak * step_h;
    return p;
}

//------------------------------------------------------------------------------
// Whole race
//------------------------------------------------------------------------------
static float SpeedAt(const RouteSimSettings *rs, bool use_profile, float const_kmh, float hour) {
    if (!use_profile) return const_kmh;
    int h = (int)floorf(hour) - 8;
    if (h < 0) h = 0;
    if (h >= ROUTE_PROFILE_HOURS) h = ROUTE_PROFILE_HOURS - 1;
    return rs->profile_kmh[h];
}

static void DrawProgress(AppState *app, const char *label, int day, float hour, float km, float total_km) {
    BeginDrawing();
    ClearBackground(BLACK);
    AppDraw(app);
    int cx = app->screen_width / 2, cy = app->screen_height / 2 - 200;
    DrawRectangle(cx - 190, cy - 50, 380, 100, (Color){30, 30, 30, 245});
    DrawRectangleLines(cx - 190, cy - 50, 380, 100, WHITE);
    DrawText(label, cx - 175, cy - 40, 18, WHITE);
    DrawText(TextFormat("Day %d  %02d:%02d   %.0f / %.0f km", day + 1, (int)hour, (int)((hour - (int)hour) * 60), km,
                        total_km),
             cx - 175, cy - 12, 16, LIGHTGRAY);
    int w = total_km > 0 ? (int)(340 * km / total_km) : 0;
    DrawRectangle(cx - 170, cy + 18, 340, 14, DARKGRAY);
    DrawRectangle(cx - 170, cy + 18, w, 14, GREEN);
    EndDrawing();
}

// Follow the race log row by row (position interpolated within each hour)
static bool RouteSimLog(AppState *app, const RoutePoint *pts, int n, StepCtx *ctx, RouteSimResults *out,
                        const char *label, bool draw) {
    RouteSimSettings *rs = &app->route_settings;
    const RouteLogRow *rows = (const RouteLogRow *)app->route_log;
    float total_km = pts[n - 1].km;
    float dt_h = (rs->step_min > 0.5f ? rs->step_min : 10.0f) / 60.0f;
    int sub = (int)ceilf(1.0f / dt_h);
    float sub_h = 1.0f / sub;
    int last_day = 0;
    for (int r = 0; r < app->route_log_count; r++) {
        const RouteLogRow *row = &rows[r];
        int di = row->day - 1;
        if (di < 0 || di >= ROUTE_MAX_DAYS) continue;
        if (di + 1 > last_day) last_day = di + 1;
        out->ref_day_wh[di] += row->ref_solar_wh;
        out->ref_total_wh += row->ref_solar_wh;
        bool moving = fabsf(row->end_km - row->start_km) >= 1.0f;
        for (int k = 0; k < sub; k++) {
            float frac = (k + 0.5f) / sub;
            float km = row->start_km + frac * (row->end_km - row->start_km);
            if (km > total_km) km = total_km;
            float lat, lon, brg;
            RouteAt(pts, n, km, &lat, &lon, &brg);
            bool is_static = row->charging || (!moving && rs->static_charging &&
                                               (row->hour < 8.0f || row->hour >= 17.0f));
            float tilt = is_static ? rs->tilt_max_deg : 0;
            float e = StepNetPower(app, ctx, lat, lon, row->y, row->m, row->d, row->hour + frac, brg, tilt, sub_h) *
                      sub_h;
            if (is_static) out->static_wh += e;
            else out->drive_wh += e;
            out->day_wh[di] += e;
        }
        if (moving) {
            out->km = row->end_km;
            out->finish_hour = row->hour + 1.0f;
        }
        if (draw) {
            PollInputEvents();
            if (WindowShouldClose() || IsKeyDown(KEY_ESCAPE)) return false;
            DrawProgress(app, label, di, row->hour, row->end_km, total_km);
        }
    }
    out->days = last_day;
    out->finished = true; // the log defines the race
    out->has_ref = out->ref_total_wh > 0;
    return true;
}

// Returns false if cancelled. With a sink, each step's irradiance goes to the sink
// (used by the diode optimiser to cache the race once).
bool RouteSimCore(AppState *app, bool use_profile, float const_kmh, RouteSimResults *out, const char *label,
                  bool draw, RouteStepSink sink, void *sink_user) {
    memset(out, 0, sizeof(*out));
    RouteSimSettings *rs = &app->route_settings;
    int n;
    const RoutePoint *pts = GetRoute(app, &n);
    float total_km = pts[n - 1].km;
    float stops[16];
    int n_stops = ControlStopKms(pts, n, stops, 16);
    int next_stop = 0;

    StepCtx ctx = {0};
    ctx.poa = (float *)calloc(app->cell_count > 0 ? app->cell_count : 1, sizeof(float));
    ctx.wire_r = (float *)calloc(MAX_STRINGS, sizeof(float));
    ctx.sink = sink;
    ctx.sink_user = sink_user;
    for (int s = 0; s < app->string_count; s++)
        ctx.wire_r[s] = StringWiringResistance(app, &app->strings[s], NULL);

    if (rs->use_log && app->route_log && app->route_log_count > 0 && !use_profile && const_kmh <= 0) {
        bool ok = RouteSimLog(app, pts, n, &ctx, out, label, draw);
        out->total_wh = out->drive_wh + out->static_wh + out->stop_wh;
        out->max_hotspot_w = ctx.hotspot_w;
        out->diode_cond_wh = ctx.diode_cond_wh;
        out->diode_leak_wh = ctx.diode_leak_wh;
        out->valid = ok;
        free(ctx.poa);
        free(ctx.wire_r);
        return ok;
    }

    float dt_h = (rs->step_min > 0.5f ? rs->step_min : 10.0f) / 60.0f;
    float km = 0, stop_left_h = 0;
    int y = app->sim_settings.year, mo = app->sim_settings.month, d = app->sim_settings.day;
    bool cancelled = false;
    int day;

    for (day = 0; day < ROUTE_MAX_DAYS && km < total_km && !cancelled; day++) {
        float lat, lon, brg;

        // Morning static charging at the overnight position (sunrise -> 08:00)
        if (rs->static_charging && !(day == 0 && rs->skip_day1_morning)) {
            RouteAt(pts, n, km, &lat, &lon, &brg);
            for (float h = 6.25f; h < 8.0f - 1e-4f; h += dt_h) {
                float tm = h + dt_h * 0.5f;
                if (SunAltitude(app, lat, lon, y, mo, d, tm) <= 0) continue;
                float sh = fminf(dt_h, 8.0f - h);
                float e = StepNetPower(app, &ctx, lat, lon, y, mo, d, tm, brg, rs->tilt_max_deg, sh) * sh;
                out->static_wh += e;
                out->day_wh[day] += e;
            }
        }

        // Driving 08:00 -> 17:00, with 30-minute control stops (timing carries overnight)
        float h = 8.0f;
        while (h < 17.0f - 1e-4f && km < total_km) {
            float step = fminf(dt_h, 17.0f - h);
            float tm = h + step * 0.5f;
            RouteAt(pts, n, km, &lat, &lon, &brg);
            if (stop_left_h > 0) {
                step = fminf(step, stop_left_h);
                float e = StepNetPower(app, &ctx, lat, lon, y, mo, d, h + step * 0.5f, brg, 0, step) * step;
                out->stop_wh += e;
                out->day_wh[day] += e;
                stop_left_h -= step;
            } else {
                // Drive until the step ends or the next control stop / the finish is reached
                float v = SpeedAt(rs, use_profile, const_kmh, tm);
                float target = (next_stop < n_stops && stops[next_stop] < total_km) ? stops[next_stop] : total_km;
                if (v > 0 && (target - km) / v < step) step = (target - km) / v;
                if (step < 1e-4f) step = 1e-4f;
                float e = StepNetPower(app, &ctx, lat, lon, y, mo, d, h + step * 0.5f, brg, 0, step) * step;
                out->drive_wh += e;
                out->day_wh[day] += e;
                km += v * step;
                if (km >= target - 1e-3f) {
                    km = target;
                    if (target >= total_km) {
                        out->finish_hour = h + step;
                    } else {
                        next_stop++;
                        stop_left_h = CONTROL_STOP_MIN / 60.0f;
                    }
                }
            }
            h += step;

            if (draw) {
                PollInputEvents();
                if (WindowShouldClose() || IsKeyDown(KEY_ESCAPE)) {
                    cancelled = true;
                    break;
                }
                static int frame = 0;
                if (++frame % 4 == 0) DrawProgress(app, label, day, h, km, total_km);
            }
        }

        // Evening static charging at the overnight position (17:00 -> sunset)
        if (!cancelled && km < total_km && rs->static_charging) {
            RouteAt(pts, n, km, &lat, &lon, &brg);
            for (float hh = 17.0f; hh < 19.0f - 1e-4f; hh += dt_h) {
                float tm = hh + dt_h * 0.5f;
                if (SunAltitude(app, lat, lon, y, mo, d, tm) <= 0) break;
                float e = StepNetPower(app, &ctx, lat, lon, y, mo, d, tm, brg, rs->tilt_max_deg, dt_h) * dt_h;
                out->static_wh += e;
                out->day_wh[day] += e;
            }
        }
        AddDays(&y, &mo, &d, 1);
    }

    out->days = day;
    out->km = km;
    out->finished = km >= total_km - 1e-3f;
    out->total_wh = out->drive_wh + out->static_wh + out->stop_wh;
    out->max_hotspot_w = ctx.hotspot_w;
    out->diode_cond_wh = ctx.diode_cond_wh;
    out->diode_leak_wh = ctx.diode_leak_wh;
    out->valid = !cancelled;

    free(ctx.poa);
    free(ctx.wire_r);
    return !cancelled;
}

void RunRouteSimulation(AppState *app) {
    if (app->cell_count == 0 || !app->mesh_loaded) {
        SetStatus(app, "No cells or mesh to simulate");
        return;
    }
    RouteSimSettings *rs = &app->route_settings;
    RouteSimResults r;
    bool log = rs->use_log && app->route_log_count > 0;
    if (!RouteSimCore(app, log ? false : rs->use_profile, log ? 0 : rs->speed_kmh, &r, "Route sim (esc to cancel)",
                      true, NULL, NULL)) {
        SetStatus(app, "Route simulation cancelled");
        return;
    }
    app->route_results = r;
    if (log)
        SetStatus(app, "Route (race log): %.0f Wh into battery over %d days (log's own estimate %.0f Wh)", r.total_wh,
                  r.days, r.ref_total_wh);
    else if (r.finished)
        SetStatus(app, "Route: %.0f Wh into battery, Adelaide on day %d at %02d:%02d", r.total_wh, r.days,
                  (int)r.finish_hour, (int)((r.finish_hour - (int)r.finish_hour) * 60));
    else
        SetStatus(app, "Route: %.0f Wh into battery, %.0f km in %d days (did not finish)", r.total_wh, r.km, r.days);
}

void RunRouteSpeedSweep(AppState *app) {
    if (app->cell_count == 0 || !app->mesh_loaded) {
        SetStatus(app, "No cells or mesh to simulate");
        return;
    }
    const float speeds[] = {70.0f, 80.0f, 90.0f};
    char *rep = app->route_report;
    size_t cap = sizeof(app->route_report);
    int len = snprintf(rep, cap, "Speed     Wh/day  Total Wh  Finish   Diode Wh\n");
    bool has_log = app->route_settings.use_log && app->route_log_count > 0;
    int n_runs = 3 + (app->route_settings.use_profile ? 1 : 0) + (has_log ? 1 : 0);
    for (int i = 0; i < n_runs; i++) {
        bool prof = (i == 3 && app->route_settings.use_profile);
        bool logrun = (i == n_runs - 1 && has_log);
        float v = (prof || logrun) ? 0 : speeds[i];
        RouteSimResults r;
        char label[64];
        snprintf(label, sizeof(label), "Speed sweep %d/%d (esc to cancel)", i + 1, n_runs);
        if (!RouteSimCore(app, prof, v, &r, label, true, NULL, NULL)) {
            SetStatus(app, "Speed sweep cancelled");
            return;
        }
        char name[16];
        if (logrun) snprintf(name, sizeof(name), "race log");
        else if (prof) snprintf(name, sizeof(name), "profile");
        else snprintf(name, sizeof(name), "%.0f km/h", v);
        char fin[16];
        if (r.finished)
            snprintf(fin, sizeof(fin), "D%d %02d:%02d", r.days, (int)r.finish_hour,
                     (int)((r.finish_hour - (int)r.finish_hour) * 60));
        else
            snprintf(fin, sizeof(fin), "%.0fkm", r.km);
        if (len < (int)cap)
            len += snprintf(rep + len, cap - len, "%-9s %6.0f  %8.0f  %-8s %6.1f\n", name,
                            r.days > 0 ? r.total_wh / r.days : 0, r.total_wh, fin, r.diode_cond_wh + r.diode_leak_wh);
    }
    SetStatus(app, "Speed sweep done (see Sim panel)");
}
