/*
 * Solar Array Designer
 * Core application implementation
 */

#include "app.h"
#include "auto_layout.h"
#include "stl_loader.h"
#include "updater.h"
#include "simulation/iv_trace.h"
#include "simulation/string_sim.h"
#include "simulation/bypass_model.h"
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include "raygui.h"
#include "rlgl.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define NOGDI
#define NOUSER
#include <direct.h>
#include <windows.h>
#else
#include <dirent.h>
#include <strings.h>
#include <unistd.h>
#endif

//------------------------------------------------------------------------------
// Cell Presets
//------------------------------------------------------------------------------
const CellPreset CELL_PRESETS[] = {
    {
        .name = "Maxeon Gen 3 (ME3)",
        .width = 0.125f,
        .height = 0.125f,
        .efficiency = 0.227f,
        .voc = 0.686f,        // Open circuit voltage at STC
        .isc = 6.27f,         // Short circuit current at STC
        .vmp = 0.58f,         // Voltage at max power
        .imp = 6.01f,         // Current at max power
        .n_ideal = 1.26f,     // Diode ideality factor
        .series_r = 0.003f,   // Series resistance (ohms)
        .bypass_v_drop = 0.35f // Bypass diode voltage drop
    },
    {
        .name = "Maxeon Gen 5",
        .width = 0.125f,
        .height = 0.125f,
        .efficiency = 0.24f,
        .voc = 0.70f,
        .isc = 6.50f,
        .vmp = 0.60f,
        .imp = 6.20f,
        .n_ideal = 1.2f,
        .series_r = 0.003f,
        .bypass_v_drop = 0.35f
    },
    {
        .name = "Generic Silicon",
        .width = 0.156f,
        .height = 0.156f,
        .efficiency = 0.20f,
        .voc = 0.64f,
        .isc = 9.5f,
        .vmp = 0.54f,
        .imp = 9.0f,
        .n_ideal = 1.3f,
        .series_r = 0.005f,
        .bypass_v_drop = 0.7f
    },
    {
        // Team cell sheet (top 28.5% bin), half-cut 96.3 x 182.3 mm. The sheet's
        // table is per full 182.3 x 192.6 mm wafer (10.01 W, Impp 14.889 A,
        // Isc 15.421 A), so current/power are halved here; voltages are unchanged.
        // n_ideal/series_r are fitted so this sim's simplified diode curve hits the
        // sheet's MPP (0.672 V, 7.44 A, 5.00 W, FF 86.3%); n < 1 is an effective
        // value for that simplified model, not a physical ideality factor.
        // Note: the sim's temperature coefficients are still the generic
        // -0.27 %/K Voc, +0.05 %/K Isc (sheet: -0.245 %/K, +0.06 %/K).
        .name = "LONGi 182x96 Half-Cut 28.5%",
        .width = 0.1823f,
        .height = 0.0963f,
        .efficiency = 0.285f,
        .voc = 0.752f,
        .isc = 7.71f,
        .vmp = 0.672f,
        .imp = 7.44f,
        .n_ideal = 0.91f,
        .series_r = 0.0001f,
        .bypass_v_drop = 0.35f
    }
};
const int CELL_PRESET_COUNT = sizeof(CELL_PRESETS) / sizeof(CELL_PRESETS[0]);

//------------------------------------------------------------------------------
// MPPT converter models (formulas + provenance in MPPT_NOTES.md)
//------------------------------------------------------------------------------

// TPEE SEC-B175-10A (datasheet rev4). Limits: Vout 30-175 V, Vin 6 V .. 0.97*Vout,
// Iin 0-10 A. Losses are read off the datasheet's "Power Loss" charts (p.3) at
// screen resolution, so treat them as +/-0.3 W: rows = Vout 120/160 V x Vin
// 30 V / 50-90 V (the 50, 70, 90 V curves nearly coincide, so they are averaged),
// columns = input current. Check: 120 V out, 90 V in, 6 A -> 99.2 % (matches the
// efficiency chart); extrapolated to 175 V out, 10 A -> ~11.5 W vs the 11 W the
// datasheet quotes. Refine these numbers if you digitize the charts properly.
#define TPEE_VOUT_MIN 30.0f
#define TPEE_VOUT_MAX 175.0f
#define TPEE_VIN_MIN 6.0f
#define TPEE_VIN_MAX_FRAC 0.97f
#define TPEE_IIN_MAX 10.0f
static const float TPEE_LOSS_I[] = {0.5f, 2.0f, 4.0f, 6.0f, 8.0f, 10.0f};
static const float TPEE_LOSS_W[2][2][6] = {
    // Vout = 120 V: Vin 30 V, Vin 50-90 V
    {{1.30f, 1.90f, 2.70f, 3.70f, 5.10f, 7.00f}, {1.55f, 2.00f, 3.00f, 4.10f, 5.90f, 8.10f}},
    // Vout = 160 V
    {{2.00f, 2.60f, 3.90f, 5.30f, 7.00f, 9.00f}, {3.00f, 3.00f, 4.30f, 6.00f, 8.00f, 10.60f}},
};

static float TpeeLossRow(const float *row, float iin) {
    if (iin <= TPEE_LOSS_I[0])
        return row[0]; // below the lowest chart point: fixed (switching/control) losses dominate
    for (int k = 1; k < 6; k++) {
        if (iin <= TPEE_LOSS_I[k]) {
            float t = (iin - TPEE_LOSS_I[k - 1]) / (TPEE_LOSS_I[k] - TPEE_LOSS_I[k - 1]);
            return row[k - 1] + t * (row[k] - row[k - 1]);
        }
    }
    return row[5];
}

// Converter power loss (W) at an operating point: linear in Iin, linear in Vin
// between 30 and 70 V (clamped outside), linear in Vout through 120/160 V
// (extrapolated over 30-175 V, floored at 0).
float TpeeLossW(float vin, float iin, float vout) {
    float tv = (vin - 30.0f) / 40.0f;
    tv = tv < 0 ? 0 : (tv > 1 ? 1 : tv);
    float l120 = TpeeLossRow(TPEE_LOSS_W[0][0], iin) * (1 - tv) + TpeeLossRow(TPEE_LOSS_W[0][1], iin) * tv;
    float l160 = TpeeLossRow(TPEE_LOSS_W[1][0], iin) * (1 - tv) + TpeeLossRow(TPEE_LOSS_W[1][1], iin) * tv;
    float loss = l120 + (vout - 120.0f) / 40.0f * (l160 - l120);
    return loss > 0 ? loss : 0;
}

// Boost-ratio-only efficiency, kept for callers that have no operating point.
// For TPEE it evaluates the loss model at Vout = 120 V and Iin = 6 A, so it is
// only indicative; MpptNetPower uses the full operating-point model instead.
float MpptEfficiency(int mppt_type, float boost_ratio) {
    if (mppt_type == MPPT_NONE)
        return 1.0f;
    if (boost_ratio < 1.0f)
        boost_ratio = 1.0f; // boost-only converters

    if (mppt_type == MPPT_PHOTON) {
        float eff = 0.9948f - 0.0052f * boost_ratio;
        return eff > 0 ? eff : 0; // linear fit extrapolates negative at extreme boost
    }

    float vin = 120.0f / boost_ratio, iin = 6.0f;
    float pin = vin * iin;
    float eff = 1.0f - TpeeLossW(vin, iin, 120.0f) / pin;
    return eff > 0 ? eff : 0;
}

// Net-of-converter operating point: a boost converter's efficiency depends on the
// operating point, so the best point maximizes delivered power, not panel power.
// Vmp above the converter's input ceiling is unreachable for a boost-only converter -
// it sits at the ceiling instead (Vbatt for Photon, 0.97*Vbatt for TPEE).
float MpptNetPower(int mppt_type, float vbatt, float vin_min, const IVTrace *trace, float *out_v, float *out_i,
                   float *out_eff) {
    if (mppt_type == MPPT_NONE || trace->n_samples < 2) {
        if (out_v) *out_v = trace->Vmp;
        if (out_i) *out_i = trace->Imp;
        if (out_eff) *out_eff = 1.0f;
        return trace->Vmp * trace->Imp;
    }

    bool tpee = (mppt_type == MPPT_TPEE);
    if (tpee && (vbatt < TPEE_VOUT_MIN || vbatt > TPEE_VOUT_MAX)) {
        // Outside the SEC-B175-10A output range: the converter can't run
        if (out_v) *out_v = 0;
        if (out_i) *out_i = 0;
        if (out_eff) *out_eff = 0;
        return 0;
    }
    float vin_ceiling = tpee ? TPEE_VIN_MAX_FRAC * vbatt : vbatt;
    float vin_floor = vin_min;
    if (tpee && vin_floor < TPEE_VIN_MIN)
        vin_floor = TPEE_VIN_MIN;

    float bestNet = 0, bestV = 0, bestI = 0, bestEff = 1.0f;
    for (int i = 0; i < trace->n_samples; i++) {
        float v = trace->V[i], cur = trace->I[i];
        if (v <= 0.1f)
            continue;
        if (v > vin_ceiling) {
            // Unreachable by a boost converter: operate at the input ceiling on the curve
            v = vin_ceiling;
            cur = IVTrace_InterpI(trace, vin_ceiling);
        }
        if (vin_floor > 0 && v < vin_floor)
            continue; // below the converter's tracking window
        if (tpee && cur > TPEE_IIN_MAX)
            continue; // over the input current rating: the tracker settles on a higher-voltage point
        float pin = v * cur;
        if (pin <= 0)
            continue;
        float net, eff;
        if (tpee) {
            net = pin - TpeeLossW(v, cur, vbatt);
            eff = net / pin;
        } else {
            eff = MpptEfficiency(mppt_type, vbatt / v);
            net = pin * eff;
        }
        if (net > bestNet) {
            bestNet = net;
            bestV = v;
            bestI = cur;
            bestEff = eff;
        }
    }
    if (out_v) *out_v = bestV;
    if (out_i) *out_i = bestI;
    if (out_eff) *out_eff = bestEff;
    return bestNet;
}

// Clear-sky POA irradiance: Meinel air-mass attenuation on a 1353 W/m2 solar
// constant scaled by the user's irradiance knob (1000 = clear day, AM1 ~ 950),
// plus 10% sky-diffuse weighted by the surface's sky-view factor. Shaded cells
// keep only diffuse. This one function feeds all three simulation paths.
float ComputeCellIrradiance(float g_setting, float sun_alt_deg, float cos_inc, bool is_shaded, float normal_up) {
    if (sun_alt_deg <= 0)
        return 0;
    float sinAlt = sinf(sun_alt_deg * DEG2RAD);
    if (sinAlt < 0.02f)
        sinAlt = 0.02f;
    float am = 1.0f / sinAlt;
    float dni = (g_setting / 1000.0f) * 1353.0f * powf(0.7f, powf(am, 0.678f));
    float skyView = 0.5f * (1.0f + (normal_up > 0 ? normal_up : 0));
    float diffuse = 0.10f * dni * skyView;
    float beam = is_shaded ? 0.0f : dni * (cos_inc > 0 ? cos_inc : 0);
    return beam + diffuse;
}

float CellTempFromIrradiance(float ambient_c, float poa_wm2) {
    // NOCT model: T_cell = T_amb + (NOCT - 20) / 800 * G, NOCT = 45 C
    return ambient_c + (45.0f - 20.0f) / 800.0f * poa_wm2;
}

// Neighbouring cells are joined by tabbing ribbon, whose resistance is already
// part of the cell's series_r. Only gaps longer than ~1.5 cell pitches need a
// separate wire (row ends, jumps between body panels), so only those count.
float StringWiringResistance(AppState *app, const CellString *str, float *out_jumper_m) {
    if (out_jumper_m) *out_jumper_m = 0;
    if (!str || str->cell_count <= 0) return 0;

    float pitch = fmaxf(app->cell.width + app->snap.cell_gap, app->cell.height + app->snap.cell_gap_v);
    float threshold = 1.5f * pitch;

    float jumper = 0;
    bool have_prev = false;
    Vector3 prev = {0};
    for (int order = 0; order < str->cell_count; order++) {
        SolarCell *cell = NULL;
        for (int c = 0; c < app->cell_count; c++) {
            if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == order) {
                cell = &app->cells[c];
                break;
            }
        }
        if (!cell) continue;
        Vector3 pos = CellGetWorldPosition(app, cell);
        if (have_prev) {
            float d = Vector3Distance(prev, pos);
            if (d > threshold) jumper += d; // straight line: a lower bound on the real routed length
        }
        prev = pos;
        have_prev = true;
    }

    if (out_jumper_m) *out_jumper_m = jumper;
    if (app->sim_settings.wire_mohm_per_m <= 0) return 0;
    float lead = app->sim_settings.wire_lead_m > 0 ? app->sim_settings.wire_lead_m : 0;
    return (jumper + lead) * app->sim_settings.wire_mohm_per_m * 0.001f;
}

// One string through the physical bypass model (simulation/bypass_model.c), shared
// by the instant and time sims. poa_by_cell[c] is each cell's plane-of-array
// irradiance in W/m2, indexed like app->cells. Segment diodes and per-cell diode
// flags are both converted to diode segments, so the two sims treat them the same.
// Fills cell_indices (string order -> app->cells index); returns the cell count.
static int SolveStringPhysical(AppState *app, const CellString *str, const float *poa_by_cell, float ambient_c,
                               StringSimResult *result, BypassDetail *detail, int *cell_indices) {
    CellPreset *preset = &app->cell;
    static IVTrace traces[MAX_CELLS_PER_STRING];
    static float temps[MAX_CELLS_PER_STRING];
    static DiodeSegment segs[BYPASS_MAX_SEGMENTS];
    int order_to_idx[MAX_CELLS_PER_STRING];
    int n = 0;

    for (int order = 0; order < str->cell_count && order < MAX_CELLS_PER_STRING; order++) {
        order_to_idx[order] = -1;
        for (int c = 0; c < app->cell_count; c++) {
            if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == order) {
                float poa = poa_by_cell[c];
                temps[n] = CellTempFromIrradiance(ambient_c, poa);
                IVTrace_CreateCellTrace(&traces[n], preset->voc, preset->isc, preset->n_ideal, preset->series_r,
                                        poa / 1000.0f, temps[n]);
                order_to_idx[order] = n;
                cell_indices[n] = c;
                n++;
                break;
            }
        }
    }

    int ns = 0;
    for (int d = 0; d < app->bypass_diode_count && ns < BYPASS_MAX_SEGMENTS; d++) {
        BypassDiode *diode = &app->bypass_diodes[d];
        if (diode->string_id != str->id) continue;
        int so = -1, eo = -1;
        for (int c = 0; c < app->cell_count; c++) {
            if (app->cells[c].id == diode->start_cell_id) so = app->cells[c].order_in_string;
            if (app->cells[c].id == diode->end_cell_id) eo = app->cells[c].order_in_string;
        }
        if (so < 0 || eo < 0 || so >= str->cell_count || eo >= str->cell_count) continue;
        int a = order_to_idx[so < eo ? so : eo], b = order_to_idx[so > eo ? so : eo];
        if (a < 0 || b < 0) continue;
        segs[ns++] = (DiodeSegment) {a, b};
    }
    for (int i = 0; i < n && ns < BYPASS_MAX_SEGMENTS; i++) {
        if (app->cells[cell_indices[i]].has_bypass_diode) segs[ns++] = (DiodeSegment) {i, i};
    }

    int dm = app->sim_settings.diode_model;
    if (dm < 0 || dm >= DIODE_MODEL_COUNT) dm = 0;
    CellReverseModel rev = {app->sim_settings.rev_rsh, app->sim_settings.rev_vbr, app->sim_settings.rev_a,
                            app->sim_settings.rev_m};
    BypassSim_SolveString(traces, temps, n, segs, ns, &DIODE_MODELS[dm], preset->bypass_v_drop, &rev, result,
                          detail);
    return n;
}

float SimAllStringsNetPower(AppState *app, const float *poa_by_cell, float ambient_c, const float *wire_r,
                            float *diode_cond_w, float *diode_leak_w, float *hotspot_w) {
    float net = 0;
    static BypassDetail detail;
    int cell_indices[MAX_CELLS_PER_STRING];
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count == 0) continue;
        StringSimResult r;
        SolveStringPhysical(app, str, poa_by_cell, ambient_c, &r, &detail, cell_indices);
        if (wire_r) StringSim_ApplySeriesResistance(&r, wire_r[s]);
        net += MpptNetPower(app->sim_settings.mppt_type, app->sim_settings.battery_voltage,
                            app->sim_settings.mppt_vin_min, &r.iv_trace, NULL, NULL, NULL);
        if (diode_cond_w) *diode_cond_w += detail.diode_cond_w;
        if (diode_leak_w) *diode_leak_w += detail.diode_leak_w;
        if (hotspot_w && detail.max_cell_diss_w > *hotspot_w) *hotspot_w = detail.max_cell_diss_w;
    }
    // Unwired cells: simple area x efficiency, as in the time sim
    CellPreset *preset = &app->cell;
    float area = preset->width * preset->height;
    for (int c = 0; c < app->cell_count; c++) {
        if (app->cells[c].string_id < 0) net += poa_by_cell[c] * area * preset->efficiency;
    }
    return net;
}

const CellPreset *GetPreset(AppState *app, int index) {
    if (index >= 0 && index < CELL_PRESET_COUNT)
        return &CELL_PRESETS[index];
    if (index >= CELL_PRESET_COUNT && index < CELL_PRESET_COUNT + app->user_preset_count)
        return &app->user_presets[index - CELL_PRESET_COUNT];
    return &CELL_PRESETS[0];
}

// One preset per line: 10 numeric fields, then the name (may contain spaces)
void SaveUserPresets(AppState *app) {
    FILE *f = fopen(USER_PRESETS_FILE, "w");
    if (!f)
        return;
    for (int i = 0; i < app->user_preset_count; i++) {
        CellPreset *p = &app->user_presets[i];
        fprintf(f, "%.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %s\n", p->width, p->height, p->efficiency,
                p->voc, p->isc, p->vmp, p->imp, p->n_ideal, p->series_r, p->bypass_v_drop, p->name);
    }
    fclose(f);
}

void LoadUserPresets(AppState *app) {
    app->user_preset_count = 0;
    FILE *f = fopen(USER_PRESETS_FILE, "r");
    if (!f)
        return;
    char line[256];
    while (fgets(line, sizeof(line), f) && app->user_preset_count < MAX_USER_PRESETS) {
        CellPreset p = {0};
        int nameStart = 0;
        if (sscanf(line, "%f %f %f %f %f %f %f %f %f %f %n", &p.width, &p.height, &p.efficiency, &p.voc, &p.isc,
                   &p.vmp, &p.imp, &p.n_ideal, &p.series_r, &p.bypass_v_drop, &nameStart) != 10 ||
            nameStart <= 0) {
            continue;
        }
        snprintf(p.name, sizeof(p.name), "%s", line + nameStart);
        p.name[strcspn(p.name, "\r\n")] = '\0';
        if (p.name[0] == '\0')
            snprintf(p.name, sizeof(p.name), "Custom %d", app->user_preset_count + 1);
        app->user_presets[app->user_preset_count++] = p;
    }
    fclose(f);
}

//------------------------------------------------------------------------------
// Utility Functions
//------------------------------------------------------------------------------
Color LerpColor(Color a, Color b, float t) {
    return (Color) {(unsigned char) (a.r + (b.r - a.r) * t), (unsigned char) (a.g + (b.g - a.g) * t),
                    (unsigned char) (a.b + (b.b - a.b) * t), (unsigned char) (a.a + (b.a - a.a) * t)};
}

float Clampf(float value, float min, float max) {
    if (value < min)
        return min;
    if (value > max)
        return max;
    return value;
}

void SetStatus(AppState *app, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(app->status_msg, sizeof(app->status_msg), fmt, args);
    va_end(args);
}

Color GenerateStringColor(void) {
    // Generate saturated random color
    float hue = (float) (rand() % 360);
    float sat = 0.7f + (float) (rand() % 30) / 100.0f;
    float val = 0.8f + (float) (rand() % 20) / 100.0f;

    // HSV to RGB conversion
    float c = val * sat;
    float x = c * (1.0f - fabsf(fmodf(hue / 60.0f, 2.0f) - 1.0f));
    float m = val - c;

    float r, g, b;
    if (hue < 60) {
        r = c;
        g = x;
        b = 0;
    } else if (hue < 120) {
        r = x;
        g = c;
        b = 0;
    } else if (hue < 180) {
        r = 0;
        g = c;
        b = x;
    } else if (hue < 240) {
        r = 0;
        g = x;
        b = c;
    } else if (hue < 300) {
        r = x;
        g = 0;
        b = c;
    } else {
        r = c;
        g = 0;
        b = x;
    }

    return (Color) {(unsigned char) ((r + m) * 255), (unsigned char) ((g + m) * 255), (unsigned char) ((b + m) * 255),
                    230};
}

//------------------------------------------------------------------------------
// App Lifecycle
//------------------------------------------------------------------------------
void AppInit(AppState *app) {
    srand((unsigned int) time(NULL));

    // Initialize updater
    UpdaterInit();
    app->update_check_done = false;
    app->update_available = false;
    app->should_exit_for_update = false;
    app->latest_version[0] = '\0';

    app->time_sim_run = false;
    memset(&app->time_sim_results, 0, sizeof(TimeSimResults));
    // Initialize mode
    app->mode = MODE_IMPORT;
    app->sidebar_width = 280;

    // Mesh
    app->mesh_loaded = false;
    app->mesh_scale = 0.001f;
    app->mesh_rotation = (Vector3) {0, 0, 0};

    // Cells
    app->cell_count = 0;
    app->next_cell_id = 0;
    app->selected_preset = 0;
    app->cell = CELL_PRESETS[0];
    LoadUserPresets(app);

    // Auto-wire settings (kept so older code/projects stay compatible; the
    // auto-wire tool itself is not included in this build)
    app->auto_wire.num_strings = 3;
    app->auto_wire.total_diodes = 9;
    app->auto_wire.max_per_string = 130;
    app->auto_wire.orientation = 0; // auto

    app->bypass_marker_scale = 1.5f;

    // Strings
    app->string_count = 0;
    app->next_string_id = 0;
    app->active_string_id = -1;

    // Bypass diodes
    app->bypass_diode_count = 0;
    app->next_bypass_diode_id = 0;
    app->placing_bypass_diode = false;
    app->bypass_diode_start_cell = -1;

    // Modules
    InitModules(app);

    // Auto-layout
    InitAutoLayout(app);

    // Snap settings
    InitSnap(app);

    // Simulation defaults: World Solar Challenge - Darwin, start of September,
    // car driving south down the Stuart Highway
    app->sim_settings.latitude = -12.46f;
    app->sim_settings.longitude = 130.84f;
    app->sim_settings.year = 2025;
    app->sim_settings.month = 9;
    app->sim_settings.day = 1;
    app->sim_settings.hour = 12.0f;
    app->sim_settings.heading = 180.0f;
    app->sim_settings.irradiance = 1000.0f;
    app->sim_settings.mppt_type = MPPT_NONE;
    app->sim_settings.battery_voltage = 130.0f; // team nominal (max 150 V, min 80 V)
    app->sim_settings.mppt_vin_min = 0.0f; // enter the converter's datasheet minimum
    app->sim_settings.ambient_temp = 25.0f;
    app->sim_settings.wire_mohm_per_m = 0.0f; // off until set; see SimSettings for gauge values
    app->sim_settings.wire_lead_m = 0.0f;
    app->sim_settings.tz_hours = -99.0f; // derive from longitude (route sim sets ACST explicitly)
    RouteSimDefaults(&app->route_settings);
    app->diode_opt.max_diodes = MAX_BYPASS_DIODES;
    app->diode_opt.min_gain_wh = 0.5f; // Wh over the race: below this a diode's gain is model noise
    app->sim_settings.diode_model = 1; // PMEG045T100EPE reference Schottky
    app->sim_settings.rev_rsh = 20.0f; // cell sheet minimum; placeholder until reverse I-V is measured
    app->sim_settings.rev_vbr = 15.0f; // generic c-Si placeholder
    app->sim_settings.rev_a = 0.1f;
    app->sim_settings.rev_m = 3.0f;
    app->sim_run = false;

    // UI
    app->hovered_cell_id = -1;
    app->is_drag_selecting = false;
    app->drag_start = (Vector2){0, 0};
    app->drag_end = (Vector2){0, 0};

    // Cell selection
    memset(app->selected_cells, 0, sizeof(app->selected_cells));
    app->selected_count = 0;
    app->is_moving_selection = false;
    app->move_start_pos = (Vector3){0, 0, 0};
    app->move_offset = (Vector3){0, 0, 0};

    SetStatus(app, "Welcome! Load a mesh file to begin.");

    // Camera
    CameraInit(&app->cam);

    // raygui style
    GuiSetStyle(DEFAULT, TEXT_SIZE, 16);
}

void AppClose(AppState *app) {
    if (app->mesh_loaded) {
        UnloadModel(app->vehicle_model);
    }
    UpdaterCleanup();
}

//------------------------------------------------------------------------------
// Update Checking
//------------------------------------------------------------------------------
void CheckForUpdatesOnStartup(AppState *app) {
    // Start async check on first call
    if (!app->update_check_done && !IsUpdateCheckComplete()) {
        StartAsyncUpdateCheck();
        return;
    }

    // Check if async update check is complete
    if (!app->update_check_done && IsUpdateCheckComplete()) {
        app->update_check_done = true;

        UpdateCheckResult result = GetUpdateCheckResult();

        if (result.check_failed) {
            // Silently fail - don't bother user if network is unavailable
            TraceLog(LOG_WARNING, "Update check failed: %s", result.error_message);
            return;
        }

        if (result.update_available) {
            app->update_available = true;
            strncpy(app->latest_version, result.latest_version, sizeof(app->latest_version) - 1);
            app->latest_version[sizeof(app->latest_version) - 1] = '\0';

            // Show dialog and download if user accepts
            if (ShowUpdateDialog(&result)) {
                if (DownloadAndInstallUpdate(&result)) {
                    // Update installed, signal app to exit
                    app->should_exit_for_update = true;
                }
            }
        }
    }
}

// Camera implementation moved to camera.c

// STL loader implementation moved to stl_loader.c

//------------------------------------------------------------------------------
// Mesh Loading
//------------------------------------------------------------------------------
// keep_layout: loading a project - keep the cells, wiring, diodes and snap grid that
// were just read from the file instead of starting a fresh layout.
static bool LoadVehicleMeshEx(AppState *app, const char *path, bool keep_layout);

bool LoadVehicleMesh(AppState *app, const char *path) { return LoadVehicleMeshEx(app, path, false); }

static bool LoadVehicleMeshEx(AppState *app, const char *path, bool keep_layout) {
    // Unload existing mesh
    if (app->mesh_loaded) {
        UnloadModel(app->vehicle_model);
        app->mesh_loaded = false;
    }

    // Load model (use custom STL loader for .stl files)
    if (IsSTLFile(path)) {
        app->vehicle_model = LoadSTL(path);
    } else {
        app->vehicle_model = LoadModel(path);
    }
    if (app->vehicle_model.meshCount == 0) {
        SetStatus(app, "Error: Failed to load mesh");
        return false;
    }

    // Get raw bounds (identity transform)
    app->vehicle_model.transform = MatrixIdentity();
    app->mesh_bounds_raw = GetModelBoundingBox(app->vehicle_model);

    // Calculate raw center (pivot point for rotation)
    app->mesh_center_raw = (Vector3) {(app->mesh_bounds_raw.min.x + app->mesh_bounds_raw.max.x) / 2.0f,
                                      (app->mesh_bounds_raw.min.y + app->mesh_bounds_raw.max.y) / 2.0f,
                                      (app->mesh_bounds_raw.min.z + app->mesh_bounds_raw.max.z) / 2.0f};

    // Keep a copy of mesh for raycasting
    app->vehicle_mesh = app->vehicle_model.meshes[0];

    // Store path
    strncpy(app->mesh_path, path, MAX_PATH_LENGTH - 1);
    app->mesh_loaded = true;

    // Apply transform (scale, rotation, centering)
    UpdateMeshTransform(app);

    // Reset camera to fit mesh
    CameraFitToBounds(&app->cam, app->mesh_bounds);

    if (!keep_layout) {
        // Clear existing cells
        ClearAllCells(app);

        // Require re-anchoring the grid on each newly loaded mesh.
        app->snap.grid_origin = (Vector3){0, 0, 0};
        app->snap.grid_normal = (Vector3){0, 1, 0};
        app->snap.setting_grid_origin = false;
        app->snap.grid_configured = false;
    }

    SetStatus(app, "Loaded mesh: %s", GetFileName(path));
    return true;
}

void UpdateMeshTransform(AppState *app) {
    if (!app->mesh_loaded)
        return;

    // Build transform: translate to origin -> scale -> rotate -> translate to final position
    // This ensures rotation happens about the mesh center

    Vector3 center = app->mesh_center_raw;
    float scale = app->mesh_scale;
    Vector3 rot = app->mesh_rotation;

    // Step 1: Translate mesh center to origin
    Matrix toOrigin = MatrixTranslate(-center.x, -center.y, -center.z);

    // Step 2: Apply scale
    Matrix scaleM = MatrixScale(scale, scale, scale);

    // Step 3: Apply rotation (Euler angles: X, Y, Z order)
    Matrix rotX = MatrixRotateX(rot.x * DEG2RAD);
    Matrix rotY = MatrixRotateY(rot.y * DEG2RAD);
    Matrix rotZ = MatrixRotateZ(rot.z * DEG2RAD);
    Matrix rotation = MatrixMultiply(MatrixMultiply(rotX, rotY), rotZ);

    // Combine: toOrigin -> scale -> rotate
    Matrix transform = MatrixMultiply(toOrigin, scaleM);
    transform = MatrixMultiply(transform, rotation);

    // Calculate where the bounds end up after this transform
    // Transform the 8 corners of the raw bounding box
    Vector3 corners[8] = {
            {app->mesh_bounds_raw.min.x, app->mesh_bounds_raw.min.y, app->mesh_bounds_raw.min.z},
            {app->mesh_bounds_raw.max.x, app->mesh_bounds_raw.min.y, app->mesh_bounds_raw.min.z},
            {app->mesh_bounds_raw.min.x, app->mesh_bounds_raw.max.y, app->mesh_bounds_raw.min.z},
            {app->mesh_bounds_raw.max.x, app->mesh_bounds_raw.max.y, app->mesh_bounds_raw.min.z},
            {app->mesh_bounds_raw.min.x, app->mesh_bounds_raw.min.y, app->mesh_bounds_raw.max.z},
            {app->mesh_bounds_raw.max.x, app->mesh_bounds_raw.min.y, app->mesh_bounds_raw.max.z},
            {app->mesh_bounds_raw.min.x, app->mesh_bounds_raw.max.y, app->mesh_bounds_raw.max.z},
            {app->mesh_bounds_raw.max.x, app->mesh_bounds_raw.max.y, app->mesh_bounds_raw.max.z},
    };

    Vector3 newMin = {1e9f, 1e9f, 1e9f};
    Vector3 newMax = {-1e9f, -1e9f, -1e9f};

    for (int i = 0; i < 8; i++) {
        Vector3 p = Vector3Transform(corners[i], transform);
        newMin.x = fminf(newMin.x, p.x);
        newMin.y = fminf(newMin.y, p.y);
        newMin.z = fminf(newMin.z, p.z);
        newMax.x = fmaxf(newMax.x, p.x);
        newMax.y = fmaxf(newMax.y, p.y);
        newMax.z = fmaxf(newMax.z, p.z);
    }

    // Step 4: Translate so mesh is centered at X=0, Z=0 and bottom at Y=0
    float finalX = -(newMin.x + newMax.x) / 2.0f;
    float finalY = -newMin.y;
    float finalZ = -(newMin.z + newMax.z) / 2.0f;
    Matrix toFinal = MatrixTranslate(finalX, finalY, finalZ);

    // Final transform
    app->vehicle_model.transform = MatrixMultiply(transform, toFinal);

    // Update bounds to final position
    app->mesh_bounds.min = (Vector3) {newMin.x + finalX, newMin.y + finalY, newMin.z + finalZ};
    app->mesh_bounds.max = (Vector3) {newMax.x + finalX, newMax.y + finalY, newMax.z + finalZ};

    // Rescale/rotate moved the surface under existing cells — stored lifts are stale
    for (int i = 0; i < app->cell_count; i++)
        RecomputeCellLift(app, &app->cells[i]);
}

//------------------------------------------------------------------------------
// Cell Placement
//------------------------------------------------------------------------------

Vector3 CellGetWorldPosition(AppState *app, SolarCell *cell) {
    return Vector3Transform(cell->local_position, app->vehicle_model.transform);
}

Vector3 CellGetWorldNormal(AppState *app, SolarCell *cell) {
    // For normals, we need to use the inverse transpose of the transform
    // But for uniform scale and rotation only, we can just transform and normalize
    Matrix transform = app->vehicle_model.transform;
    // Zero out translation for normal transformation
    Matrix normalTransform = transform;
    normalTransform.m12 = 0;
    normalTransform.m13 = 0;
    normalTransform.m14 = 0;

    Vector3 worldNormal = Vector3Transform(cell->local_normal, normalTransform);
    return Vector3Normalize(worldNormal);
}

Vector3 CellGetWorldTangent(AppState *app, SolarCell *cell) {
    Matrix transform = app->vehicle_model.transform;
    // Zero out translation for direction transformation
    Matrix dirTransform = transform;
    dirTransform.m12 = 0;
    dirTransform.m13 = 0;
    dirTransform.m14 = 0;

    Vector3 worldTangent = Vector3Transform(cell->local_tangent, dirTransform);
    return Vector3Normalize(worldTangent);
}

// Lift (m along normal) needed so the flat cell quad clears a concave shell:
// sample the mesh height over the cell footprint and rise above the highest
// point, capped so a bad spot can't make the cell hover absurdly.
float ComputeSurfaceLift(AppState *app, Vector3 pos, Vector3 normal, Vector3 tangent) {
    float lift = CELL_SURFACE_OFFSET;
    if (!app->mesh_loaded)
        return lift;

    Vector3 forward = Vector3CrossProduct(normal, tangent);
    float hw = app->cell.width * 0.5f, hh = app->cell.height * 0.5f;
    const float castH = 0.5f; // rays start half a meter above the cell plane

    // 5x5 sample grid over the whole footprint — boundary-only samples miss a
    // ridge or bump crossing the middle of the cell (the old clipping bug)
    for (int i = 0; i < 5; i++) {
        for (int j = 0; j < 5; j++) {
            float su = (i - 2) * 0.5f, sv = (j - 2) * 0.5f; // -1..1
            Vector3 p = Vector3Add(pos, Vector3Add(Vector3Scale(tangent, su * hw), Vector3Scale(forward, sv * hh)));
            Ray ray;
            ray.position = Vector3Add(p, Vector3Scale(normal, castH));
            ray.direction = Vector3Scale(normal, -1.0f);
            RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
            if (!hit.hit)
                continue; // footprint overhangs the mesh edge here
            float height = castH - hit.distance; // surface height above the plane at this sample
            if (height + CELL_SURFACE_OFFSET > lift)
                lift = height + CELL_SURFACE_OFFSET;
        }
    }

    // Cap: needing more than 15mm means the spot is too curved for a flat cell
    float cap = CELL_SURFACE_OFFSET + 0.015f;
    return lift < cap ? lift : cap;
}

// Effective render offset for a cell (older/loaded cells may have no stored lift)
float CellLift(SolarCell *cell) {
    return cell->surface_lift > 0 ? cell->surface_lift : CELL_SURFACE_OFFSET;
}

void RecomputeCellLift(AppState *app, SolarCell *cell) {
    cell->surface_lift = ComputeSurfaceLift(app, CellGetWorldPosition(app, cell), CellGetWorldNormal(app, cell),
                                            CellGetWorldTangent(app, cell));
}

// Tangent (cell width direction) for a newly placed cell: base axis from the
// world Z reference, rotated about the surface normal by grid rotation plus the
// per-placement rotation (R key) — so cells follow a rotated snap grid and
// portrait/landscape orientations can mix in one layout.
Vector3 PlacementTangent(AppState *app, Vector3 world_normal) {
    Vector3 ref = {0, 0, 1};
    Vector3 t = Vector3CrossProduct(ref, world_normal);
    if (Vector3Length(t) < 0.001f) {
        ref = (Vector3) {1, 0, 0};
        t = Vector3CrossProduct(ref, world_normal);
    }
    t = Vector3Normalize(t);
    float rot = (app->snap.grid_rotation + app->snap.place_rotation) * DEG2RAD;
    if (rot != 0)
        t = Vector3RotateByAxisAngle(t, world_normal, rot);
    return t;
}

int PlaceCellEx(AppState *app, Vector3 world_position, Vector3 world_normal, bool check_overlap) {
    if (app->cell_count >= MAX_CELLS) {
        SetStatus(app, "Maximum cell count reached");
        return -1;
    }

    // Check minimum surface angle (in world space)
    if (world_normal.y < MIN_UPWARD_NORMAL) {
        SetStatus(app, "Surface too steep for cell placement");
        return -1;
    }

    Vector3 world_tangent = PlacementTangent(app, world_normal);

    // Check for overlapping cells (in world space) - skip if check_overlap is false.
    // Per-axis rectangle test: cells can be non-square, so a radius test would block
    // legitimate adjacent placement along the short axis.
    if (check_overlap) {
        CellPreset *preset = &app->cell;
        Vector3 world_forward = Vector3CrossProduct(world_normal, world_tangent);
        for (int i = 0; i < app->cell_count; i++) {
            Vector3 d = Vector3Subtract(CellGetWorldPosition(app, &app->cells[i]), world_position);
            if (fabsf(Vector3DotProduct(d, world_tangent)) < preset->width * MIN_CELL_DISTANCE_FACTOR &&
                fabsf(Vector3DotProduct(d, world_forward)) < preset->height * MIN_CELL_DISTANCE_FACTOR) {
                SetStatus(app, "Too close to existing cell");
                return -1;
            }
        }
    }

    // Convert world coords to local (inverse of mesh transform)
    Matrix invTransform = MatrixInvert(app->vehicle_model.transform);
    Vector3 local_position = Vector3Transform(world_position, invTransform);

    // Transform normal and tangent to local space
    Matrix normalInvTransform = invTransform;
    normalInvTransform.m12 = 0;
    normalInvTransform.m13 = 0;
    normalInvTransform.m14 = 0;
    Vector3 local_normal = Vector3Normalize(Vector3Transform(world_normal, normalInvTransform));
    Vector3 local_tangent = Vector3Normalize(Vector3Transform(world_tangent, normalInvTransform));

    // Create cell with local coordinates
    SolarCell *cell = &app->cells[app->cell_count];
    cell->id = app->next_cell_id++;
    cell->local_position = local_position;
    cell->local_normal = local_normal;
    cell->local_tangent = local_tangent;
    cell->string_id = -1;
    cell->order_in_string = -1;
    cell->has_bypass_diode = false;
    cell->is_shaded = false;
    cell->power_output = 0;
    cell->surface_lift = ComputeSurfaceLift(app, world_position, world_normal, world_tangent);

    app->cell_count++;

    SetStatus(app, "Placed cell #%d", cell->id);
    return cell->id;
}

// Wrapper for auto-layout (checks overlap)
int PlaceCell(AppState *app, Vector3 world_position, Vector3 world_normal) {
    return PlaceCellEx(app, world_position, world_normal, true);
}

void RemoveCell(AppState *app, int cell_id) {
    int idx = -1;
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].id == cell_id) {
            idx = i;
            break;
        }
    }

    if (idx < 0)
        return;

    SolarCell *cell = &app->cells[idx];

    // Remove from string if wired
    if (cell->string_id >= 0) {
        for (int s = 0; s < app->string_count; s++) {
            if (app->strings[s].id == cell->string_id) {
                CellString *str = &app->strings[s];
                // Remove from cell list
                for (int c = 0; c < str->cell_count; c++) {
                    if (str->cell_ids[c] == cell_id) {
                        // Shift remaining
                        for (int j = c; j < str->cell_count - 1; j++) {
                            str->cell_ids[j] = str->cell_ids[j + 1];
                        }
                        str->cell_count--;
                        break;
                    }
                }
                break;
            }
        }
    }

    // Remove cell by shifting array
    for (int i = idx; i < app->cell_count - 1; i++) {
        app->cells[i] = app->cells[i + 1];
    }
    app->cell_count--;

    SetStatus(app, "Removed cell");
}

void ClearAllCells(AppState *app) {
    app->cell_count = 0;
    app->string_count = 0;
    app->active_string_id = -1;
    app->sim_run = false;
    SetStatus(app, "Cleared all cells");
}

int FindCellAtPosition(AppState *app, Vector3 pos, float threshold) {
    for (int i = 0; i < app->cell_count; i++) {
        Vector3 worldPos = CellGetWorldPosition(app, &app->cells[i]);
        if (Vector3Distance(pos, worldPos) < threshold) {
            return app->cells[i].id;
        }
    }
    return -1;
}

int FindCellNearRay(AppState *app, Ray ray, float *out_distance) {
    int closest_id = -1;
    float closest_t = 1000000.0f;

    CellPreset *preset = &app->cell;

    // Exact quad picking: intersect the ray with each cell's plane and test the hit
    // point against the cell's actual width x height rectangle (cells can be
    // non-square, so a radius test would grab the neighbor on the short axis).
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *cell = &app->cells[i];
        Vector3 cellPos = CellGetWorldPosition(app, cell);
        Vector3 normal = CellGetWorldNormal(app, cell);

        float denom = Vector3DotProduct(ray.direction, normal);
        if (fabsf(denom) < 1e-6f)
            continue;
        float t = Vector3DotProduct(Vector3Subtract(cellPos, ray.position), normal) / denom;
        if (t <= 0 || t >= closest_t)
            continue;

        Vector3 hit = Vector3Add(ray.position, Vector3Scale(ray.direction, t));
        Vector3 d = Vector3Subtract(hit, cellPos);
        Vector3 right = CellGetWorldTangent(app, cell);
        Vector3 forward = Vector3CrossProduct(normal, right);

        if (fabsf(Vector3DotProduct(d, right)) <= preset->width * 0.5f &&
            fabsf(Vector3DotProduct(d, forward)) <= preset->height * 0.5f) {
            closest_t = t;
            closest_id = cell->id;
        }
    }

    if (out_distance)
        *out_distance = closest_t;
    return closest_id;
}

//------------------------------------------------------------------------------
// Cell Selection
//------------------------------------------------------------------------------

void ClearCellSelection(AppState *app) {
    memset(app->selected_cells, 0, sizeof(app->selected_cells));
    app->selected_count = 0;
    app->is_moving_selection = false;
}

bool IsCellSelected(AppState *app, int cell_index) {
    if (cell_index < 0 || cell_index >= app->cell_count) return false;
    return app->selected_cells[cell_index];
}

void SelectCell(AppState *app, int cell_index, bool add_to_selection) {
    if (cell_index < 0 || cell_index >= app->cell_count) return;

    if (!add_to_selection) {
        // Clear existing selection first
        ClearCellSelection(app);
    }

    if (!app->selected_cells[cell_index]) {
        app->selected_cells[cell_index] = true;
        app->selected_count++;
    }
}

void SelectCellsInRect(AppState *app, Vector2 screenMin, Vector2 screenMax, bool add_to_selection) {
    if (!add_to_selection) {
        ClearCellSelection(app);
    }

    // Normalize rectangle bounds
    float minX = fminf(screenMin.x, screenMax.x);
    float maxX = fmaxf(screenMin.x, screenMax.x);
    float minY = fminf(screenMin.y, screenMax.y);
    float maxY = fmaxf(screenMin.y, screenMax.y);

    for (int i = 0; i < app->cell_count; i++) {
        Vector3 worldPos = CellGetWorldPosition(app, &app->cells[i]);
        Vector2 screenPos = GetWorldToScreen(worldPos, app->cam.camera);

        if (screenPos.x >= minX && screenPos.x <= maxX &&
            screenPos.y >= minY && screenPos.y <= maxY) {
            if (!app->selected_cells[i]) {
                app->selected_cells[i] = true;
                app->selected_count++;
            }
        }
    }
}

void SelectAllCells(AppState *app) {
    ClearCellSelection(app);
    for (int i = 0; i < app->cell_count; i++) {
        app->selected_cells[i] = true;
    }
    app->selected_count = app->cell_count;
}

void DeleteSelectedCells(AppState *app) {
    if (app->selected_count == 0) return;

    // Delete from end to start to avoid index shifting issues
    for (int i = app->cell_count - 1; i >= 0; i--) {
        if (app->selected_cells[i]) {
            RemoveCell(app, app->cells[i].id);
        }
    }

    ClearCellSelection(app);
    SetStatus(app, "Deleted selected cells");
}

void MoveSelectedCells(AppState *app, Vector3 offset) {
    if (app->selected_count == 0) return;

    // Get inverse transform to convert world offset to local offset
    Matrix invTransform = MatrixInvert(app->vehicle_model.transform);
    Matrix normalInvTransform = invTransform;
    normalInvTransform.m12 = 0;
    normalInvTransform.m13 = 0;
    normalInvTransform.m14 = 0;

    // Transform offset to local space (direction only, not position)
    Vector3 localOffset = Vector3Transform(offset, normalInvTransform);

    for (int i = 0; i < app->cell_count; i++) {
        if (app->selected_cells[i]) {
            app->cells[i].local_position = Vector3Add(app->cells[i].local_position, localOffset);
            RecomputeCellLift(app, &app->cells[i]);
        }
    }
}

// Find cell index by ID
static int FindCellIndexById(AppState *app, int cell_id) {
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].id == cell_id) {
            return i;
        }
    }
    return -1;
}

//------------------------------------------------------------------------------
// Wiring
//------------------------------------------------------------------------------
int StartNewString(AppState *app) {
    if (app->string_count >= MAX_STRINGS) {
        SetStatus(app, "Maximum string count reached");
        return -1;
    }

    CellString *str = &app->strings[app->string_count];
    str->id = app->next_string_id++;
    str->color = GenerateStringColor();
    str->cell_count = 0;
    str->total_power = 0;

    app->active_string_id = str->id;
    app->string_count++;

    SetStatus(app, "Started string #%d", str->id);
    return str->id;
}

void AddCellToString(AppState *app, int cell_id) {
    // Find cell
    SolarCell *cell = NULL;
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].id == cell_id) {
            cell = &app->cells[i];
            break;
        }
    }
    if (!cell)
        return;

    // Check if already wired
    if (cell->string_id >= 0) {
        SetStatus(app, "Cell already wired to string #%d", cell->string_id);
        return;
    }

    // Start new string if needed
    if (app->active_string_id < 0) {
        if (StartNewString(app) < 0)
            return;
    }

    // Find active string
    CellString *str = NULL;
    for (int i = 0; i < app->string_count; i++) {
        if (app->strings[i].id == app->active_string_id) {
            str = &app->strings[i];
            break;
        }
    }
    if (!str)
        return;

    if (str->cell_count >= MAX_CELLS_PER_STRING) {
        SetStatus(app, "String is full");
        return;
    }

    // Add cell to string
    cell->string_id = str->id;
    cell->order_in_string = str->cell_count;
    str->cell_ids[str->cell_count++] = cell_id;

    SetStatus(app, "Added cell #%d to string #%d (%d cells)", cell_id, str->id, str->cell_count);
}

void UndoLastCellInString(AppState *app) {
    if (app->active_string_id < 0) {
        SetStatus(app, "Nothing to undo: no active string");
        return;
    }

    CellString *str = NULL;
    for (int i = 0; i < app->string_count; i++) {
        if (app->strings[i].id == app->active_string_id) {
            str = &app->strings[i];
            break;
        }
    }
    if (!str || str->cell_count == 0) {
        SetStatus(app, "Nothing to undo: string is empty");
        return;
    }

    int last_cell_id = str->cell_ids[str->cell_count - 1];
    str->cell_count--;

    for (int c = 0; c < app->cell_count; c++) {
        if (app->cells[c].id == last_cell_id) {
            app->cells[c].string_id = -1;
            app->cells[c].order_in_string = -1;
            break;
        }
    }

    SetStatus(app, "Removed cell #%d from string #%d (%d cells)", last_cell_id, str->id, str->cell_count);
}

void EndCurrentString(AppState *app) {
    if (app->active_string_id < 0) {
        SetStatus(app, "No active string");
        return;
    }

    // Find string and check if empty
    for (int i = 0; i < app->string_count; i++) {
        if (app->strings[i].id == app->active_string_id) {
            if (app->strings[i].cell_count == 0) {
                // Remove empty string
                for (int j = i; j < app->string_count - 1; j++) {
                    app->strings[j] = app->strings[j + 1];
                }
                app->string_count--;
            }
            break;
        }
    }

    SetStatus(app, "Ended string #%d", app->active_string_id);
    app->active_string_id = -1;
}

void CancelCurrentString(AppState *app) {
    if (app->active_string_id < 0)
        return;

    // Find string
    int strIdx = -1;
    for (int i = 0; i < app->string_count; i++) {
        if (app->strings[i].id == app->active_string_id) {
            strIdx = i;
            break;
        }
    }
    if (strIdx < 0)
        return;

    CellString *str = &app->strings[strIdx];

    // Unwire all cells in string
    for (int i = 0; i < str->cell_count; i++) {
        for (int c = 0; c < app->cell_count; c++) {
            if (app->cells[c].id == str->cell_ids[i]) {
                app->cells[c].string_id = -1;
                app->cells[c].order_in_string = -1;
                break;
            }
        }
    }

    // Remove string
    for (int i = strIdx; i < app->string_count - 1; i++) {
        app->strings[i] = app->strings[i + 1];
    }
    app->string_count--;

    SetStatus(app, "Cancelled string");
    app->active_string_id = -1;
}

void ClearAllWiring(AppState *app) {
    // Unwire all cells
    for (int i = 0; i < app->cell_count; i++) {
        app->cells[i].string_id = -1;
        app->cells[i].order_in_string = -1;
    }

    app->string_count = 0;
    app->active_string_id = -1;
    app->sim_run = false;

    // Diodes reference strings by id; without their strings they're dead weight
    app->bypass_diode_count = 0;

    SetStatus(app, "Cleared all wiring (and bypass diodes)");
}

//------------------------------------------------------------------------------
// Bypass Diodes
//------------------------------------------------------------------------------

int AddBypassDiode(AppState *app, int start_cell_id, int end_cell_id) {
    if (app->bypass_diode_count >= MAX_BYPASS_DIODES) {
        SetStatus(app, "Maximum bypass diodes reached");
        return -1;
    }

    SolarCell *start_cell = NULL;
    SolarCell *end_cell = NULL;
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].id == start_cell_id) start_cell = &app->cells[i];
        if (app->cells[i].id == end_cell_id) end_cell = &app->cells[i];
    }

    if (!start_cell || !end_cell) {
        SetStatus(app, "Invalid cell IDs for bypass diode");
        return -1;
    }

    if (start_cell->string_id < 0 || start_cell->string_id != end_cell->string_id) {
        SetStatus(app, "Cells must be on the same string");
        return -1;
    }

    if (start_cell->order_in_string > end_cell->order_in_string) {
        int temp = start_cell_id;
        start_cell_id = end_cell_id;
        end_cell_id = temp;
    }

    for (int i = 0; i < app->bypass_diode_count; i++) {
        if (app->bypass_diodes[i].start_cell_id == start_cell_id &&
            app->bypass_diodes[i].end_cell_id == end_cell_id) {
            SetStatus(app, "Bypass diode already exists");
            return -1;
        }
    }

    CellPreset *preset = &app->cell;

    BypassDiode *diode = &app->bypass_diodes[app->bypass_diode_count];
    diode->id = app->next_bypass_diode_id++;
    diode->string_id = start_cell->string_id;
    diode->start_cell_id = start_cell_id;
    diode->end_cell_id = end_cell_id;
    diode->is_conducting = false;
    diode->voltage_drop = preset->bypass_v_drop;
    app->bypass_diode_count++;

    SetStatus(app, "Added bypass diode #%d", diode->id);
    return diode->id;
}

void RemoveBypassDiode(AppState *app, int diode_id) {
    for (int i = 0; i < app->bypass_diode_count; i++) {
        if (app->bypass_diodes[i].id == diode_id) {
            // Shift remaining diodes down
            for (int j = i; j < app->bypass_diode_count - 1; j++) {
                app->bypass_diodes[j] = app->bypass_diodes[j + 1];
            }
            app->bypass_diode_count--;
            SetStatus(app, "Removed bypass diode");
            return;
        }
    }
}

void ClearAllBypassDiodes(AppState *app) {
    app->bypass_diode_count = 0;
    app->placing_bypass_diode = false;
    app->bypass_diode_start_cell = -1;
    SetStatus(app, "Cleared all bypass diodes");
}

static SolarCell *FindCellByOrder(AppState *app, int string_id, int order) {
    if (order < 0)
        return NULL;
    for (int c = 0; c < app->cell_count; c++) {
        if (app->cells[c].string_id == string_id && app->cells[c].order_in_string == order)
            return &app->cells[c];
    }
    return NULL;
}

// The electrical junction the diode terminal attaches to: between `cell` and its
// string neighbor, or just past the cell's outer edge at a string end. This makes
// the drawn arc span the bypassed segment INCLUSIVE of both endpoint cells.
static Vector3 BypassJunctionPoint(AppState *app, SolarCell *cell, SolarCell *neighbor, SolarCell *other_side) {
    Vector3 pos = CellGetWorldPosition(app, cell);
    if (neighbor) {
        return Vector3Scale(Vector3Add(pos, CellGetWorldPosition(app, neighbor)), 0.5f);
    }
    // String terminal: step just past the cell's outer edge, away from the string
    Vector3 normal = CellGetWorldNormal(app, cell);
    Vector3 right = CellGetWorldTangent(app, cell);
    Vector3 dir = right;
    if (other_side) {
        dir = Vector3Subtract(pos, CellGetWorldPosition(app, other_side));
        dir = Vector3Subtract(dir, Vector3Scale(normal, Vector3DotProduct(dir, normal)));
        if (Vector3Length(dir) > 0.0001f)
            dir = Vector3Normalize(dir);
        else
            dir = right;
    }
    Vector3 forward = Vector3CrossProduct(normal, right);
    float edge = 0.5f * (fabsf(Vector3DotProduct(dir, right)) * app->cell.width +
                         fabsf(Vector3DotProduct(dir, forward)) * app->cell.height);
    return Vector3Add(pos, Vector3Scale(dir, edge));
}

void DrawBypassDiodes(AppState *app) {
    for (int d = 0; d < app->bypass_diode_count; d++) {
        BypassDiode *diode = &app->bypass_diodes[d];

        // Find segment endpoint cells (start is the one earlier in string order)
        SolarCell *sc = NULL, *ec = NULL;
        for (int c = 0; c < app->cell_count; c++) {
            if (app->cells[c].id == diode->start_cell_id)
                sc = &app->cells[c];
            if (app->cells[c].id == diode->end_cell_id)
                ec = &app->cells[c];
        }
        if (!sc || !ec)
            continue;

        // Diode terminals sit on the junctions BETWEEN cells: cathode at the +
        // junction before the segment's first cell, anode at the - junction after
        // its last cell - the segment is inclusive of both endpoint cells.
        SolarCell *pred = FindCellByOrder(app, diode->string_id, sc->order_in_string - 1);
        SolarCell *succ = FindCellByOrder(app, diode->string_id, ec->order_in_string + 1);
        Vector3 startNormal = CellGetWorldNormal(app, sc);
        Vector3 endNormal = CellGetWorldNormal(app, ec);
        Vector3 startPos = BypassJunctionPoint(app, sc, pred, FindCellByOrder(app, diode->string_id, sc->order_in_string + 1));
        Vector3 endPos = BypassJunctionPoint(app, ec, succ, FindCellByOrder(app, diode->string_id, ec->order_in_string - 1));

        // Offset positions above the cells
        float scale = app->bypass_marker_scale;
        if (scale <= 0)
            scale = 1.0f;
        float offset = CELL_SURFACE_OFFSET + 0.01f * scale;
        startPos = Vector3Add(startPos, Vector3Scale(startNormal, offset));
        endPos = Vector3Add(endPos, Vector3Scale(endNormal, offset));

        // Draw arc/curve for bypass diode (simple version: draw higher arc)
        Vector3 midPos = Vector3Scale(Vector3Add(startPos, endPos), 0.5f);
        Vector3 avgNormal = Vector3Normalize(Vector3Add(startNormal, endNormal));
        midPos = Vector3Add(midPos, Vector3Scale(avgNormal, 0.02f * scale)); // Raise midpoint

        // Color: red if conducting (bypassing cells, matches bypass vis mode), dark green if idle
        Color diodeColor = diode->is_conducting ? RED : (Color){0, 140, 0, 255};

        // Thick arc (cylinders scale with the marker size; plain lines are 1px)
        float r = 0.0012f * scale;
        DrawCylinderEx(startPos, midPos, r, r, 6, diodeColor);
        DrawCylinderEx(midPos, endPos, r, r, 6, diodeColor);

        // Diode body at the midpoint
        DrawSphere(midPos, 0.004f * scale, diodeColor);
    }
}

// Helper struct for sorting cells in snake pattern
typedef struct {
    int cell_index;
    float x;
    float z;
} CellSortEntry;

// Global threshold for row grouping (set before sorting)
static float g_row_threshold = 0.1f;

// Comparison function for sorting by Z (row), then X
static int CompareCellsByRow(const void *a, const void *b) {
    const CellSortEntry *ca = (const CellSortEntry *)a;
    const CellSortEntry *cb = (const CellSortEntry *)b;

    // Compare Z first (rows) - use threshold for grouping
    if (ca->z < cb->z - g_row_threshold) return -1;
    if (ca->z > cb->z + g_row_threshold) return 1;

    // Same row - compare X (left to right)
    if (ca->x < cb->x) return -1;
    if (ca->x > cb->x) return 1;
    return 0;
}

int AddCellsInRectToString(AppState *app, Vector2 screenMin, Vector2 screenMax) {
    // Normalize rectangle bounds
    float minX = fminf(screenMin.x, screenMax.x);
    float maxX = fmaxf(screenMin.x, screenMax.x);
    float minY = fminf(screenMin.y, screenMax.y);
    float maxY = fmaxf(screenMin.y, screenMax.y);

    // Start new string if needed
    if (app->active_string_id < 0) {
        if (StartNewString(app) < 0)
            return 0;
    }

    // First pass: collect all cells in the selection rectangle
    CellSortEntry *selected = (CellSortEntry *)malloc(app->cell_count * sizeof(CellSortEntry));
    int selectedCount = 0;

    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *cell = &app->cells[i];

        // Skip already wired cells
        if (cell->string_id >= 0)
            continue;

        // Get world position and project to screen
        Vector3 worldPos = CellGetWorldPosition(app, cell);
        Vector2 screenPos = GetWorldToScreen(worldPos, app->cam.camera);

        // Check if within selection rectangle
        if (screenPos.x >= minX && screenPos.x <= maxX &&
            screenPos.y >= minY && screenPos.y <= maxY) {
            selected[selectedCount].cell_index = i;
            selected[selectedCount].x = worldPos.x;
            selected[selectedCount].z = worldPos.z;
            selectedCount++;
        }
    }

    if (selectedCount == 0) {
        free(selected);
        return 0;
    }

    // Determine row spacing from cell preset
    CellPreset *preset = &app->cell;
    float rowThreshold = preset->height * 0.8f; // Cells within 0.8x cell height are same row

    // Set global threshold for sort comparison
    g_row_threshold = rowThreshold;

    // Sort cells by Z (row), then X within each row
    qsort(selected, selectedCount, sizeof(CellSortEntry), CompareCellsByRow);

    // Now apply snake pattern by identifying row boundaries and reversing odd rows
    // First, identify row boundaries (where Z changes significantly)
    int *rowBoundaries = (int *)malloc((selectedCount + 1) * sizeof(int));
    int numRows = 0;
    rowBoundaries[0] = 0;

    float prevZ = selected[0].z;
    for (int i = 1; i < selectedCount; i++) {
        // Check if this cell is in a different row
        if (fabsf(selected[i].z - prevZ) > rowThreshold) {
            numRows++;
            rowBoundaries[numRows] = i;
            prevZ = selected[i].z;
        }
    }
    numRows++;
    rowBoundaries[numRows] = selectedCount;

    // Reverse odd-indexed rows for snake pattern
    for (int row = 0; row < numRows; row++) {
        if (row % 2 == 1) {
            int left = rowBoundaries[row];
            int right = rowBoundaries[row + 1] - 1;
            while (left < right) {
                CellSortEntry temp = selected[left];
                selected[left] = selected[right];
                selected[right] = temp;
                left++;
                right--;
            }
        }
    }

    free(rowBoundaries);

    // Now add cells to string in snake order
    int added = 0;
    CellString *str = NULL;
    for (int s = 0; s < app->string_count; s++) {
        if (app->strings[s].id == app->active_string_id) {
            str = &app->strings[s];
            break;
        }
    }

    if (str) {
        for (int i = 0; i < selectedCount && str->cell_count < MAX_CELLS_PER_STRING; i++) {
            SolarCell *cell = &app->cells[selected[i].cell_index];
            cell->string_id = str->id;
            cell->order_in_string = str->cell_count;
            str->cell_ids[str->cell_count++] = cell->id;
            added++;
        }
    }

    free(selected);

    if (added > 0) {
        SetStatus(app, "Added %d cells to string #%d (snake pattern)", added, app->active_string_id);
    }

    return added;
}

//------------------------------------------------------------------------------
// Modules
//------------------------------------------------------------------------------
void InitModules(AppState *app) {
    app->module_count = 0;
    app->selected_module = -1;
    app->placing_module = false;

// Create modules directory if it doesn't exist
#ifdef _WIN32
    _mkdir(MODULES_DIRECTORY);
#else
    mkdir(MODULES_DIRECTORY, 0755);
#endif

    // Load existing modules
    LoadAllModules(app);
}

int CreateModuleFromCells(AppState *app, const char *name) {
    if (app->cell_count == 0) {
        SetStatus(app, "No cells to create module from");
        return -1;
    }

    if (app->module_count >= MAX_MODULES) {
        SetStatus(app, "Maximum module count reached");
        return -1;
    }

    CellModule *mod = &app->modules[app->module_count];
    strncpy(mod->name, name, MAX_MODULE_NAME - 1);
    mod->name[MAX_MODULE_NAME - 1] = '\0';
    mod->preset_index = app->selected_preset;
    mod->cell_count = 0;

    // Calculate center of all cells (in world coordinates)
    Vector3 center = {0, 0, 0};
    for (int i = 0; i < app->cell_count && i < MAX_CELLS_PER_MODULE; i++) {
        Vector3 worldPos = CellGetWorldPosition(app, &app->cells[i]);
        center = Vector3Add(center, worldPos);
    }
    int count = (app->cell_count < MAX_CELLS_PER_MODULE) ? app->cell_count : MAX_CELLS_PER_MODULE;
    center = Vector3Scale(center, 1.0f / count);

    // Store cells relative to center
    float minX = 1e9f, maxX = -1e9f;
    float minZ = 1e9f, maxZ = -1e9f;

    for (int i = 0; i < count; i++) {
        Vector3 worldPos = CellGetWorldPosition(app, &app->cells[i]);
        Vector3 worldNormal = CellGetWorldNormal(app, &app->cells[i]);

        mod->cells[i].offset = Vector3Subtract(worldPos, center);
        mod->cells[i].normal = worldNormal;

        minX = fminf(minX, mod->cells[i].offset.x);
        maxX = fmaxf(maxX, mod->cells[i].offset.x);
        minZ = fminf(minZ, mod->cells[i].offset.z);
        maxZ = fmaxf(maxZ, mod->cells[i].offset.z);

        mod->cell_count++;
    }

    mod->width = maxX - minX;
    mod->height = maxZ - minZ;

    // Save module to disk
    char filename[MAX_PATH_LENGTH];
    snprintf(filename, sizeof(filename), "%s/%s.json", MODULES_DIRECTORY, name);
    SaveModule(mod, filename);

    app->module_count++;
    SetStatus(app, "Created module '%s' with %d cells", name, mod->cell_count);
    return app->module_count - 1;
}

bool SaveModule(CellModule *module, const char *filename) {
    FILE *f = fopen(filename, "w");
    if (!f)
        return false;

    fprintf(f, "{\n");
    fprintf(f, "  \"name\": \"%s\",\n", module->name);
    fprintf(f, "  \"preset_index\": %d,\n", module->preset_index);
    fprintf(f, "  \"width\": %.6f,\n", module->width);
    fprintf(f, "  \"height\": %.6f,\n", module->height);
    fprintf(f, "  \"cell_count\": %d,\n", module->cell_count);
    fprintf(f, "  \"cells\": [\n");

    for (int i = 0; i < module->cell_count; i++) {
        CellTemplate *ct = &module->cells[i];
        fprintf(f, "    {\n");
        fprintf(f, "      \"offset\": [%.6f, %.6f, %.6f],\n", ct->offset.x, ct->offset.y, ct->offset.z);
        fprintf(f, "      \"normal\": [%.6f, %.6f, %.6f]\n", ct->normal.x, ct->normal.y, ct->normal.z);
        fprintf(f, "    }%s\n", (i < module->cell_count - 1) ? "," : "");
    }

    fprintf(f, "  ]\n");
    fprintf(f, "}\n");

    fclose(f);
    return true;
}

bool LoadAppModule(CellModule *module, const char *filename) {
    FILE *f = fopen(filename, "r");
    if (!f)
        return false;

    // Simple JSON parsing (not robust, but works for our format)
    char line[256];
    module->cell_count = 0;
    int parsedCellCount = 0;  // Running counter for cells as we parse them

    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "\"name\":")) {
            char *start = strchr(line, ':');
            if (start) {
                start = strchr(start, '"') + 1;
                char *end = strrchr(line, '"');
                if (start && end && end > start) {
                    int len = end - start;
                    if (len >= MAX_MODULE_NAME)
                        len = MAX_MODULE_NAME - 1;
                    strncpy(module->name, start, len);
                    module->name[len] = '\0';
                }
            }
        } else if (strstr(line, "\"preset_index\":")) {
            sscanf(line, " \"preset_index\": %d", &module->preset_index);
        } else if (strstr(line, "\"width\":")) {
            sscanf(line, " \"width\": %f", &module->width);
        } else if (strstr(line, "\"height\":")) {
            sscanf(line, " \"height\": %f", &module->height);
        } else if (strstr(line, "\"cell_count\":")) {
            sscanf(line, " \"cell_count\": %d", &module->cell_count);
        } else if (strstr(line, "\"offset\":")) {
            if (parsedCellCount < MAX_CELLS_PER_MODULE) {
                float x, y, z;
                char *bracket = strchr(line, '[');
                if (bracket && sscanf(bracket, "[%f, %f, %f]", &x, &y, &z) == 3) {
                    module->cells[parsedCellCount].offset = (Vector3) {x, y, z};
                }
            }
        } else if (strstr(line, "\"normal\":")) {
            // Normal follows offset for same cell
            if (parsedCellCount < MAX_CELLS_PER_MODULE) {
                float x, y, z;
                char *bracket = strchr(line, '[');
                if (bracket && sscanf(bracket, "[%f, %f, %f]", &x, &y, &z) == 3) {
                    module->cells[parsedCellCount].normal = (Vector3) {x, y, z};
                }
            }
            parsedCellCount++;  // Move to next cell after parsing both offset and normal
        }
    }

    // Use parsed count if cell_count wasn't in file or was wrong
    if (parsedCellCount > 0 && parsedCellCount != module->cell_count) {
        module->cell_count = parsedCellCount;
    }

    fclose(f);
    return module->cell_count > 0;
}

void LoadAllModules(AppState *app) {
    app->module_count = 0;

#ifdef _WIN32
    WIN32_FIND_DATA fd;
    char pattern[MAX_PATH_LENGTH];
    snprintf(pattern, sizeof(pattern), "%s\\*.json", MODULES_DIRECTORY);
    HANDLE hFind = FindFirstFile(pattern, &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                char filepath[MAX_PATH_LENGTH];
                snprintf(filepath, sizeof(filepath), "%s\\%s", MODULES_DIRECTORY, fd.cFileName);
                if (app->module_count < MAX_MODULES) {
                    if (LoadAppModule(&app->modules[app->module_count], filepath)) {
                        app->module_count++;
                    }
                }
            }
        } while (FindNextFile(hFind, &fd));
        FindClose(hFind);
    }
#else
    DIR *dir = opendir(MODULES_DIRECTORY);
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL && app->module_count < MAX_MODULES) {
            if (entry->d_type == DT_REG || entry->d_type == DT_UNKNOWN) {
                const char *ext = strrchr(entry->d_name, '.');
                if (ext && strcmp(ext, ".json") == 0) {
                    char filepath[MAX_PATH_LENGTH];
                    snprintf(filepath, sizeof(filepath), "%s/%s", MODULES_DIRECTORY, entry->d_name);
                    if (LoadAppModule(&app->modules[app->module_count], filepath)) {
                        app->module_count++;
                    }
                }
            }
        }
        closedir(dir);
    }
#endif

    if (app->module_count > 0) {
        TraceLog(LOG_INFO, "Loaded %d modules", app->module_count);
    }
}

int PlaceModule(AppState *app, int module_index, Vector3 world_position, Vector3 world_normal) {
    if (module_index < 0 || module_index >= app->module_count)
        return 0;

    CellModule *mod = &app->modules[module_index];
    int placed = 0;

    // Calculate rotation to align module with surface normal
    // For simplicity, we just offset cells - proper rotation would need more math
    for (int i = 0; i < mod->cell_count; i++) {
        Vector3 cellPos = Vector3Add(world_position, mod->cells[i].offset);

        // Try to place cell (may fail if overlapping)
        int id = PlaceCell(app, cellPos, mod->cells[i].normal);
        if (id >= 0)
            placed++;
    }

    SetStatus(app, "Placed module '%s' (%d/%d cells)", mod->name, placed, mod->cell_count);
    return placed;
}

void DeleteModule(AppState *app, int module_index) {
    if (module_index < 0 || module_index >= app->module_count)
        return;

    // Delete file
    char filename[MAX_PATH_LENGTH];
    snprintf(filename, sizeof(filename), "%s/%s.json", MODULES_DIRECTORY, app->modules[module_index].name);
    remove(filename);

    // Shift modules
    for (int i = module_index; i < app->module_count - 1; i++) {
        app->modules[i] = app->modules[i + 1];
    }
    app->module_count--;

    if (app->selected_module >= app->module_count) {
        app->selected_module = app->module_count - 1;
    }

    SetStatus(app, "Deleted module");
}

// Auto-layout implementation in auto_layout.c

//------------------------------------------------------------------------------
// Snap Controls
//------------------------------------------------------------------------------
void InitSnap(AppState *app) {
    app->snap.grid_snap_enabled = false;
    app->snap.cell_gap = 0.002f; // 2mm between cells
    app->snap.cell_gap_v = 0.002f;
    app->snap.align_to_surface = true;
    app->snap.show_grid = false;

    // Grid positioning
    app->snap.grid_origin = (Vector3){0, 0, 0};
    app->snap.grid_normal = (Vector3){0, 1, 0};
    app->snap.grid_rotation = 0.0f;
    app->snap.place_rotation = 0.0f;
    app->snap.setting_grid_origin = false;
    app->snap.grid_configured = false;
    app->snap.lock_to_centerline = false;
    app->snap.centerline_axis = 0; // X is the car's width by default
}

// Grid pitch (cell footprint + gap) along grid tangent1/tangent2. Honors the
// R-key placement rotation: rotated cells put their width along tangent2, so
// snapping, the drawn grid, and auto-layout must all swap together.
void GridPitch(AppState *app, float *pitchU, float *pitchV) {
    *pitchU = app->cell.width + app->snap.cell_gap;
    *pitchV = app->cell.height + app->snap.cell_gap_v;
    if (app->snap.place_rotation != 0) {
        float tmp = *pitchU;
        *pitchU = *pitchV;
        *pitchV = tmp;
    }
}

void WireGridBasis(AppState *app, Vector3 *t1, Vector3 *t2) {
    Vector3 normal = app->snap.grid_normal;
    if (Vector3Length(normal) < 1e-6f)
        normal = (Vector3){0, 1, 0}; // grid not set yet: horizontal
    normal = Vector3Normalize(normal);

    // Same construction as ApplyGridSnap / DrawSnapGrid
    Vector3 ref = (Vector3){0, 0, 1};
    if (fabsf(Vector3DotProduct(normal, ref)) > 0.9f) {
        ref = (Vector3){1, 0, 0};
    }
    Vector3 a = Vector3Normalize(Vector3CrossProduct(ref, normal));
    Vector3 b = Vector3Normalize(Vector3CrossProduct(normal, a));

    float rotRad = app->snap.grid_rotation * DEG2RAD;
    float c = cosf(rotRad), s = sinf(rotRad);
    *t1 = Vector3Add(Vector3Scale(a, c), Vector3Scale(b, s));
    *t2 = Vector3Add(Vector3Scale(a, -s), Vector3Scale(b, c));
}

Vector3 ApplyGridSnap(AppState *app, Vector3 position) {
    if (!app->snap.grid_snap_enabled)
        return position;

    float pitchU, pitchV;
    GridPitch(app, &pitchU, &pitchV);
    if (pitchU <= 0 || pitchV <= 0)
        return position;

    // Build local coordinate system from grid_normal
    Vector3 normal = Vector3Normalize(app->snap.grid_normal);

    // Create tangent vectors perpendicular to the normal
    Vector3 tangent1, tangent2;
    Vector3 ref = (Vector3){0, 0, 1};
    if (fabsf(Vector3DotProduct(normal, ref)) > 0.9f) {
        ref = (Vector3){1, 0, 0};
    }
    tangent1 = Vector3Normalize(Vector3CrossProduct(ref, normal));
    tangent2 = Vector3Normalize(Vector3CrossProduct(normal, tangent1));

    // Apply grid rotation to tangent vectors
    float rotRad = app->snap.grid_rotation * DEG2RAD;
    float cosR = cosf(rotRad);
    float sinR = sinf(rotRad);
    Vector3 rotT1 = Vector3Add(Vector3Scale(tangent1, cosR), Vector3Scale(tangent2, sinR));
    Vector3 rotT2 = Vector3Add(Vector3Scale(tangent1, -sinR), Vector3Scale(tangent2, cosR));
    tangent1 = rotT1;
    tangent2 = rotT2;

    // Project position into local UV space relative to grid_origin
    Vector3 relPos = Vector3Subtract(position, app->snap.grid_origin);
    float u = Vector3DotProduct(relPos, tangent1);
    float v = Vector3DotProduct(relPos, tangent2);

    // Snap U and V to cell centers (center of grid rectangles, not intersections)
    u = floorf(u / pitchU) * pitchU + pitchU * 0.5f;
    v = floorf(v / pitchV) * pitchV + pitchV * 0.5f;

    // Convert back to world space
    Vector3 snapped = app->snap.grid_origin;
    snapped = Vector3Add(snapped, Vector3Scale(tangent1, u));
    snapped = Vector3Add(snapped, Vector3Scale(tangent2, v));

    // Raycast down to mesh surface to get final Y position
    if (app->mesh_loaded) {
        Ray ray;
        ray.position = (Vector3){snapped.x, app->mesh_bounds.max.y + 1.0f, snapped.z};
        ray.direction = (Vector3){0, -1, 0};

        RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
        if (hit.hit) {
            snapped.y = hit.point.y;
        }
    }

    return snapped;
}

// Surface normal directly below p. Grid snap can move a cell up to a full pitch
// from the hovered point, so the hover triangle's normal is wrong on a curved
// shell — placing with it tilts the cell into the surface (clipping). Only
// meaningful when snap moved the point (snap already raycasts down for height).
static Vector3 SnappedSurfaceNormal(AppState *app, Vector3 p, Vector3 fallback) {
    if (!app->snap.grid_snap_enabled || !app->mesh_loaded)
        return fallback;
    Ray down;
    down.position = (Vector3) {p.x, app->mesh_bounds.max.y + 1.0f, p.z};
    down.direction = (Vector3) {0, -1, 0};
    RayCollision rc = GetRayCollisionMesh(down, app->vehicle_mesh, app->vehicle_model.transform);
    return rc.hit ? rc.normal : fallback;
}

// Snap a candidate grid-origin point onto the car's centerline (X=0 or Z=0
// depending on snap.centerline_axis) by zeroing the cross-axis and re-raycasting
// straight down to recover the mesh point + normal. Returns true if the
// projection landed on the mesh; false means the centerline doesn't cross the
// mesh at this longitudinal position (caller can keep the raw hit).
static bool ProjectToCenterline(AppState *app, Vector3 *point, Vector3 *normal) {
    if (!app->snap.lock_to_centerline || !app->mesh_loaded) {
        return false;
    }
    Vector3 p = *point;
    if (app->snap.centerline_axis == 0) {
        p.x = 0.0f;
    } else {
        p.z = 0.0f;
    }
    Ray down;
    down.position = (Vector3){p.x, app->mesh_bounds.max.y + 1.0f, p.z};
    down.direction = (Vector3){0, -1, 0};
    RayCollision rc = GetRayCollisionMesh(down, app->vehicle_mesh, app->vehicle_model.transform);
    if (!rc.hit) {
        return false;
    }
    *point = rc.point;
    *normal = rc.normal;
    return true;
}

// When the user clicks near an existing cell while setting the grid origin,
// snap the origin onto that cell's grid-slot corner (cell edge + half gap).
// Grid lines pass through the origin, so a re-anchored or R-rotated grid then
// lines up gap-perfect against the already-placed block instead of landing at
// an arbitrary click offset. Skipped under centerline lock (they'd fight).
static bool SnapOriginToCellGrid(AppState *app, Vector3 *point) {
    if (app->snap.lock_to_centerline || app->cell_count == 0)
        return false;

    float reach = app->cell.width + app->cell.height; // ~1 cell away: farther clicks mean "no alignment"
    int best = -1;
    float bestD = reach;
    for (int i = 0; i < app->cell_count; i++) {
        Vector3 d = Vector3Subtract(CellGetWorldPosition(app, &app->cells[i]), *point);
        float dist = sqrtf(d.x * d.x + d.z * d.z); // plan view; the grid is horizontal
        if (dist < bestD) {
            bestD = dist;
            best = i;
        }
    }
    if (best < 0)
        return false;

    SolarCell *cell = &app->cells[best];
    Vector3 C = CellGetWorldPosition(app, cell);
    Vector3 t1, t2;
    WireGridBasis(app, &t1, &t2);

    // The cell's grid slot depends on its own orientation (mixed-rotation layouts)
    bool widthAlongU = fabsf(Vector3DotProduct(CellGetWorldTangent(app, cell), t1)) >= 0.707f;
    float slotU = widthAlongU ? app->cell.width + app->snap.cell_gap : app->cell.height + app->snap.cell_gap_v;
    float slotV = widthAlongU ? app->cell.height + app->snap.cell_gap_v : app->cell.width + app->snap.cell_gap;

    Vector3 rel = Vector3Subtract(*point, C);
    float su = Vector3DotProduct(rel, t1) >= 0 ? 1.0f : -1.0f;
    float sv = Vector3DotProduct(rel, t2) >= 0 ? 1.0f : -1.0f;
    Vector3 corner = Vector3Add(C, Vector3Add(Vector3Scale(t1, su * slotU * 0.5f), Vector3Scale(t2, sv * slotV * 0.5f)));
    point->x = corner.x;
    point->z = corner.z;
    return true;
}

void DrawSnapGrid(AppState *app) {
    if (!app->mesh_loaded)
        return;

    float pitchU, pitchV;
    GridPitch(app, &pitchU, &pitchV);
    if (pitchU <= 0 || pitchV <= 0)
        return;

    // Determine origin and normal - use hover position when setting grid origin
    Vector3 origin = app->snap.grid_origin;
    Vector3 normal = app->snap.grid_normal;
    bool isPreview = false;

    if (app->snap.setting_grid_origin) {
        // Show preview grid at mouse hover position
        Vector2 mouse = GetMousePosition();
        if (mouse.x > app->sidebar_width) {
            Ray ray = GetMouseRay(mouse, app->cam.camera);
            RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
            if (hit.hit && hit.normal.y > 0.1f) {
                origin = hit.point;
                normal = hit.normal;
                // Mirror the centerline lock and cell alignment on the preview
                // so the user sees exactly where the click will land.
                ProjectToCenterline(app, &origin, &normal);
                SnapOriginToCellGrid(app, &origin);
                // Force horizontal preview (matches click behavior).
                normal = (Vector3){0, 1, 0};
                isPreview = true;
            } else {
                return; // No valid hover, don't draw preview
            }
        } else {
            return; // Mouse over sidebar
        }
    } else if (!app->snap.show_grid) {
        return; // Grid display disabled and not setting origin
    }

    normal = Vector3Normalize(normal);

    // Create tangent vectors perpendicular to the normal
    Vector3 tangent1, tangent2;
    Vector3 ref = (Vector3){0, 0, 1};
    if (fabsf(Vector3DotProduct(normal, ref)) > 0.9f) {
        ref = (Vector3){1, 0, 0};
    }
    tangent1 = Vector3Normalize(Vector3CrossProduct(ref, normal));
    tangent2 = Vector3Normalize(Vector3CrossProduct(normal, tangent1));

    // Apply grid_rotation to tangent vectors
    float rotRad = app->snap.grid_rotation * DEG2RAD;
    float cosR = cosf(rotRad);
    float sinR = sinf(rotRad);
    Vector3 rotT1 = Vector3Add(Vector3Scale(tangent1, cosR), Vector3Scale(tangent2, sinR));
    Vector3 rotT2 = Vector3Add(Vector3Scale(tangent1, -sinR), Vector3Scale(tangent2, cosR));
    tangent1 = rotT1;
    tangent2 = rotT2;

    // Grid extent: 5 m end-to-end on each axis regardless of cell pitch
    float halfSpan = 2.5f;
    int uExtent = (int)ceilf(halfSpan / pitchU);
    int vExtent = (int)ceilf(halfSpan / pitchV);

    // Use different colors for preview vs actual grid
    Color gridColor, originColor;
    float liftHeight = 0.005f;  // Height above surface
    if (isPreview) {
        gridColor = (Color){0, 0, 180, 220};      // Dark blue grid lines
        originColor = (Color){255, 100, 0, 255};  // Orange for origin axes (stands out)
    } else {
        gridColor = (Color){80, 80, 255, 180};    // Blue grid lines
        originColor = (Color){255, 50, 50, 255};  // Red for origin axes
    }

    // Render the grid as an overlay on top of the car body so curved
    // surfaces never clip through the flat grid plane.
    rlDrawRenderBatchActive();
    rlDisableDepthTest();

    // Draw grid lines along tangent1 direction (varying tangent2)
    for (int i = -vExtent; i <= vExtent; i++) {
        Vector3 offset = Vector3Scale(tangent2, i * pitchV);
        Vector3 start = Vector3Add(origin, Vector3Add(offset, Vector3Scale(tangent1, -uExtent * pitchU)));
        Vector3 end = Vector3Add(origin, Vector3Add(offset, Vector3Scale(tangent1, uExtent * pitchU)));

        // Lift above surface along normal direction
        start = Vector3Add(start, Vector3Scale(normal, liftHeight));
        end = Vector3Add(end, Vector3Scale(normal, liftHeight));

        // Highlight origin axes in red
        if (i == 0) {
            DrawLine3D(start, end, originColor);
        } else {
            DrawLine3D(start, end, gridColor);
        }
    }

    // Draw grid lines along tangent2 direction (varying tangent1)
    for (int i = -uExtent; i <= uExtent; i++) {
        Vector3 offset = Vector3Scale(tangent1, i * pitchU);
        Vector3 start = Vector3Add(origin, Vector3Add(offset, Vector3Scale(tangent2, -vExtent * pitchV)));
        Vector3 end = Vector3Add(origin, Vector3Add(offset, Vector3Scale(tangent2, vExtent * pitchV)));

        // Lift above surface along normal direction
        start = Vector3Add(start, Vector3Scale(normal, liftHeight));
        end = Vector3Add(end, Vector3Scale(normal, liftHeight));

        // Highlight origin axes in red
        if (i == 0) {
            DrawLine3D(start, end, originColor);
        } else {
            DrawLine3D(start, end, gridColor);
        }
    }

    // Draw small sphere marker at grid origin
    Vector3 markerPos = Vector3Add(origin, Vector3Scale(normal, 0.015f));
    DrawSphere(markerPos, 0.012f, originColor);

    rlDrawRenderBatchActive();
    rlEnableDepthTest();
}

//------------------------------------------------------------------------------
// Simulation
//------------------------------------------------------------------------------
Vector3 CalculateSunDirection(SimSettings *s, float *out_alt, float *out_az) {
    // Simplified solar position algorithm (NOAA method)
    float lat = s->latitude * DEG2RAD;

    // Clamp latitude to avoid edge cases at poles
    lat = Clampf(lat, -89.0f * DEG2RAD, 89.0f * DEG2RAD);

    // Day of year (approximate)
    static const int days_before_month[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int mi = s->month < 1 ? 0 : (s->month > 12 ? 11 : s->month - 1);
    int doy = days_before_month[mi] + s->day;
    doy = (doy < 1) ? 1 : (doy > 365) ? 365 : doy;

    // Fractional year (gamma) for equation of time and declination
    float gamma = 2.0f * PI / 365.0f * (doy - 1);

    // Equation of time (in minutes) - accounts for Earth's elliptical orbit
    float eqtime = 229.18f * (0.000075f + 0.001868f * cosf(gamma) - 0.032077f * sinf(gamma) -
                              0.014615f * cosf(2 * gamma) - 0.040849f * sinf(2 * gamma));

    // Solar declination (in radians)
    float decl = 0.006918f - 0.399912f * cosf(gamma) + 0.070257f * sinf(gamma) - 0.006758f * cosf(2 * gamma) +
                 0.000907f * sinf(2 * gamma) - 0.002697f * cosf(3 * gamma) + 0.00148f * sinf(3 * gamma);

    // Calculate timezone offset from longitude (approximate standard timezone)
    // Each 15 degrees of longitude = 1 hour timezone difference
    // This assumes standard time (not daylight saving)
    float timezone_offset = (s->tz_hours > -50.0f) ? s->tz_hours : roundf(s->longitude / 15.0f); // hours from UTC

    // Convert local clock time to solar time
    // Solar time = clock time + 4*(longitude - timezone*15) + equation_of_time
    // The 4 is because Earth rotates 1 degree every 4 minutes
    float longitude_correction = 4.0f * (s->longitude - timezone_offset * 15.0f); // minutes
    float solar_time_minutes = s->hour * 60.0f + longitude_correction + eqtime;

    // Hour angle: solar noon is 0 degrees, morning is negative, afternoon is positive
    // At solar noon (12:00 solar time), hour angle = 0
    float ha = (solar_time_minutes / 4.0f) - 180.0f; // degrees
    float ha_rad = ha * DEG2RAD;

    // Solar zenith angle calculation
    float cos_zen = sinf(lat) * sinf(decl) + cosf(lat) * cosf(decl) * cosf(ha_rad);
    cos_zen = Clampf(cos_zen, -1.0f, 1.0f);

    float zenith = acosf(cos_zen);
    float altitude = 90.0f - zenith * RAD2DEG;

    // Azimuth calculation
    float sin_zen = sinf(zenith);
    float azimuth = 0.0f;

    if (fabsf(sin_zen) > 0.001f) {
        float cos_az = (sinf(decl) - sinf(lat) * cos_zen) / (cosf(lat) * sin_zen);
        cos_az = Clampf(cos_az, -1.0f, 1.0f);
        azimuth = acosf(cos_az) * RAD2DEG;
        if (ha > 0)
            azimuth = 360.0f - azimuth;
    } else {
        azimuth = 180.0f;
    }

    if (out_alt)
        *out_alt = altitude;
    if (out_az)
        *out_az = azimuth;

    // Return direction vector toward the sun
    // If sun is below horizon, return downward vector
    if (altitude <= 0) {
        return (Vector3) {0, -1, 0};
    }

    float alt_rad = altitude * DEG2RAD;
    float az_rad = azimuth * DEG2RAD;

    Vector3 dir = {cosf(alt_rad) * sinf(az_rad), sinf(alt_rad), -cosf(alt_rad) * cosf(az_rad)};

    // Rotate the compass-frame sun into the car frame (mesh nose = -Z, so
    // heading is where the nose points: 0 N, 90 E, 180 S). Same rotation the
    // time sim applies per heading sample; its full-circle average is unchanged.
    float h = s->heading * DEG2RAD;
    if (h != 0) {
        dir = (Vector3) {dir.x * cosf(-h) - dir.z * sinf(-h), dir.y, dir.x * sinf(-h) + dir.z * cosf(-h)};
    }

    return Vector3Normalize(dir);
}
bool CheckCellShading(AppState *app, SolarCell *cell, Vector3 sun_dir) {
    if (!app->mesh_loaded)
        return false;

    // Get world coordinates
    Vector3 worldPos = CellGetWorldPosition(app, cell);
    Vector3 worldNormal = CellGetWorldNormal(app, cell);

    // Ray from cell toward sun
    Ray ray;
    ray.position = Vector3Add(worldPos, Vector3Scale(worldNormal, 0.01f));
    ray.direction = sun_dir;

    // Check collision with mesh (distance filter rejects grazing self-hits,
    // matching the time sim and route sim)
    RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);

    return hit.hit && hit.distance > 0.02f;
}

float CalculateCellPower(AppState *app, SolarCell *cell, Vector3 sun_dir, CellPreset *preset, float irradiance) {
    if (cell->is_shaded)
        return 0.0f;

    // Get world normal for angle calculation
    Vector3 worldNormal = CellGetWorldNormal(app, cell);

    // Cosine of angle between normal and sun
    float cosAngle = Vector3DotProduct(worldNormal, sun_dir);
    cosAngle = fmaxf(0.0f, cosAngle);

    // Power calculation
    float area = preset->width * preset->height;
    float power = irradiance * area * cosAngle * preset->efficiency;

    return power;
}

void RunStaticSimulation(AppState *app) {
    if (app->cell_count == 0) {
        SetStatus(app, "No cells to simulate");
        return;
    }

    CellPreset *preset = &app->cell;

    // Calculate sun position
    app->sim_results.sun_direction =
            CalculateSunDirection(&app->sim_settings, &app->sim_results.sun_altitude, &app->sim_results.sun_azimuth);

    app->sim_results.is_daytime = (app->sim_results.sun_altitude > 0);

    // Reset results
    app->sim_results.total_power = 0;
    app->sim_results.net_power = 0;
    app->sim_results.wire_loss_w = 0;
    app->sim_results.shaded_count = 0;

    // Reset string data
    for (int s = 0; s < app->string_count; s++) {
        app->strings[s].total_power = 0;
        app->strings[s].string_current = 0;
        app->strings[s].string_voltage = 0;
        app->strings[s].bypassed_count = 0;
        app->strings[s].power_ideal = 0;
    }

    // First pass: Calculate each cell's conditions (shading, current, etc)
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *cell = &app->cells[i];
        cell->is_bypassed = false;

        if (!app->sim_results.is_daytime) {
            cell->is_shaded = true;
            cell->power_output = 0;
            cell->current_output = 0;
            cell->voltage_output = 0;
        } else {
            cell->is_shaded = CheckCellShading(app, cell, app->sim_results.sun_direction);

            Vector3 worldNormal = CellGetWorldNormal(app, cell);
            float cosAngle = Vector3DotProduct(worldNormal, app->sim_results.sun_direction);
            cosAngle = fmaxf(0.0f, cosAngle);

            if (cell->is_shaded || cosAngle <= 0) {
                cell->current_output = 0;
                cell->voltage_output = 0;
                cell->power_output = 0;
            } else {
                float irradiance_ratio = (app->sim_settings.irradiance / 1000.0f) * cosAngle;
                cell->current_output = preset->isc * irradiance_ratio;
                cell->voltage_output = preset->vmp;
                cell->power_output = cell->current_output * cell->voltage_output;
            }
        }

        if (cell->is_shaded)
            app->sim_results.shaded_count++;
    }

    // String power with series constraints
    float total_string_power = 0;
    float total_unwired_power = 0;

    // Plane-of-array irradiance per cell (shaded cells keep the diffuse part)
    static float poa_by_cell[MAX_CELLS];
    for (int c = 0; c < app->cell_count; c++) {
        SolarCell *cell = &app->cells[c];
        Vector3 worldNormal = CellGetWorldNormal(app, cell);
        float cosAngle = Vector3DotProduct(worldNormal, app->sim_results.sun_direction);
        poa_by_cell[c] = ComputeCellIrradiance(app->sim_settings.irradiance, app->sim_results.sun_altitude, cosAngle,
                                               cell->is_shaded, worldNormal.y);
    }
    app->sim_results.diode_cond_w = 0;
    app->sim_results.diode_leak_w = 0;
    app->sim_results.hotspot_w = 0;
    app->sim_results.hotspot_cell_id = -1;
    app->sim_results.diode_vr_violations = 0;
    app->sim_results.diode_segments_ignored = 0;

    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count == 0) continue;

        // Physical bypass model: cell reverse branch + diode forward/leakage curves
        static BypassDetail detail;
        int cell_indices[MAX_CELLS_PER_STRING];
        StringSimResult sim_result;
        int string_cell_count = SolveStringPhysical(app, str, poa_by_cell, app->sim_settings.ambient_temp, &sim_result, &detail,
                                                    cell_indices);

        // Wiring resistance: shifts the whole string curve before the MPPT picks a point
        str->wire_res_ohm = StringWiringResistance(app, str, &str->wire_jumper_m);
        StringSim_ApplySeriesResistance(&sim_result, str->wire_res_ohm);
        str->wire_loss_w = sim_result.current * sim_result.current * str->wire_res_ohm;
        app->sim_results.wire_loss_w += str->wire_loss_w;

        str->total_power = sim_result.power_out;
        str->string_current = sim_result.current;
        str->string_voltage = sim_result.voltage;
        str->bypassed_count = sim_result.cells_bypassed;
        str->diode_loss_w = detail.diode_cond_w + detail.diode_leak_w;
        str->hotspot_w = detail.max_cell_diss_w;
        app->sim_results.diode_cond_w += detail.diode_cond_w;
        app->sim_results.diode_leak_w += detail.diode_leak_w;
        app->sim_results.diode_vr_violations += detail.vr_violations;
        app->sim_results.diode_segments_ignored += detail.segments_ignored;
        if (detail.max_cell_diss_w > app->sim_results.hotspot_w && detail.max_cell_idx >= 0) {
            app->sim_results.hotspot_w = detail.max_cell_diss_w;
            app->sim_results.hotspot_cell_id = app->cells[cell_indices[detail.max_cell_idx]].id;
        }

        // Per-string MPPT conversion into the battery (operating point re-picked
        // net of converter efficiency - can differ from the gross MPP)
        float opV = 0, opEff = 1.0f;
        str->net_power = MpptNetPower(app->sim_settings.mppt_type, app->sim_settings.battery_voltage,
                                      app->sim_settings.mppt_vin_min, &sim_result.iv_trace, &opV, NULL, &opEff);
        str->boost_ratio = (opV > 0.1f) ? app->sim_settings.battery_voltage / opV : 0;
        str->mppt_eff = opEff;

        // Per-cell state at the (gross) operating point, from the solver: a cell
        // counts as bypassed when a diode spanning it conducts; cell_v < 0 means
        // the cell is reverse biased (dissipating power).
        for (int i = 0; i < string_cell_count; i++) {
            SolarCell *cell = &app->cells[cell_indices[i]];
            cell->voltage_output = detail.cell_v[i];
            cell->power_output = detail.cell_i[i] * detail.cell_v[i];
            cell->is_bypassed = detail.cell_bypassed[i];
        }

        str->power_ideal = string_cell_count * preset->vmp * preset->imp;
        total_string_power += sim_result.power_out;
        app->sim_results.net_power += str->net_power;
    }

    // Add power from unwired cells (they contribute individually)
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].string_id < 0) {
            // Unwired cell - use simple power calculation
            app->cells[i].power_output =
                CalculateCellPower(app, &app->cells[i], app->sim_results.sun_direction, preset, app->sim_settings.irradiance);
            total_unwired_power += app->cells[i].power_output;
        }
    }

    // Total power is sum of string power and unwired cell power
    app->sim_results.total_power = total_string_power + total_unwired_power;

    app->sim_results.shaded_percentage =
            (app->cell_count > 0) ? (100.0f * app->sim_results.shaded_count / app->cell_count) : 0;

    app->sim_run = true;

    if (app->string_count > 0) {
        int total_bypassed = 0;
        for (int s = 0; s < app->string_count; s++) {
            total_bypassed += app->strings[s].bypassed_count;
        }
        if (app->sim_settings.mppt_type != MPPT_NONE) {
            SetStatus(app, "Simulation: %.1fW array, %.1fW into battery (%.1f%% shaded, %d bypassed)",
                      app->sim_results.total_power, app->sim_results.net_power, app->sim_results.shaded_percentage,
                      total_bypassed);
        } else
        SetStatus(app, "Simulation: %.1fW (%.1f%% shaded, %d bypassed)",
                  app->sim_results.total_power, app->sim_results.shaded_percentage, total_bypassed);
    } else {
        SetStatus(app, "Simulation: %.1fW total, %.1f%% shaded",
                  app->sim_results.total_power, app->sim_results.shaded_percentage);
    }
}
void RunTimeSimulationAnimated(AppState *app) {
    if (app->cell_count == 0 || !app->mesh_loaded) {
        SetStatus(app, "No cells or mesh to simulate");
        return;
    }

    CellPreset *preset = &app->cell;

    const int TIME_SAMPLES = 48;
    const int HEADING_SAMPLES = 36;
    const float START_HOUR = 6.0f;
    const float DURATION = 12.0f;
    const float dt_hours = DURATION / (float) (TIME_SAMPLES - 1);
    const float heading_step = 360.0f / HEADING_SAMPLES;

    // Accumulators - these accumulate across ALL time steps and headings
    float *cell_energy = (float *) calloc(app->cell_count, sizeof(float));
    float *string_energy = (float *) calloc(app->string_count, sizeof(float));
    if (!cell_energy)
        return;

    // Wiring resistance depends only on geometry: compute once per string
    float string_wire_r[MAX_STRINGS] = {0};
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        str->wire_res_ohm = StringWiringResistance(app, str, &str->wire_jumper_m);
        string_wire_r[s] = str->wire_res_ohm;
    }

    float total_energy = 0.0f;
    float peak_power = 0.0f;
    float diode_cond_wh = 0.0f, diode_leak_wh = 0.0f, max_hotspot = 0.0f;
    int total_samples = 0;
    int shaded_samples = 0;

    // Clear hourly data
    for (int h = 0; h < 24; h++) {
        app->time_sim_results.energy_by_hour[h] = 0;
    }

    int step = 0;
    int total_steps = TIME_SAMPLES * HEADING_SAMPLES;

    // Main simulation loop: TIME x HEADING
    for (int ti = 0; ti < TIME_SAMPLES; ti++) {
        float hour = START_HOUR + (DURATION * ti / (float) (TIME_SAMPLES - 1));

        // Calculate sun direction once per time step
        app->sim_settings.hour = hour;
        float altitude, azimuth;
        Vector3 sun_dir = CalculateSunDirection(&app->sim_settings, &altitude, &azimuth);

        // Store for visualization
        app->sim_results.sun_altitude = altitude;
        app->sim_results.sun_azimuth = azimuth;
        app->sim_results.is_daytime = (altitude > 0);

        // Skip night time
        if (altitude <= 0) {
            step += HEADING_SAMPLES;
            continue;
        }

        // Accumulator for this time step (sum across all headings, then average)
        float time_step_power_sum = 0.0f;
        float step_diode_cond = 0.0f, step_diode_leak = 0.0f; // summed over headings

        // Temporary accumulators for this time step's cell energy
        // (we average over headings, then add to total cell_energy)
        float *cell_power_this_timestep = (float *) calloc(app->cell_count, sizeof(float));

        // Inner loop: HEADING (vehicle rotation)
        for (int hi = 0; hi < HEADING_SAMPLES; hi++) {
            float heading_deg = hi * heading_step;
            float heading_rad = heading_deg * DEG2RAD;

            // Check for cancel
            PollInputEvents();
            if (WindowShouldClose() || IsKeyDown(KEY_ESCAPE)) {
                free(cell_energy);
                free(cell_power_this_timestep);
                if (string_energy)
                    free(string_energy);
                SetStatus(app, "Simulation cancelled");
                return;
            }

            // Rotate sun direction relative to vehicle heading
            Vector3 rotated_sun = {sun_dir.x * cosf(-heading_rad) - sun_dir.z * sinf(-heading_rad), sun_dir.y,
                                   sun_dir.x * sinf(-heading_rad) + sun_dir.z * cosf(-heading_rad)};

            // Set for visualization
            app->sim_results.sun_direction = rotated_sun;

            float instant_power = 0.0f;

            // First pass: determine shading and irradiance for each cell
            float *cell_irradiance_ratio = (float *)calloc(app->cell_count, sizeof(float));
            for (int c = 0; c < app->cell_count; c++) {
                SolarCell *cell = &app->cells[c];
                Vector3 pos = CellGetWorldPosition(app, cell);
                Vector3 norm = CellGetWorldNormal(app, cell);

                total_samples++;
                float facing = Vector3DotProduct(norm, rotated_sun);

                if (facing <= 0) {
                    cell->is_shaded = true;
                } else {
                    // Occlusion check
                    Ray ray = {Vector3Add(pos, Vector3Scale(norm, 0.01f)), rotated_sun};
                    RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
                    cell->is_shaded = (hit.hit && hit.distance > 0.02f);
                }
                if (cell->is_shaded)
                    shaded_samples++;

                // Shared irradiance model: shaded cells keep the diffuse component
                float poa = ComputeCellIrradiance(app->sim_settings.irradiance, altitude, facing, cell->is_shaded,
                                                  norm.y);
                cell_irradiance_ratio[c] = poa / 1000.0f;
                cell->current_output = preset->isc * cell_irradiance_ratio[c];
            }

            // Second pass: string power through the physical bypass model (same
            // electrical model as the static sim: SolveStringPhysical)
            static float poa_by_cell[MAX_CELLS];
            for (int c = 0; c < app->cell_count; c++)
                poa_by_cell[c] = cell_irradiance_ratio[c] * 1000.0f;

            for (int s = 0; s < app->string_count; s++) {
                CellString *str = &app->strings[s];
                if (str->cell_count == 0) continue;

                static BypassDetail detail;
                int cell_indices[MAX_CELLS_PER_STRING];
                StringSimResult sim_result;
                int string_cell_count = SolveStringPhysical(app, str, poa_by_cell, app->sim_settings.ambient_temp, &sim_result, &detail,
                                                    cell_indices);
                StringSim_ApplySeriesResistance(&sim_result, string_wire_r[s]);

                step_diode_cond += detail.diode_cond_w;
                step_diode_leak += detail.diode_leak_w;
                if (detail.max_cell_diss_w > max_hotspot) max_hotspot = detail.max_cell_diss_w;

                // Net of the per-string MPPT converter (consistent with static sim)
                float string_net = MpptNetPower(app->sim_settings.mppt_type, app->sim_settings.battery_voltage,
                                                app->sim_settings.mppt_vin_min, &sim_result.iv_trace, NULL, NULL, NULL);
                instant_power += string_net;

                // Per-cell power at the gross string operating point (negative = reverse biased)
                for (int i = 0; i < string_cell_count; i++) {
                    int c = cell_indices[i];
                    app->cells[c].power_output = detail.cell_i[i] * detail.cell_v[i];
                    cell_power_this_timestep[c] += app->cells[c].power_output;
                }
            }

            // Third pass: unwired cells use simple calculation
            for (int c = 0; c < app->cell_count; c++) {
                if (app->cells[c].string_id < 0 && !app->cells[c].is_shaded) {
                    float area = preset->width * preset->height;
                    // Simplified: power = POA irradiance * area * efficiency
                    float power_w = cell_irradiance_ratio[c] * 1000.0f * area * preset->efficiency;
                    instant_power += power_w;
                    app->cells[c].power_output = power_w;
                    cell_power_this_timestep[c] += power_w;
                }
            }

            free(cell_irradiance_ratio);

            // Track peak instantaneous power
            if (instant_power > peak_power) {
                peak_power = instant_power;
            }

            time_step_power_sum += instant_power;
            step++;

            // Redraw periodically
            if (hi % 3 == 0) {
                int progress = (step * 100) / total_steps;

                BeginDrawing();
                ClearBackground(BLACK);
                AppDraw(app);

                // Draw progress overlay
                int cx = app->screen_width / 2;
                int cy = app->screen_height / 2 - 200;
                DrawRectangle(0, 0, app->screen_width, app->screen_height, (Color) {0, 0, 0, 100});

                DrawRectangle(cx - 175, cy - 55, 350, 110, (Color) {30, 30, 30, 245});
                DrawRectangleLines(cx - 175, cy - 55, 350, 110, WHITE);

                DrawText("Time Sim (esc to cancel)", cx - 70, cy - 45, 20, WHITE);
                DrawText(TextFormat("Time: %.1f:00", hour), cx - 140, cy - 15, 16, LIGHTGRAY);
                DrawText(TextFormat("Heading: %.0f deg", heading_deg), cx + 20, cy - 15, 16, LIGHTGRAY);
                DrawText(TextFormat("Energy so far: %.1f Wh", total_energy), cx - 80, cy + 5, 16, YELLOW);

                // Progress bar
                int barY = cy + 30;
                DrawRectangle(cx - 150, barY, 300, 18, DARKGRAY);
                DrawRectangle(cx - 150, barY, (300 * progress) / 100, 18, GREEN);
                DrawRectangleLines(cx - 150, barY, 300, 18, WHITE);
                DrawText(TextFormat("%d%%", progress), cx - 12, barY + 2, 14, WHITE);

                EndDrawing();
            }
        }

        // Average power over all headings for this time step
        float avg_power_this_timestep = time_step_power_sum / (float) HEADING_SAMPLES;

        // Energy for this time step = average power * time duration
        float energy_this_timestep = avg_power_this_timestep * dt_hours;
        total_energy += energy_this_timestep;
        diode_cond_wh += step_diode_cond / (float) HEADING_SAMPLES * dt_hours;
        diode_leak_wh += step_diode_leak / (float) HEADING_SAMPLES * dt_hours;

        // Store in hourly bucket
        int hour_bucket = (int) hour;
        if (hour_bucket >= 0 && hour_bucket < 24) {
            app->time_sim_results.energy_by_hour[hour_bucket] += energy_this_timestep;
        }

        // Now add this time step's per-cell energy contribution
        for (int c = 0; c < app->cell_count; c++) {
            // Average power for this cell at this time step, then convert to energy
            float avg_cell_power = cell_power_this_timestep[c] / (float) HEADING_SAMPLES;
            float cell_energy_step = avg_cell_power * dt_hours;
            cell_energy[c] += cell_energy_step;

            // Add to string energy
            SolarCell *cell = &app->cells[c];
            if (cell->string_id >= 0 && string_energy) {
                for (int s = 0; s < app->string_count; s++) {
                    if (app->strings[s].id == cell->string_id) {
                        string_energy[s] += cell_energy_step;
                        break;
                    }
                }
            }
        }

        free(cell_power_this_timestep);
    }

    // Finalize results
    float daylight_hours = DURATION;

    for (int i = 0; i < app->cell_count; i++) {
        // Average power = total energy / hours
        app->cells[i].power_output = cell_energy[i] / daylight_hours;

        // Mark as shaded if got less than 30% of theoretical max
        float theoretical_max = preset->width * preset->height * preset->efficiency * app->sim_settings.irradiance *
                                daylight_hours * 0.5f;
        app->cells[i].is_shaded = (cell_energy[i] < theoretical_max * 0.3f);
    }

    for (int s = 0; s < app->string_count; s++) {
        app->strings[s].total_energy_wh = string_energy[s];
        app->strings[s].total_power = string_energy[s] / daylight_hours;
    }

    app->time_sim_results.total_energy_wh = total_energy;
    app->time_sim_results.average_power_w = total_energy / daylight_hours;
    app->time_sim_results.peak_power_w = peak_power;
    app->time_sim_results.diode_cond_wh = diode_cond_wh;
    app->time_sim_results.diode_leak_wh = diode_leak_wh;
    app->time_sim_results.max_hotspot_w = max_hotspot;
    app->time_sim_results.average_shaded_pct = (total_samples > 0) ? (100.0f * shaded_samples / total_samples) : 0.0f;

    app->sim_results.total_power = app->time_sim_results.average_power_w;
    app->sim_results.shaded_percentage = app->time_sim_results.average_shaded_pct;

    // Count shaded cells
    app->sim_results.shaded_count = 0;
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].is_shaded)
            app->sim_results.shaded_count++;
    }

    // Reset sun to noon for final view
    app->sim_settings.hour = 12.0f;
    app->sim_results.sun_direction =
            CalculateSunDirection(&app->sim_settings, &app->sim_results.sun_altitude, &app->sim_results.sun_azimuth);
    app->sim_results.is_daytime = true;

    app->sim_run = true;
    app->time_sim_run = true;

    free(cell_energy);
    if (string_energy)
        free(string_energy);

    SetStatus(app, "Daily: %.1f Wh total, %.1f W avg, %.1f W peak", total_energy, total_energy / daylight_hours,
              peak_power);
}
//------------------------------------------------------------------------------
// Update & Draw
//------------------------------------------------------------------------------
void AppUpdate(AppState *app) {
    // Keyboard shortcuts
    // if (IsKeyPressed(KEY_ONE)) app->mode = MODE_IMPORT;
    // if (IsKeyPressed(KEY_TWO)) app->mode = MODE_CELL_PLACEMENT;
    // if (IsKeyPressed(KEY_THREE)) app->mode = MODE_WIRING;
    // if (IsKeyPressed(KEY_FOUR)) app->mode = MODE_SIMULATION;

    if (IsKeyPressed(KEY_T)) {
        CameraSetOrthographic(&app->cam, !app->cam.is_orthographic);
    }

    if (IsKeyPressed(KEY_R) && !app->gui_text_editing) {
        if (app->mode == MODE_CELL_PLACEMENT) {
            // R rotates instead of resetting the camera in placement mode:
            // selected cells rotate in place, otherwise the placement ghost toggles 0/90
            if (app->selected_count > 0) {
                for (int i = 0; i < app->cell_count; i++) {
                    if (app->selected_cells[i]) {
                        SolarCell *c = &app->cells[i];
                        c->local_tangent = Vector3RotateByAxisAngle(c->local_tangent, c->local_normal, 90 * DEG2RAD);
                        RecomputeCellLift(app, c);
                    }
                }
                SetStatus(app, "Rotated %d selected cells 90 deg", app->selected_count);
            } else {
                app->snap.place_rotation = (app->snap.place_rotation == 0) ? 90.0f : 0.0f;
                SetStatus(app, "Cell rotation: %.0f deg", app->snap.place_rotation);
            }
        } else {
            CameraReset(&app->cam, app->mesh_bounds);
        }
    }

    if (IsKeyPressed(KEY_S) && !IsKeyDown(KEY_LEFT_CONTROL)) {
        if (app->mode == MODE_SIMULATION) {
            RunStaticSimulation(app);
        }
    }

    if (IsKeyPressed(KEY_N) && app->mode == MODE_WIRING) {
        StartNewString(app);
    }

    if (IsKeyPressed(KEY_E) && app->mode == MODE_WIRING) {
        EndCurrentString(app);
    }

    if (IsKeyPressed(KEY_Z) && IsKeyDown(KEY_LEFT_CONTROL) && app->mode == MODE_WIRING) {
        UndoLastCellInString(app);
    }

    if (IsKeyPressed(KEY_ESCAPE)) {
        if (app->mode == MODE_WIRING) {
            if (app->placing_bypass_diode) {
                // Cancel bypass diode placement
                app->placing_bypass_diode = false;
                app->bypass_diode_start_cell = -1;
                SetStatus(app, "Bypass diode placement cancelled");
            } else {
                CancelCurrentString(app);
            }
        } else if (app->mode == MODE_CELL_PLACEMENT) {
            // Cancel grid origin setting mode
            if (app->snap.setting_grid_origin) {
                app->snap.setting_grid_origin = false;
                SetStatus(app, "Grid origin setting cancelled");
            }
            // Clear selection or cancel drag
            else if (app->is_drag_selecting || app->is_moving_selection) {
                app->is_drag_selecting = false;
                app->is_moving_selection = false;
            } else if (app->selected_count > 0) {
                ClearCellSelection(app);
                SetStatus(app, "Selection cleared");
            }
        }
    }

    // Cell placement mode keyboard shortcuts
    if (app->mode == MODE_CELL_PLACEMENT) {
        // Ctrl+A - Select all cells
        if (IsKeyDown(KEY_LEFT_CONTROL) && IsKeyPressed(KEY_A)) {
            SelectAllCells(app);
            SetStatus(app, "Selected all %d cells", app->selected_count);
        }

        // Delete or Backspace - Delete selected cells
        if ((IsKeyPressed(KEY_DELETE) || IsKeyPressed(KEY_BACKSPACE)) && app->selected_count > 0) {
            int count = app->selected_count;
            DeleteSelectedCells(app);
            SetStatus(app, "Deleted %d cells", count);
        }
    }

    // Auto switch camera mode based on app mode
    if (app->mode == MODE_CELL_PLACEMENT || app->mode == MODE_WIRING) {
        if (!app->cam.is_orthographic) {
            CameraSetOrthographic(&app->cam, true);
        }
    }

    // Update camera
    CameraUpdate(&app->cam, app);

    // Handle mouse picking (only when over 3D view)
    Vector2 mouse = GetMousePosition();
    if (mouse.x > app->sidebar_width && app->mesh_loaded) {

        // Cell placement mode - simple click to place/remove
        if (app->mode == MODE_CELL_PLACEMENT) {
            Ray ray = GetMouseRay(mouse, app->cam.camera);

            // Grid origin setting mode - takes priority
            if (app->snap.setting_grid_origin) {
                RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
                if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && hit.hit) {
                    Vector3 point = hit.point;
                    Vector3 normal = hit.normal;
                    bool snapped = ProjectToCenterline(app, &point, &normal);
                    bool aligned = SnapOriginToCellGrid(app, &point);
                    app->snap.grid_origin = point;
                    // Grid is always horizontal (xy-plane in Fusion / xz-plane in raylib),
                    // not tangent to the body — tangency makes Fusion import fiddly.
                    app->snap.grid_normal = (Vector3){0, 1, 0};
                    app->snap.setting_grid_origin = false;
                    app->snap.grid_configured = true;
                    if (aligned) {
                        SetStatus(app, "Grid origin aligned to existing cells at (%.2f, %.2f)", point.x, point.z);
                    } else if (app->snap.lock_to_centerline && snapped) {
                        SetStatus(app, "Grid origin set at (%.2f, %.2f, %.2f) [centerline]",
                                  point.x, point.y, point.z);
                    } else if (app->snap.lock_to_centerline) {
                        SetStatus(app, "Grid origin set at (%.2f, %.2f, %.2f) "
                                       "[centerline miss — used raw click]",
                                  point.x, point.y, point.z);
                    } else {
                        SetStatus(app, "Grid origin set at (%.2f, %.2f, %.2f)", point.x, point.y, point.z);
                    }
                }
            }
            // Left click - place or remove cell
            else if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                if (app->placing_module && app->selected_module >= 0) {
                    // Place module at clicked location
                    RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
                    if (hit.hit) {
                        PlaceModule(app, app->selected_module, hit.point, hit.normal);
                    }
                } else {
                    // Check if clicking on an existing cell
                    int cell_id = FindCellNearRay(app, ray, NULL);

                    if (cell_id >= 0) {
                        // Clicking on existing cell - remove it
                        RemoveCell(app, cell_id);
                        SetStatus(app, "Removed cell #%d", cell_id);
                    } else {
                        // Clicked on empty space - place new cell
                        RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
                        if (hit.hit) {
                            Vector3 snapPos = ApplyGridSnap(app, hit.point);
                            PlaceCellEx(app, snapPos, SnappedSurfaceNormal(app, snapPos, hit.normal), false);
                        }
                    }
                }
            }

            // Right click - also removes cell (alternative)
            if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT)) {
                int cell_id = FindCellNearRay(app, ray, NULL);
                if (cell_id >= 0) {
                    RemoveCell(app, cell_id);
                    SetStatus(app, "Removed cell #%d", cell_id);
                }
            }
        } else if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && app->mode == MODE_WIRING) {
                Ray ray = GetMouseRay(mouse, app->cam.camera);
                int cell_id = FindCellNearRay(app, ray, NULL);

                if (app->placing_bypass_diode) {
                    // Bypass diode placement mode
                    if (cell_id >= 0) {
                        if (app->bypass_diode_start_cell < 0) {
                            // First click - set start cell
                            app->bypass_diode_start_cell = cell_id;
                            SetStatus(app, "Selected start cell #%d. Click end cell.", cell_id);
                        } else {
                            // Second click - create bypass diode
                            if (cell_id != app->bypass_diode_start_cell) {
                                int diode_id = AddBypassDiode(app, app->bypass_diode_start_cell, cell_id);
                                if (diode_id >= 0) {
                                    SetStatus(app, "Added bypass diode #%d", diode_id);
                                } else {
                                    SetStatus(app, "Failed to add bypass diode");
                                }
                            }
                            app->bypass_diode_start_cell = -1; // Reset for next placement
                        }
                    }
                } else {
                    // Normal wiring - single cell click to add to string
                    if (cell_id >= 0) {
                        AddCellToString(app, cell_id);
                    }
                }
        }

        // Right-click in wiring mode ends current string
        if (app->mode == MODE_WIRING && IsMouseButtonPressed(MOUSE_BUTTON_RIGHT)) {
            EndCurrentString(app);
        }
    }
}

void DrawCell(AppState *app, SolarCell *cell) {
    CellPreset *preset = &app->cell;

    // Determine color based on visualization mode
    Color color = COLOR_CELL_UNWIRED;

    if (app->sim_run) {
        switch (app->vis_mode) {
            case VIS_MODE_CELL_FLUX:
                // Color by cell irradiance flux (red=low, green=high)
                if (cell->is_shaded) {
                    color = COLOR_CELL_SHADED;
                } else {
                    // Calculate flux as irradiance * cos(angle to sun)
                    Vector3 worldNormal = CellGetWorldNormal(app, cell);
                    float cosAngle = Vector3DotProduct(worldNormal, app->sim_results.sun_direction);
                    float ratio = Clampf(cosAngle, 0, 1);
                    color = LerpColor(RED, GREEN, ratio);
                    color.a = 230;
                }
                break;

            case VIS_MODE_CELL_CURRENT:
                // Color by cell current output (blue=low, yellow=high)
                if (cell->is_shaded) {
                    color = COLOR_CELL_SHADED;
                } else {
                    float ratio = (preset->isc > 0) ? (cell->current_output / preset->isc) : 0;
                    ratio = Clampf(ratio, 0, 1);
                    color = LerpColor(BLUE, YELLOW, ratio);
                    color.a = 230;
                }
                break;

            case VIS_MODE_SHADING:
                // Show shaded vs unshaded
                if (cell->is_shaded) {
                    color = (Color){80, 80, 80, 230}; // Dark gray for shaded
                } else {
                    color = (Color){255, 220, 100, 230}; // Yellow for sunlit
                }
                break;

            case VIS_MODE_BYPASS:
                // Highlight bypass status
                if (cell->is_bypassed) {
                    color = (Color){255, 100, 100, 230}; // Red: diode conducting, cell bypassed
                } else if (cell->is_shaded) {
                    color = (Color){255, 165, 0, 230}; // Orange: shaded but NOT bypassed - drags the string
                } else if (cell->string_id >= 0) {
                    color = (Color){100, 200, 100, 230}; // Green for active in string
                } else {
                    color = COLOR_CELL_UNWIRED;
                }
                break;

            case VIS_MODE_STRING_COLOR:
            default:
                // Color by string power production (green=max, red=no power)
                if (cell->string_id >= 0) {
                    // Find the string and calculate power ratio
                    for (int s = 0; s < app->string_count; s++) {
                        if (app->strings[s].id == cell->string_id) {
                            CellString *str = &app->strings[s];
                            // Calculate max possible string power
                            float maxStringPower = str->cell_count * preset->width * preset->height *
                                                   preset->efficiency * app->sim_settings.irradiance;
                            float ratio = (maxStringPower > 0) ? (str->total_power / maxStringPower) : 0;
                            ratio = Clampf(ratio, 0, 1);
                            color = LerpColor(RED, GREEN, ratio);
                            color.a = 230;
                            break;
                        }
                    }
                } else {
                    // Unwired cell - show individual cell power
                    float maxPower = preset->width * preset->height * preset->efficiency * app->sim_settings.irradiance;
                    float ratio = (maxPower > 0) ? (cell->power_output / maxPower) : 0;
                    ratio = Clampf(ratio, 0, 1);
                    color = LerpColor(RED, GREEN, ratio);
                    color.a = 230;
                }
                break;
        }
    } else {
        // No simulation run yet - show string colors or default
        if (cell->string_id >= 0) {
            for (int s = 0; s < app->string_count; s++) {
                if (app->strings[s].id == cell->string_id) {
                    color = app->strings[s].color;
                    break;
                }
            }
        }
    }

    // Draw cell as a quad (use world coordinates)
    Vector3 worldPos = CellGetWorldPosition(app, cell);
    Vector3 worldNormal = CellGetWorldNormal(app, cell);
    Vector3 pos = Vector3Add(worldPos, Vector3Scale(worldNormal, CellLift(cell)));

    // Get the stored tangent transformed to world space
    Vector3 right = CellGetWorldTangent(app, cell);

    // Forward is perpendicular to both normal and right
    Vector3 forward = Vector3CrossProduct(worldNormal, right);

    // Scale to cell size
    right = Vector3Scale(right, preset->width / 2);
    forward = Vector3Scale(forward, preset->height / 2);

    // Draw quad
    Vector3 p1 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), Vector3Scale(forward, -1)));
    Vector3 p2 = Vector3Add(pos, Vector3Add(right, Vector3Scale(forward, -1)));
    Vector3 p3 = Vector3Add(pos, Vector3Add(right, forward));
    Vector3 p4 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), forward));

    DrawTriangle3D(p1, p2, p3, color);
    DrawTriangle3D(p1, p3, p4, color);

    // Draw outline
    Color outline = BLACK;
    outline.a = 100;
    DrawLine3D(p1, p2, outline);
    DrawLine3D(p2, p3, outline);
    DrawLine3D(p3, p4, outline);
    DrawLine3D(p4, p1, outline);

    // Unmissable X across cells currently being bypassed (bypass vis mode)
    if (app->sim_run && app->vis_mode == VIS_MODE_BYPASS && cell->is_bypassed) {
        Color xc = (Color){160, 0, 0, 255};
        DrawLine3D(p1, p3, xc);
        DrawLine3D(p2, p4, xc);
    }
}
void DrawWiring(AppState *app) {
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count < 2)
            continue;

        // Collect positions in order
        Vector3 positions[MAX_CELLS_PER_STRING];

        for (int i = 0; i < str->cell_count; i++) {
            // Find cell by id and order
            for (int c = 0; c < app->cell_count; c++) {
                if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == i) {
                    Vector3 worldPos = CellGetWorldPosition(app, &app->cells[c]);
                    Vector3 worldNormal = CellGetWorldNormal(app, &app->cells[c]);
                    positions[i] = Vector3Add(worldPos, Vector3Scale(worldNormal, CellLift(&app->cells[c]) + 0.001f));
                    break;
                }
            }
        }

        // Draw lines (black for visibility)
        for (int i = 0; i < str->cell_count - 1; i++) {
            DrawLine3D(positions[i], positions[i + 1], BLACK);
        }

        // Terminals: string runs positive (red) -> negative (black)
        DrawSphere(positions[0], 0.01f, RED);
        DrawSphere(positions[str->cell_count - 1], 0.01f, BLACK);
    }
}

// Draw a small "+" or "-" glyph lying in the cell plane at markerPos.
static void DrawPolarityGlyph(Vector3 markerPos, Vector3 dir, Vector3 normal, bool positive, Color color) {
    float half = 0.006f; // 12mm glyph
    Vector3 a = Vector3Scale(dir, half);
    Vector3 b = Vector3Scale(Vector3Normalize(Vector3CrossProduct(normal, dir)), half);
    DrawLine3D(Vector3Subtract(markerPos, b), Vector3Add(markerPos, b), color);
    if (positive)
        DrawLine3D(Vector3Subtract(markerPos, a), Vector3Add(markerPos, a), color);
}

// Cell polarity along the electrical path: each cell's "+" edge faces the previous
// cell (toward the string's positive terminal), "-" faces the next. Adjacent cells
// therefore meet - against + , which is what makes the serpentine's straight
// interconnects and 180-degree turns physically buildable. Markers only appear when
// the camera is close so they never dominate the view.
void DrawCellPolarityMarkers(AppState *app) {
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        for (int i = 0; i < str->cell_count; i++) {
            SolarCell *cell = NULL;
            for (int c = 0; c < app->cell_count; c++) {
                if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == i) {
                    cell = &app->cells[c];
                    break;
                }
            }
            if (!cell)
                continue;

            Vector3 pos = CellGetWorldPosition(app, cell);
            if (Vector3Distance(app->cam.camera.position, pos) > 1.5f)
                continue; // only readable up close

            Vector3 normal = CellGetWorldNormal(app, cell);
            pos = Vector3Add(pos, Vector3Scale(normal, CellLift(cell) + 0.002f));
            Vector3 right = CellGetWorldTangent(app, cell);
            Vector3 forward = Vector3CrossProduct(normal, right);

            // Direction toward a neighbor, projected into the cell plane
            for (int which = 0; which < 2; which++) {
                bool positive = (which == 0);
                int nbr = positive ? i - 1 : i + 1;
                Vector3 dir;
                if (nbr >= 0 && nbr < str->cell_count) {
                    SolarCell *ncell = NULL;
                    for (int c = 0; c < app->cell_count; c++) {
                        if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == nbr) {
                            ncell = &app->cells[c];
                            break;
                        }
                    }
                    if (!ncell)
                        continue;
                    dir = Vector3Subtract(CellGetWorldPosition(app, ncell), CellGetWorldPosition(app, cell));
                } else {
                    // Terminal end: face outward, away from the lone neighbor
                    int other = positive ? i + 1 : i - 1;
                    if (other < 0 || other >= str->cell_count)
                        dir = positive ? Vector3Scale(right, -1) : right;
                    else {
                        SolarCell *ocell = NULL;
                        for (int c = 0; c < app->cell_count; c++) {
                            if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == other) {
                                ocell = &app->cells[c];
                                break;
                            }
                        }
                        if (!ocell)
                            continue;
                        dir = Vector3Subtract(CellGetWorldPosition(app, cell), CellGetWorldPosition(app, ocell));
                    }
                }
                dir = Vector3Subtract(dir, Vector3Scale(normal, Vector3DotProduct(dir, normal)));
                if (Vector3Length(dir) < 0.0001f)
                    continue;
                dir = Vector3Normalize(dir);

                // Push the glyph toward that edge of the cell
                float edge = 0.5f * (fabsf(Vector3DotProduct(dir, right)) * app->cell.width +
                                     fabsf(Vector3DotProduct(dir, forward)) * app->cell.height);
                Vector3 markerPos = Vector3Add(pos, Vector3Scale(dir, edge * 0.7f));
                DrawPolarityGlyph(markerPos, dir, normal, positive, positive ? MAROON : BLACK);
            }
        }
    }
}

// Draw selection highlights for selected cells
void DrawCellSelectionHighlights(AppState *app) {
    if (app->selected_count == 0) return;
    if (app->mode != MODE_CELL_PLACEMENT) return;

    CellPreset *preset = &app->cell;
    Color selectColor = {255, 200, 50, 255};  // Gold/orange for selection

    for (int i = 0; i < app->cell_count; i++) {
        if (!app->selected_cells[i]) continue;

        SolarCell *cell = &app->cells[i];
        Vector3 worldPos = CellGetWorldPosition(app, cell);
        Vector3 worldNormal = CellGetWorldNormal(app, cell);
        Vector3 pos = Vector3Add(worldPos, Vector3Scale(worldNormal, CellLift(cell) + 0.001f));

        Vector3 right = CellGetWorldTangent(app, cell);
        Vector3 forward = Vector3CrossProduct(worldNormal, right);

        // Make selection outline slightly larger
        float scale = 1.05f;
        right = Vector3Scale(right, preset->width / 2 * scale);
        forward = Vector3Scale(forward, preset->height / 2 * scale);

        Vector3 p1 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), Vector3Scale(forward, -1)));
        Vector3 p2 = Vector3Add(pos, Vector3Add(right, Vector3Scale(forward, -1)));
        Vector3 p3 = Vector3Add(pos, Vector3Add(right, forward));
        Vector3 p4 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), forward));

        // Draw thick selection outline (draw multiple times offset slightly)
        DrawLine3D(p1, p2, selectColor);
        DrawLine3D(p2, p3, selectColor);
        DrawLine3D(p3, p4, selectColor);
        DrawLine3D(p4, p1, selectColor);
    }
}

// Draw ghost preview of cells being moved
void DrawMovePreview(AppState *app) {
    if (!app->is_moving_selection || app->selected_count == 0) return;

    Vector2 mouse = GetMousePosition();
    Ray ray = GetMouseRay(mouse, app->cam.camera);
    RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);

    if (!hit.hit) return;

    Vector3 offset = Vector3Subtract(hit.point, app->move_start_pos);
    CellPreset *preset = &app->cell;
    Color ghostColor = {100, 255, 100, 80};  // Semi-transparent green

    for (int i = 0; i < app->cell_count; i++) {
        if (!app->selected_cells[i]) continue;

        SolarCell *cell = &app->cells[i];
        Vector3 worldPos = CellGetWorldPosition(app, cell);
        Vector3 newPos = Vector3Add(worldPos, offset);
        Vector3 worldNormal = CellGetWorldNormal(app, cell);
        Vector3 pos = Vector3Add(newPos, Vector3Scale(worldNormal, CellLift(cell) + 0.001f));

        Vector3 right = CellGetWorldTangent(app, cell);
        Vector3 forward = Vector3CrossProduct(worldNormal, right);

        right = Vector3Scale(right, preset->width / 2);
        forward = Vector3Scale(forward, preset->height / 2);

        Vector3 p1 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), Vector3Scale(forward, -1)));
        Vector3 p2 = Vector3Add(pos, Vector3Add(right, Vector3Scale(forward, -1)));
        Vector3 p3 = Vector3Add(pos, Vector3Add(right, forward));
        Vector3 p4 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), forward));

        DrawTriangle3D(p1, p2, p3, ghostColor);
        DrawTriangle3D(p1, p3, p4, ghostColor);

        // Draw outline
        Color outlineColor = {50, 200, 50, 150};
        DrawLine3D(p1, p2, outlineColor);
        DrawLine3D(p2, p3, outlineColor);
        DrawLine3D(p3, p4, outlineColor);
        DrawLine3D(p4, p1, outlineColor);
    }
}

void DrawSelectionRect(AppState *app) {
    if (!app->is_drag_selecting)
        return;

    // Get normalized rectangle bounds
    float minX = fminf(app->drag_start.x, app->drag_end.x);
    float maxX = fmaxf(app->drag_start.x, app->drag_end.x);
    float minY = fminf(app->drag_start.y, app->drag_end.y);
    float maxY = fmaxf(app->drag_start.y, app->drag_end.y);

    float width = maxX - minX;
    float height = maxY - minY;

    // Draw semi-transparent fill
    Color fillColor = {100, 150, 255, 50};
    DrawRectangle((int)minX, (int)minY, (int)width, (int)height, fillColor);

    // Draw border
    Color borderColor = {50, 100, 255, 200};
    DrawRectangleLines((int)minX, (int)minY, (int)width, (int)height, borderColor);

    // Count cells in selection for preview
    int count = 0;
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *cell = &app->cells[i];
        // In wiring mode, skip cells already in a string
        if (app->mode == MODE_WIRING && cell->string_id >= 0)
            continue;

        Vector3 worldPos = CellGetWorldPosition(app, cell);
        Vector2 screenPos = GetWorldToScreen(worldPos, app->cam.camera);

        if (screenPos.x >= minX && screenPos.x <= maxX &&
            screenPos.y >= minY && screenPos.y <= maxY) {
            count++;
        }
    }

    // Show count near cursor
    if (count > 0) {
        char countText[32];
        snprintf(countText, sizeof(countText), "%d cells", count);
        DrawText(countText, (int)app->drag_end.x + 10, (int)app->drag_end.y + 10, 16, borderColor);
    }
}

// Project a point onto the ground plane (Y=0) along the sun direction
static Vector3 ProjectToGround(Vector3 point, Vector3 sun_dir) {
    // Avoid division by zero if sun is horizontal
    if (fabsf(sun_dir.y) < 0.001f)
        return point;

    // How far along -sun_dir to reach Y=0
    float t = point.y / sun_dir.y;

    return (Vector3) {point.x - sun_dir.x * t,
                      0.001f, // Slightly above ground to avoid z-fighting
                      point.z - sun_dir.z * t};
}

void DrawMeshShadow(AppState *app) {
    if (!app->sim_run || !app->sim_results.is_daytime)
        return;
    if (!app->mesh_loaded)
        return;

    Vector3 sun_dir = app->sim_results.sun_direction;

    // Skip if sun too low (shadows too long)
    if (sun_dir.y < 0.1f)
        return;

    Mesh *mesh = &app->vehicle_mesh;
    Matrix transform = app->vehicle_model.transform;

    // Get mesh vertex data
    float *vertices = mesh->vertices;
    unsigned short *indices = mesh->indices;
    int triangleCount = mesh->triangleCount;

    Color shadowColor = (Color) {0, 0, 0, 60};

    // Draw shadow triangles on ground (sample every Nth triangle for performance)
    int step = (triangleCount > 5000) ? triangleCount / 1000 : 1;

    for (int i = 0; i < triangleCount; i += step) {
        int idx0, idx1, idx2;
        if (indices) {
            idx0 = indices[i * 3 + 0];
            idx1 = indices[i * 3 + 1];
            idx2 = indices[i * 3 + 2];
        } else {
            idx0 = i * 3 + 0;
            idx1 = i * 3 + 1;
            idx2 = i * 3 + 2;
        }

        // Get vertices and transform them
        Vector3 v0 = {vertices[idx0 * 3], vertices[idx0 * 3 + 1], vertices[idx0 * 3 + 2]};
        Vector3 v1 = {vertices[idx1 * 3], vertices[idx1 * 3 + 1], vertices[idx1 * 3 + 2]};
        Vector3 v2 = {vertices[idx2 * 3], vertices[idx2 * 3 + 1], vertices[idx2 * 3 + 2]};

        v0 = Vector3Transform(v0, transform);
        v1 = Vector3Transform(v1, transform);
        v2 = Vector3Transform(v2, transform);

        // Only project triangles that are above ground and facing somewhat upward
        Vector3 edge1 = Vector3Subtract(v1, v0);
        Vector3 edge2 = Vector3Subtract(v2, v0);
        Vector3 normal = Vector3CrossProduct(edge1, edge2);
        if (normal.y < 0)
            continue; // Skip downward-facing triangles

        // Project to ground
        Vector3 s0 = ProjectToGround(v0, sun_dir);
        Vector3 s1 = ProjectToGround(v1, sun_dir);
        Vector3 s2 = ProjectToGround(v2, sun_dir);

        // Draw shadow triangle
        DrawTriangle3D(s0, s1, s2, shadowColor);
    }
}

// Draw shadows ON the mesh itself (occluded regions shown darker)
void DrawMeshShadowsOnSurface(AppState *app) {
    if (!app->sim_run || !app->sim_results.is_daytime)
        return;
    if (!app->mesh_loaded)
        return;

    Vector3 sun_dir = app->sim_results.sun_direction;
    if (sun_dir.y < 0.05f)
        return;

    Mesh *mesh = &app->vehicle_mesh;
    Matrix transform = app->vehicle_model.transform;

    float *vertices = mesh->vertices;
    unsigned short *indices = mesh->indices;
    int triangleCount = mesh->triangleCount;

    Color shadowOnMesh = (Color) {0, 0, 50, 120}; // Dark blue tint for shadowed areas

    // Sample triangles for shadow testing (for performance)
    int step = (triangleCount > 2000) ? triangleCount / 500 : 1;

    for (int i = 0; i < triangleCount; i += step) {
        int idx0, idx1, idx2;
        if (indices) {
            idx0 = indices[i * 3 + 0];
            idx1 = indices[i * 3 + 1];
            idx2 = indices[i * 3 + 2];
        } else {
            idx0 = i * 3 + 0;
            idx1 = i * 3 + 1;
            idx2 = i * 3 + 2;
        }

        // Get vertices and transform them
        Vector3 v0 = {vertices[idx0 * 3], vertices[idx0 * 3 + 1], vertices[idx0 * 3 + 2]};
        Vector3 v1 = {vertices[idx1 * 3], vertices[idx1 * 3 + 1], vertices[idx1 * 3 + 2]};
        Vector3 v2 = {vertices[idx2 * 3], vertices[idx2 * 3 + 1], vertices[idx2 * 3 + 2]};

        v0 = Vector3Transform(v0, transform);
        v1 = Vector3Transform(v1, transform);
        v2 = Vector3Transform(v2, transform);

        // Calculate triangle normal
        Vector3 edge1 = Vector3Subtract(v1, v0);
        Vector3 edge2 = Vector3Subtract(v2, v0);
        Vector3 normal = Vector3Normalize(Vector3CrossProduct(edge1, edge2));

        // Only check triangles facing toward the sun (could receive light)
        float facingSun = Vector3DotProduct(normal, sun_dir);
        if (facingSun < 0.1f)
            continue; // Not facing sun, skip

        // Triangle center
        Vector3 center = {(v0.x + v1.x + v2.x) / 3.0f, (v0.y + v1.y + v2.y) / 3.0f, (v0.z + v1.z + v2.z) / 3.0f};

        // Offset slightly along normal to avoid self-intersection
        Vector3 rayStart = Vector3Add(center, Vector3Scale(normal, 0.005f));

        // Cast ray toward sun
        Ray ray = {rayStart, sun_dir};
        RayCollision hit = GetRayCollisionMesh(ray, *mesh, transform);

        // If ray hits something, this triangle is in shadow
        if (hit.hit && hit.distance > 0.01f) {
            // Draw shadow overlay on this triangle (slightly offset to avoid z-fighting)
            Vector3 offset = Vector3Scale(normal, 0.002f);
            Vector3 sv0 = Vector3Add(v0, offset);
            Vector3 sv1 = Vector3Add(v1, offset);
            Vector3 sv2 = Vector3Add(v2, offset);

            DrawTriangle3D(sv0, sv1, sv2, shadowOnMesh);
        }
    }
}

void DrawSunIndicator(AppState *app) {
    if (!app->sim_run || !app->sim_results.is_daytime)
        return;

    Vector3 center = {(app->mesh_bounds.min.x + app->mesh_bounds.max.x) / 2,
                      (app->mesh_bounds.min.y + app->mesh_bounds.max.y) / 2,
                      (app->mesh_bounds.min.z + app->mesh_bounds.max.z) / 2};

    float size =
            fmaxf(app->mesh_bounds.max.x - app->mesh_bounds.min.x, app->mesh_bounds.max.z - app->mesh_bounds.min.z) *
            0.5f;

    Vector3 sunPos = Vector3Add(center, Vector3Scale(app->sim_results.sun_direction, size * 2.0f));

    // Draw sun sphere
    DrawSphere(sunPos, size * 0.08f, YELLOW);

    // Draw rays from sun to mesh corners
    DrawLine3D(sunPos, center, (Color) {255, 255, 0, 150});
}

// Height bounds editor implementation in auto_layout.c

void RunGroupCellSelect(AppState *app) {
    if (app->cell_count == 0) {
        SetStatus(app, "No cells to select");
        return;
    }

    // Start a new string if needed
    if (app->active_string_id < 0) {
        StartNewString(app);
    }

    bool done = false;
    bool dragging = false;
    Vector2 dragStart = {0, 0};
    Vector2 dragEnd = {0, 0};

    int viewX = app->sidebar_width;
    int viewW = app->screen_width - app->sidebar_width;
    int viewH = app->screen_height - 30;

    SetStatus(app, "Drag to select cells. ESC/Right-click to cancel, Release to confirm.");

    while (!done && !WindowShouldClose()) {
        // Get input state (EndDrawing from previous frame already polled)
        Vector2 mouse = GetMousePosition();

        // Start drag
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && mouse.x > viewX) {
            dragging = true;
            dragStart = mouse;
            dragEnd = mouse;
        }

        // Update drag end
        if (dragging) {
            dragEnd = mouse;
        }

        // Release - add cells and exit
        if (IsMouseButtonReleased(MOUSE_BUTTON_LEFT) && dragging) {
            float dist = Vector2Distance(dragStart, dragEnd);
            if (dist > 5.0f) {
                int added = AddCellsInRectToString(app, dragStart, dragEnd);
                SetStatus(app, "Added %d cells to string #%d", added, app->active_string_id);
            }
            done = true;
        }

        // Cancel
        if (IsKeyPressed(KEY_ESCAPE) || IsMouseButtonPressed(MOUSE_BUTTON_RIGHT)) {
            done = true;
            SetStatus(app, "Group select cancelled");
        }

        // Draw frame
        BeginDrawing();
        ClearBackground(COLOR_BACKGROUND);

        // Draw 3D view
        BeginScissorMode(viewX, 0, viewW, viewH);
        BeginMode3D(app->cam.camera);

        DrawGrid(20, 0.5f);

        if (app->mesh_loaded) {
            DrawModel(app->vehicle_model, (Vector3){0, 0, 0}, 1.0f, COLOR_MESH);
        }

        // Draw cells
        for (int i = 0; i < app->cell_count; i++) {
            DrawCell(app, &app->cells[i]);
        }

        // Draw wiring
        DrawWiring(app);
        DrawBypassDiodes(app);
        DrawCellPolarityMarkers(app);

        EndMode3D();
        EndScissorMode();

        // Draw selection rectangle
        if (dragging) {
            float minX = fminf(dragStart.x, dragEnd.x);
            float maxX = fmaxf(dragStart.x, dragEnd.x);
            float minY = fminf(dragStart.y, dragEnd.y);
            float maxY = fmaxf(dragStart.y, dragEnd.y);

            DrawRectangle((int)minX, (int)minY, (int)(maxX - minX), (int)(maxY - minY),
                          (Color){100, 150, 255, 50});
            DrawRectangleLines((int)minX, (int)minY, (int)(maxX - minX), (int)(maxY - minY),
                               (Color){50, 100, 255, 200});

            // Count cells in selection
            int count = 0;
            for (int i = 0; i < app->cell_count; i++) {
                SolarCell *cell = &app->cells[i];
                if (cell->string_id >= 0) continue;

                Vector3 worldPos = CellGetWorldPosition(app, cell);
                Vector2 screenPos = GetWorldToScreen(worldPos, app->cam.camera);

                if (screenPos.x >= minX && screenPos.x <= maxX &&
                    screenPos.y >= minY && screenPos.y <= maxY) {
                    count++;
                }
            }

            if (count > 0) {
                char countText[32];
                snprintf(countText, sizeof(countText), "%d cells", count);
                DrawText(countText, (int)dragEnd.x + 10, (int)dragEnd.y + 10, 16, (Color){50, 100, 255, 200});
            }
        }

        // Draw overlay instructions
        int panelW = 280;
        int panelH = 80;
        int panelX = viewX + (viewW - panelW) / 2;
        int panelY = 20;

        DrawRectangle(panelX, panelY, panelW, panelH, (Color){40, 40, 40, 220});
        DrawRectangleLines(panelX, panelY, panelW, panelH, WHITE);
        DrawText("GROUP SELECT", panelX + 80, panelY + 12, 18, WHITE);
        DrawText("Drag to select cells", panelX + 70, panelY + 38, 14, LIGHTGRAY);
        DrawText("ESC or Right-click to cancel", panelX + 50, panelY + 56, 14, LIGHTGRAY);

        // Status bar
        DrawRectangle(0, app->screen_height - 25, app->screen_width, 25, (Color){220, 220, 220, 255});
        DrawText(app->status_msg, 10, app->screen_height - 22, 16, DARKGRAY);

        EndDrawing();
    }
}

void AppDraw(AppState *app) {
    // 3D View
    int viewX = app->sidebar_width;
    int viewW = app->screen_width - app->sidebar_width;
    int viewH = app->screen_height - 30; // Leave room for status bar

    BeginScissorMode(viewX, 0, viewW, viewH);
    BeginMode3D(app->cam.camera);

    // Draw grid
    DrawGrid(20, 0.5f);

    // Draw colored coordinate axes at origin
    float axisLength = 1.0f;
    // X axis - Red
    DrawLine3D((Vector3) {0, 0, 0}, (Vector3) {axisLength, 0, 0}, RED);
    DrawCylinderEx((Vector3) {axisLength, 0, 0}, (Vector3) {axisLength + 0.1f, 0, 0}, 0.03f, 0.0f, 8, RED);
    // Y axis - Green (UP in raylib)
    DrawLine3D((Vector3) {0, 0, 0}, (Vector3) {0, axisLength, 0}, GREEN);
    DrawCylinderEx((Vector3) {0, axisLength, 0}, (Vector3) {0, axisLength + 0.1f, 0}, 0.03f, 0.0f, 8, GREEN);
    // Z axis - Blue
    DrawLine3D((Vector3) {0, 0, 0}, (Vector3) {0, 0, axisLength}, BLUE);
    DrawCylinderEx((Vector3) {0, 0, axisLength}, (Vector3) {0, 0, axisLength + 0.1f}, 0.03f, 0.0f, 8, BLUE);

    // Draw mesh shadow on ground (before mesh so it's behind)
    // DrawMeshShadow(app);

    // Draw mesh
    if (app->mesh_loaded) {
        DrawModel(app->vehicle_model, (Vector3) {0, 0, 0}, 1.0f, COLOR_MESH);
        DrawModelWires(app->vehicle_model, (Vector3) {0, 0, 0}, 1.0f, (Color) {100, 100, 100, 50});

        // Draw shadows on the mesh surface (occluded areas)
        // DrawMeshShadowsOnSurface(app);

        // Draw auto-layout surface preview
        DrawAutoLayoutPreview(app);

        // Draw snap grid overlay
        DrawSnapGrid(app);
    }

    // Draw cells
    for (int i = 0; i < app->cell_count; i++) {
        DrawCell(app, &app->cells[i]);
    }

    // Draw wiring
    DrawWiring(app);
    DrawBypassDiodes(app);
    DrawCellPolarityMarkers(app);

    // Draw sun indicator
    DrawSunIndicator(app);

    // Draw ghost cell preview in cell placement mode (not when placing module or setting grid origin)
    if (app->mode == MODE_CELL_PLACEMENT && app->mesh_loaded && !app->placing_module &&
        !app->snap.setting_grid_origin) {
        Vector2 mouse = GetMousePosition();
        if (mouse.x > app->sidebar_width) {
            Ray ray = GetMouseRay(mouse, app->cam.camera);
            RayCollision hit = GetRayCollisionMesh(ray, app->vehicle_mesh, app->vehicle_model.transform);
            if (hit.hit && hit.normal.y > 0.1f) {  // Only on upward-facing surfaces
                CellPreset *preset = &app->cell;
                // Apply grid snap to ghost position; normal must come from the
                // snapped point, not the hover point (matches PlaceCell)
                Vector3 snapPos = ApplyGridSnap(app, hit.point);
                Vector3 snapNormal = SnappedSurfaceNormal(app, snapPos, hit.normal);

                // Tangent exactly like PlaceCell (grid + R-key rotation)
                Vector3 right = PlacementTangent(app, snapNormal);
                Vector3 forward = Vector3CrossProduct(snapNormal, right);

                // Same concave-clearing lift the placed cell will get
                Vector3 pos = Vector3Add(snapPos,
                                         Vector3Scale(snapNormal, ComputeSurfaceLift(app, snapPos, snapNormal, right)));

                // Scale to cell size
                right = Vector3Scale(right, preset->width / 2);
                forward = Vector3Scale(forward, preset->height / 2);

                // Ghost cell corners
                Vector3 p1 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), Vector3Scale(forward, -1)));
                Vector3 p2 = Vector3Add(pos, Vector3Add(right, Vector3Scale(forward, -1)));
                Vector3 p3 = Vector3Add(pos, Vector3Add(right, forward));
                Vector3 p4 = Vector3Add(pos, Vector3Add(Vector3Scale(right, -1), forward));

                // Draw ghost cell (semi-transparent green)
                Color ghostColor = {100, 255, 100, 100};
                DrawTriangle3D(p1, p2, p3, ghostColor);
                DrawTriangle3D(p1, p3, p4, ghostColor);

                // Draw outline
                Color outlineColor = {50, 200, 50, 200};
                DrawLine3D(p1, p2, outlineColor);
                DrawLine3D(p2, p3, outlineColor);
                DrawLine3D(p3, p4, outlineColor);
                DrawLine3D(p4, p1, outlineColor);
            }
        }
    }

    EndMode3D();
    EndScissorMode();

    // Draw coordinate axes legend in bottom-right corner of 3D view
    int legendX = app->screen_width - 90;
    int legendY = viewH - 70;
    DrawRectangle(legendX - 5, legendY - 5, 85, 65, (Color) {240, 240, 240, 200});
    DrawRectangleLines(legendX - 5, legendY - 5, 85, 65, DARKGRAY);
    DrawText("Axes:", legendX, legendY, 14, DARKGRAY);
    DrawRectangle(legendX, legendY + 16, 12, 12, RED);
    DrawText("X", legendX + 16, legendY + 15, 14, DARKGRAY);
    DrawRectangle(legendX, legendY + 30, 12, 12, GREEN);
    DrawText("Y (up)", legendX + 16, legendY + 29, 14, DARKGRAY);
    DrawRectangle(legendX, legendY + 44, 12, 12, BLUE);
    DrawText("Z", legendX + 16, legendY + 43, 14, DARKGRAY);

    // Draw GUI
    DrawGUI(app);
}

//------------------------------------------------------------------------------
// Project Save / Load
//------------------------------------------------------------------------------
//
// Simple line-based plain-text format. One record per line, fields
// space-separated. Sections introduced by COUNT lines (CELLS N / STRINGS N /
// BYPASSES N) so the loader knows how many lines follow. MESH_PATH may contain
// spaces — it is the entire remainder of its line.

#define PROJECT_FILE_MAGIC "SHELLPOWER_PROJECT"
#define PROJECT_FILE_VERSION 2

// Returns the basename portion of a path (after the last / or \).
static const char *PathBasename(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *last = slash > bslash ? slash : bslash;
    return last ? last + 1 : path;
}

// Writes the directory portion (with trailing separator) of path into out.
// If path has no directory portion, out becomes empty.
static void PathDirname(const char *path, char *out, size_t out_size) {
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *last = slash > bslash ? slash : bslash;
    if (!last) {
        if (out_size > 0) out[0] = '\0';
        return;
    }
    size_t len = (size_t)(last - path) + 1;
    if (len >= out_size) len = out_size - 1;
    memcpy(out, path, len);
    out[len] = '\0';
}

bool SaveProject(AppState *app, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        SetStatus(app, "Failed to open project file for writing");
        return false;
    }

    fprintf(f, "%s %d\n", PROJECT_FILE_MAGIC, PROJECT_FILE_VERSION);

    // Embed the mesh file bytes if we have one loaded.
    if (app->mesh_loaded && app->mesh_path[0]) {
        FILE *mf = fopen(app->mesh_path, "rb");
        if (mf) {
            fseek(mf, 0, SEEK_END);
            long sz = ftell(mf);
            fseek(mf, 0, SEEK_SET);
            if (sz > 0) {
                unsigned char *buf = (unsigned char *)malloc((size_t)sz);
                if (buf) {
                    size_t r = fread(buf, 1, (size_t)sz, mf);
                    if (r == (size_t)sz) {
                        fprintf(f, "MESH_NAME %s\n", PathBasename(app->mesh_path));
                        fprintf(f, "MESH_SIZE %ld\n", sz);
                        fprintf(f, "MESH_BEGIN\n");
                        fwrite(buf, 1, (size_t)sz, f);
                        fprintf(f, "\n");
                    }
                    free(buf);
                }
            }
            fclose(mf);
        }
    }

    fprintf(f, "MESH_SCALE %.9f\n", app->mesh_scale);
    fprintf(f, "MESH_ROT %.6f %.6f %.6f\n", app->mesh_rotation.x, app->mesh_rotation.y, app->mesh_rotation.z);
    fprintf(f, "PRESET %d\n", app->selected_preset);
    fprintf(f, "CELLSPEC %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f %.6f\n", app->cell.width, app->cell.height,
            app->cell.efficiency, app->snap.cell_gap, app->cell.voc, app->cell.isc, app->cell.vmp, app->cell.imp,
            app->cell.n_ideal, app->cell.series_r, app->cell.bypass_v_drop);
    fprintf(f, "GAPV %.6f\n", app->snap.cell_gap_v);
    fprintf(f, "SIM %.6f %.6f %d %d %d %.6f %.6f\n", app->sim_settings.latitude, app->sim_settings.longitude,
            app->sim_settings.year, app->sim_settings.month, app->sim_settings.day, app->sim_settings.hour,
            app->sim_settings.irradiance);
    fprintf(f, "MPPT %d %.6f %.6f %.6f\n", app->sim_settings.mppt_type, app->sim_settings.battery_voltage,
            app->sim_settings.ambient_temp, app->sim_settings.mppt_vin_min);
    fprintf(f, "HEADING %.6f\n", app->sim_settings.heading);
    fprintf(f, "WIRING %.6f %.6f\n", app->sim_settings.wire_mohm_per_m, app->sim_settings.wire_lead_m);
    {
        RouteSimSettings *rs = &app->route_settings;
        fprintf(f, "ROUTESIM %.3f %d %d %.3f %d %.3f %.3f", rs->speed_kmh, rs->use_profile ? 1 : 0,
                rs->static_charging ? 1 : 0, rs->tilt_max_deg, rs->skip_day1_morning ? 1 : 0, rs->tz_hours,
                rs->step_min);
        for (int h = 0; h < ROUTE_PROFILE_HOURS; h++) fprintf(f, " %.3f", rs->profile_kmh[h]);
        fprintf(f, "\n");
        if (app->route_path[0]) fprintf(f, "ROUTEPATH %s\n", app->route_path);
        if (app->route_log_path[0]) fprintf(f, "ROUTELOG %d %s\n", rs->use_log ? 1 : 0, app->route_log_path);
        fprintf(f, "ROUTEMODE %d %d %.1f\n", rs->use_log ? 1 : 0, rs->use_weather ? 1 : 0, rs->step_min);
        fprintf(f, "DIODEOPT2 %d %.3f\n", app->diode_opt.max_diodes, app->diode_opt.min_gain_wh);
    }
    fprintf(f, "DIODEMODEL %d %.6f %.6f %.6f %.6f\n", app->sim_settings.diode_model, app->sim_settings.rev_rsh,
            app->sim_settings.rev_vbr, app->sim_settings.rev_a, app->sim_settings.rev_m);
    fprintf(f, "NEXT %d %d %d\n", app->next_cell_id, app->next_string_id, app->next_bypass_diode_id);

    fprintf(f, "CELLS %d\n", app->cell_count);
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *c = &app->cells[i];
        fprintf(f, "CELL %d %.9f %.9f %.9f %.9f %.9f %.9f %.9f %.9f %.9f %d %d %d\n", c->id, c->local_position.x,
                c->local_position.y, c->local_position.z, c->local_tangent.x, c->local_tangent.y, c->local_tangent.z,
                c->local_normal.x, c->local_normal.y, c->local_normal.z, c->string_id, c->order_in_string,
                c->has_bypass_diode ? 1 : 0);
    }

    fprintf(f, "STRINGS %d\n", app->string_count);
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        fprintf(f, "STRING %d %d %d %d %d", str->id, str->color.r, str->color.g, str->color.b, str->cell_count);
        for (int k = 0; k < str->cell_count; k++) {
            fprintf(f, " %d", str->cell_ids[k]);
        }
        fprintf(f, "\n");
    }

    fprintf(f, "BYPASSES %d\n", app->bypass_diode_count);
    for (int b = 0; b < app->bypass_diode_count; b++) {
        BypassDiode *d = &app->bypass_diodes[b];
        fprintf(f, "BYPASS %d %d %d %d\n", d->id, d->string_id, d->start_cell_id, d->end_cell_id);
    }

    fprintf(f, "END\n");
    fclose(f);
    SetStatus(app, "Saved project: %s", path);
    return true;
}

bool LoadProject(AppState *app, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        SetStatus(app, "Failed to open project file");
        return false;
    }

    char line[1024];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        SetStatus(app, "Project file is empty");
        return false;
    }
    int version = 0;
    if (sscanf(line, "SHELLPOWER_PROJECT %d", &version) != 1 || version != PROJECT_FILE_VERSION) {
        fclose(f);
        SetStatus(app, "Unsupported project file format (need v%d)", PROJECT_FILE_VERSION);
        return false;
    }

    // Reset existing state. Don't unload mesh yet — we'll reload from the bundled bytes.
    app->cell_count = 0;
    app->string_count = 0;
    app->bypass_diode_count = 0;
    app->active_string_id = -1;
    app->placing_bypass_diode = false;
    app->bypass_diode_start_cell = -1;
    // Files written before the WIRING line existed load with wiring resistance off
    app->sim_settings.wire_mohm_per_m = 0.0f;
    app->sim_settings.wire_lead_m = 0.0f;
    // ...before ROUTESIM with route defaults and the built-in route
    RouteSimDefaults(&app->route_settings);
    LoadRouteCSV(app, NULL);
    LoadRouteLogCSV(app, NULL);
    app->diode_opt.max_diodes = MAX_BYPASS_DIODES;
    app->diode_opt.min_gain_wh = 0.5f;
    // ...and before DIODEMODEL with the default diode / reverse-bias placeholders
    app->sim_settings.diode_model = 1;
    app->sim_settings.rev_rsh = 20.0f;
    app->sim_settings.rev_vbr = 15.0f;
    app->sim_settings.rev_a = 0.1f;
    app->sim_settings.rev_m = 3.0f;

    char loaded_mesh_path[MAX_PATH_LENGTH] = {0};
    char mesh_name[MAX_PATH_LENGTH] = {0};
    long mesh_size = 0;
    bool ok = true;

    while (fgets(line, sizeof(line), f)) {
        // Strip trailing newline
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) continue;

        if (strncmp(line, "END", 3) == 0) {
            break;
        } else if (strncmp(line, "MESH_NAME ", 10) == 0) {
            strncpy(mesh_name, line + 10, MAX_PATH_LENGTH - 1);
            mesh_name[MAX_PATH_LENGTH - 1] = '\0';
        } else if (strncmp(line, "MESH_SIZE ", 10) == 0) {
            sscanf(line + 10, "%ld", &mesh_size);
        } else if (strncmp(line, "MESH_BEGIN", 10) == 0) {
            // Extract bundled mesh bytes to a sibling file next to the .shp
            // so LoadVehicleMesh can open it as a regular file.
            char dir[MAX_PATH_LENGTH] = {0};
            PathDirname(path, dir, sizeof(dir));
            const char *basename = mesh_name[0] ? mesh_name : "bundled_mesh.obj";
            int written = snprintf(loaded_mesh_path, sizeof(loaded_mesh_path), "%s%s", dir, basename);
            if (written <= 0 || written >= (int)sizeof(loaded_mesh_path) || mesh_size <= 0) {
                ok = false;
                fseek(f, mesh_size > 0 ? mesh_size : 0, SEEK_CUR);
            } else {
                FILE *mf = fopen(loaded_mesh_path, "wb");
                unsigned char buf[8192];
                long remaining = mesh_size;
                while (remaining > 0) {
                    size_t want = remaining > (long)sizeof(buf) ? sizeof(buf) : (size_t)remaining;
                    size_t got = fread(buf, 1, want, f);
                    if (got == 0) { ok = false; break; }
                    if (mf) fwrite(buf, 1, got, mf);
                    remaining -= got;
                }
                if (mf) fclose(mf);
                else { ok = false; loaded_mesh_path[0] = '\0'; }
                // Consume trailing newline after the binary block
                int ch = fgetc(f);
                if (ch != '\n' && ch != EOF) ungetc(ch, f);
            }
        } else if (strncmp(line, "MESH_SCALE ", 11) == 0) {
            sscanf(line + 11, "%f", &app->mesh_scale);
        } else if (strncmp(line, "MESH_ROT ", 9) == 0) {
            sscanf(line + 9, "%f %f %f", &app->mesh_rotation.x, &app->mesh_rotation.y, &app->mesh_rotation.z);
        } else if (strncmp(line, "PRESET ", 7) == 0) {
            sscanf(line + 7, "%d", &app->selected_preset);
            if (app->selected_preset < 0 || app->selected_preset >= CELL_PRESET_COUNT + app->user_preset_count) {
                app->selected_preset = 0;
            }
            app->cell = *GetPreset(app, app->selected_preset);
        } else if (strncmp(line, "CELLSPEC ", 9) == 0) {
            // Overrides preset defaults; older files carry fewer fields (sscanf only writes what matched)
            sscanf(line + 9, "%f %f %f %f %f %f %f %f %f %f %f", &app->cell.width, &app->cell.height,
                   &app->cell.efficiency, &app->snap.cell_gap, &app->cell.voc, &app->cell.isc, &app->cell.vmp,
                   &app->cell.imp, &app->cell.n_ideal, &app->cell.series_r, &app->cell.bypass_v_drop);
            app->snap.cell_gap_v = app->snap.cell_gap; // pre-GAPV files: one gap for both axes
        } else if (strncmp(line, "GAPV ", 5) == 0) {
            sscanf(line + 5, "%f", &app->snap.cell_gap_v);
        } else if (strncmp(line, "SIM ", 4) == 0) {
            sscanf(line + 4, "%f %f %d %d %d %f %f", &app->sim_settings.latitude, &app->sim_settings.longitude,
                   &app->sim_settings.year, &app->sim_settings.month, &app->sim_settings.day, &app->sim_settings.hour,
                   &app->sim_settings.irradiance);
        } else if (strncmp(line, "HEADING ", 8) == 0) {
            sscanf(line + 8, "%f", &app->sim_settings.heading);
        } else if (strncmp(line, "WIRING ", 7) == 0) {
            sscanf(line + 7, "%f %f", &app->sim_settings.wire_mohm_per_m, &app->sim_settings.wire_lead_m);
        } else if (strncmp(line, "ROUTESIM ", 9) == 0) {
            RouteSimSettings *rs = &app->route_settings;
            int up = 0, st = 0, sk = 0, consumed = 0;
            float old_step; // older files' 10-minute step: ignored, the hourly default (or ROUTEMODE) applies
            if (sscanf(line + 9, "%f %d %d %f %d %f %f%n", &rs->speed_kmh, &up, &st, &rs->tilt_max_deg, &sk,
                       &rs->tz_hours, &old_step, &consumed) >= 7) {
                rs->use_profile = up != 0;
                rs->static_charging = st != 0;
                rs->skip_day1_morning = sk != 0;
                const char *p = line + 9 + consumed;
                for (int h = 0; h < ROUTE_PROFILE_HOURS; h++) {
                    int n = 0;
                    if (sscanf(p, "%f%n", &rs->profile_kmh[h], &n) != 1) break;
                    p += n;
                }
            }
        } else if (strncmp(line, "ROUTELOG ", 9) == 0) {
            int use = 1, consumed = 0;
            char rp[MAX_PATH_LENGTH] = {0};
            if (sscanf(line + 9, "%d %n", &use, &consumed) >= 1) {
                strncpy(rp, line + 9 + consumed, sizeof(rp) - 1);
                rp[strcspn(rp, "\r\n")] = 0;
                if (LoadRouteLogCSV(app, rp)) app->route_settings.use_log = use != 0;
                else SetStatus(app, "Race plan not found: %s (using the built-in plan)", rp);
            }
        } else if (strncmp(line, "DIODEOPT ", 9) == 0) {
            // Older files: budget only (their 2 Wh minimum gain stopped the optimiser too early)
            sscanf(line + 9, "%d", &app->diode_opt.max_diodes);
        } else if (strncmp(line, "DIODEOPT2 ", 10) == 0) {
            sscanf(line + 10, "%d %f", &app->diode_opt.max_diodes, &app->diode_opt.min_gain_wh);
        } else if (strncmp(line, "ROUTEMODE ", 10) == 0) {
            int ul = 1, uw = 1;
            float step = app->route_settings.step_min;
            if (sscanf(line + 10, "%d %d %f", &ul, &uw, &step) >= 1) app->route_settings.use_log = ul != 0;
            app->route_settings.use_weather = uw != 0;
            if (step >= 1.0f && step <= 120.0f) app->route_settings.step_min = step;
        } else if (strncmp(line, "ROUTEPATH ", 10) == 0) {
            char rp[MAX_PATH_LENGTH] = {0};
            strncpy(rp, line + 10, sizeof(rp) - 1);
            rp[strcspn(rp, "\r\n")] = 0;
            if (!LoadRouteCSV(app, rp)) SetStatus(app, "Route file not found: %s (using built-in route)", rp);
        } else if (strncmp(line, "DIODEMODEL ", 11) == 0) {
            sscanf(line + 11, "%d %f %f %f %f", &app->sim_settings.diode_model, &app->sim_settings.rev_rsh,
                   &app->sim_settings.rev_vbr, &app->sim_settings.rev_a, &app->sim_settings.rev_m);
            if (app->sim_settings.diode_model < 0 || app->sim_settings.diode_model >= DIODE_MODEL_COUNT)
                app->sim_settings.diode_model = 1;
        } else if (strncmp(line, "MPPT ", 5) == 0) {
            sscanf(line + 5, "%d %f %f %f", &app->sim_settings.mppt_type, &app->sim_settings.battery_voltage,
                   &app->sim_settings.ambient_temp, &app->sim_settings.mppt_vin_min);
            if (app->sim_settings.mppt_type < 0 || app->sim_settings.mppt_type > MPPT_TPEE)
                app->sim_settings.mppt_type = MPPT_NONE;
        } else if (strncmp(line, "NEXT ", 5) == 0) {
            sscanf(line + 5, "%d %d %d", &app->next_cell_id, &app->next_string_id, &app->next_bypass_diode_id);
        } else if (strncmp(line, "CELLS ", 6) == 0) {
            int n = 0;
            sscanf(line + 6, "%d", &n);
            for (int i = 0; i < n; i++) {
                if (!fgets(line, sizeof(line), f)) { ok = false; break; }
                if (app->cell_count >= MAX_CELLS) continue;
                SolarCell *c = &app->cells[app->cell_count];
                int has_bypass = 0;
                int parsed = sscanf(line, "CELL %d %f %f %f %f %f %f %f %f %f %d %d %d", &c->id, &c->local_position.x,
                                    &c->local_position.y, &c->local_position.z, &c->local_tangent.x,
                                    &c->local_tangent.y, &c->local_tangent.z, &c->local_normal.x, &c->local_normal.y,
                                    &c->local_normal.z, &c->string_id, &c->order_in_string, &has_bypass);
                if (parsed != 13) { ok = false; continue; }
                c->has_bypass_diode = has_bypass != 0;
                c->is_shaded = false;
                c->is_bypassed = false;
                c->power_output = 0;
                c->current_output = 0;
                c->voltage_output = 0;
                app->cell_count++;
            }
        } else if (strncmp(line, "STRINGS ", 8) == 0) {
            int n = 0;
            sscanf(line + 8, "%d", &n);
            for (int i = 0; i < n; i++) {
                if (!fgets(line, sizeof(line), f)) { ok = false; break; }
                if (app->string_count >= MAX_STRINGS) continue;
                CellString *str = &app->strings[app->string_count];
                int r, g, b, cc;
                int consumed = 0;
                int parsed = sscanf(line, "STRING %d %d %d %d %d%n", &str->id, &r, &g, &b, &cc, &consumed);
                if (parsed != 5) { ok = false; continue; }
                str->color = (Color){(unsigned char)r, (unsigned char)g, (unsigned char)b, 230};
                str->cell_count = cc > MAX_CELLS_PER_STRING ? MAX_CELLS_PER_STRING : cc;
                str->total_power = 0;
                str->total_energy_wh = 0;
                str->string_current = 0;
                str->string_voltage = 0;
                str->bypassed_count = 0;
                str->power_ideal = 0;
                const char *p = line + consumed;
                for (int k = 0; k < str->cell_count; k++) {
                    int id = -1;
                    int n2 = 0;
                    if (sscanf(p, " %d%n", &id, &n2) != 1) { ok = false; break; }
                    str->cell_ids[k] = id;
                    p += n2;
                }
                app->string_count++;
            }
        } else if (strncmp(line, "BYPASSES ", 9) == 0) {
            int n = 0;
            sscanf(line + 9, "%d", &n);
            for (int i = 0; i < n; i++) {
                if (!fgets(line, sizeof(line), f)) { ok = false; break; }
                if (app->bypass_diode_count >= MAX_BYPASS_DIODES) continue;
                BypassDiode *d = &app->bypass_diodes[app->bypass_diode_count];
                int parsed = sscanf(line, "BYPASS %d %d %d %d", &d->id, &d->string_id, &d->start_cell_id,
                                    &d->end_cell_id);
                if (parsed != 4) { ok = false; continue; }
                CellPreset *preset = &app->cell;
                d->voltage_drop = preset->bypass_v_drop;
                d->is_conducting = false;
                app->bypass_diode_count++;
            }
        }
    }
    fclose(f);

    if (!ok) {
        SetStatus(app, "Project file had parse errors; loaded what I could");
    }

    // Reload mesh now that scale/rotation are restored
    if (loaded_mesh_path[0]) {
        // keep_layout: LoadVehicleMesh would otherwise clear the cells just read
        if (LoadVehicleMeshEx(app, loaded_mesh_path, true)) {
            UpdateMeshTransform(app);
        } else {
            SetStatus(app, "Project loaded but bundled mesh failed to import");
        }
    }

    // Bookkeeping: bump next-id counters past any loaded ids in case the file
    // was hand-edited or written by an older version.
    for (int i = 0; i < app->cell_count; i++) {
        if (app->cells[i].id >= app->next_cell_id) app->next_cell_id = app->cells[i].id + 1;
    }
    for (int s = 0; s < app->string_count; s++) {
        if (app->strings[s].id >= app->next_string_id) app->next_string_id = app->strings[s].id + 1;
    }
    for (int b = 0; b < app->bypass_diode_count; b++) {
        if (app->bypass_diodes[b].id >= app->next_bypass_diode_id) {
            app->next_bypass_diode_id = app->bypass_diodes[b].id + 1;
        }
    }

    // Concave-clearing lifts aren't stored in the file; recompute against the mesh
    if (app->mesh_loaded) {
        for (int i = 0; i < app->cell_count; i++) {
            RecomputeCellLift(app, &app->cells[i]);
        }
    }

    SetStatus(app, "Loaded project: %d cells, %d strings, %d bypass diodes", app->cell_count, app->string_count,
              app->bypass_diode_count);
    return true;
}

//------------------------------------------------------------------------------
// DXF Export (top-down 2D layout)
//------------------------------------------------------------------------------
//
// Writes a minimal AutoCAD R12 DXF with the cell footprints projected onto the
// world XZ plane (looking down the +Y axis). One closed POLYLINE per cell on
// layer CELLS, one LINE per string segment on layer WIRING. Output units are
// millimeters (world coordinates × 1000) so the file imports directly into
// CAD packages that default to mm. R12 (AC1009) is used for compatibility with
// strict importers like Adobe Illustrator, which rejects LWPOLYLINE entities
// (introduced in R14) inside an AC1009 file with error 2067.

static void DXFWriteHeader(FILE *f) {
    fprintf(f, "0\nSECTION\n2\nHEADER\n9\n$ACADVER\n1\nAC1009\n0\nENDSEC\n");
    fprintf(f, "0\nSECTION\n2\nTABLES\n");
    fprintf(f, "0\nTABLE\n2\nLAYER\n70\n2\n");
    fprintf(f, "0\nLAYER\n2\nCELLS\n70\n0\n62\n5\n6\nCONTINUOUS\n");   // blue
    fprintf(f, "0\nLAYER\n2\nWIRING\n70\n0\n62\n1\n6\nCONTINUOUS\n");  // red
    fprintf(f, "0\nENDTAB\n0\nENDSEC\n");
    fprintf(f, "0\nSECTION\n2\nENTITIES\n");
}

static void DXFWriteFooter(FILE *f) {
    fprintf(f, "0\nENDSEC\n0\nEOF\n");
}

bool ExportLayoutDXF(AppState *app, const char *path) {
    if (app->cell_count == 0) {
        SetStatus(app, "No cells to export");
        return false;
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        SetStatus(app, "Failed to open DXF file for writing");
        return false;
    }

    DXFWriteHeader(f);

    CellPreset *preset = &app->cell;
    const float MM = 1000.0f;  // world meters → DXF millimeters

    // Cells: one closed R12 POLYLINE each, projected to XZ plane.
    // R12 requires the POLYLINE/VERTEX/SEQEND form; LWPOLYLINE is R14+.
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *cell = &app->cells[i];
        Vector3 worldPos = CellGetWorldPosition(app, cell);
        Vector3 worldNormal = CellGetWorldNormal(app, cell);
        Vector3 right = CellGetWorldTangent(app, cell);
        Vector3 forward = Vector3CrossProduct(worldNormal, right);

        right = Vector3Scale(right, preset->width / 2);
        forward = Vector3Scale(forward, preset->height / 2);

        Vector3 corners[4] = {
            Vector3Add(worldPos, Vector3Add(Vector3Scale(right, -1), Vector3Scale(forward, -1))),
            Vector3Add(worldPos, Vector3Add(right, Vector3Scale(forward, -1))),
            Vector3Add(worldPos, Vector3Add(right, forward)),
            Vector3Add(worldPos, Vector3Add(Vector3Scale(right, -1), forward)),
        };

        // POLYLINE header: 66=1 "vertices follow", 70=1 closed.
        fprintf(f, "0\nPOLYLINE\n8\nCELLS\n66\n1\n70\n1\n"
                   "10\n0.0\n20\n0.0\n30\n0.0\n");
        for (int k = 0; k < 4; k++) {
            // DXF X = world X, DXF Y = world Z. Multiply by MM for millimeters.
            fprintf(f, "0\nVERTEX\n8\nCELLS\n10\n%.4f\n20\n%.4f\n30\n0.0\n",
                    corners[k].x * MM, corners[k].z * MM);
        }
        fprintf(f, "0\nSEQEND\n8\nCELLS\n");
    }

    // String wiring: connect cells in order_in_string sequence
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count < 2) continue;

        Vector3 prev = {0};
        bool have_prev = false;
        for (int order = 0; order < str->cell_count; order++) {
            for (int c = 0; c < app->cell_count; c++) {
                if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == order) {
                    Vector3 wp = CellGetWorldPosition(app, &app->cells[c]);
                    if (have_prev) {
                        fprintf(f, "0\nLINE\n8\nWIRING\n");
                        fprintf(f, "10\n%.4f\n20\n%.4f\n30\n0.0\n", prev.x * MM, prev.z * MM);
                        fprintf(f, "11\n%.4f\n21\n%.4f\n31\n0.0\n", wp.x * MM, wp.z * MM);
                    }
                    prev = wp;
                    have_prev = true;
                    break;
                }
            }
        }
    }

    DXFWriteFooter(f);
    fclose(f);
    SetStatus(app, "Exported %d cells to DXF (mm, top-down): %s", app->cell_count, path);
    return true;
}
