#ifndef BYPASS_MODEL_H
#define BYPASS_MODEL_H

// Physics-based bypass diode solver.
//
// Replaces the "bypass once the string current exceeds a cell's Isc" rule with a
// voltage solve: every cell has a reverse-bias branch (Bishop model), every diode
// has a current- and temperature-dependent forward drop plus reverse leakage, and
// a diode conducts only when the voltage of the cells it spans would fall below
// its own forward drop. Nested segments are supported; partially overlapping
// segments are not (the later one is ignored and counted in `segments_ignored`).

#include <stdbool.h>
#include "iv_trace.h"
#include "string_sim.h"

#define BYPASS_MAX_CELLS 500    // = MAX_CELLS_PER_STRING
#define BYPASS_MAX_SEGMENTS 600 // diodes (MAX_BYPASS_DIODES) + per-cell diodes

typedef enum {
    DIODE_KIND_FIXED = 0, // constant forward drop (the old model), no leakage
    DIODE_KIND_SPICE,     // Shockley diode + series R with SPICE temperature scaling
    DIODE_KIND_SMART,     // MOSFET "smart" bypass: average drop = (v0 + r*I) * temp scale
} DiodeKind;

typedef struct {
    const char *name;
    const char *short_name;
    DiodeKind kind;
    bool in_laminate;  // thin enough to laminate (informational)
    float height_mm;   // package height (informational)
    float vr_max;      // max reverse voltage the part may see (V)
    // SPICE forward model: I = IS(T) * (exp((V - I*RS) / (N*Vt)) - 1)
    float is, n, rs, eg, xti;
    // Smart forward model: Vf_avg = (v0 + r_on*I) * (1 + (hot_scale-1)*(T-25)/100)
    float v0, r_on, hot_scale;
    // Reverse leakage: I_uA = leak_a_ua * Vr^leak_b * 2^((T-25)/leak_tdouble)
    float leak_a_ua, leak_b, leak_tdouble;
    const char *provenance;
} DiodeModel;

extern const DiodeModel DIODE_MODELS[];
extern const int DIODE_MODEL_COUNT;

// Forward drop (V) at forward current i (A) and temperature tc (C).
// fixed_vf is used only by DIODE_KIND_FIXED.
float Diode_Vf(const DiodeModel *dm, float i, float tc, float fixed_vf);
// Reverse leakage current (A) at reverse voltage vr (V) and temperature tc (C).
float Diode_LeakA(const DiodeModel *dm, float vr, float tc);

// Bishop (1988) reverse-bias branch of a cell, used for currents above its Isc:
//   I_excess = (|V| / rsh) * (1 + a * (1 - |V|/vbr)^(-m)),  |V| < vbr
// a = 0 gives a plain shunt resistance (no avalanche).
typedef struct {
    float rsh; // shunt resistance (ohm)
    float vbr; // breakdown voltage magnitude (V, > 0)
    float a;   // avalanche fraction
    float m;   // avalanche exponent
} CellReverseModel;

typedef struct {
    int start_idx, end_idx; // inclusive cell indices in string order
} DiodeSegment;

// Per-string details at the chosen (gross) maximum power point
typedef struct {
    float diode_cond_w;    // total forward dissipation in conducting diodes (W)
    float diode_leak_w;    // total leakage loss in non-conducting diodes (W)
    float max_cell_diss_w; // largest power dissipated in one reverse-biased cell (W, >= 0)
    int max_cell_idx;      // index of that cell (-1 if none)
    float max_diode_w;     // largest single-diode dissipation (W)
    int vr_violations;     // segments whose open-circuit voltage exceeds the diode's vr_max
    int segments_ignored;  // partially overlapping segments that were skipped
    int cells_bypassed;    // cells inside conducting segments
    bool seg_conducting[BYPASS_MAX_SEGMENTS];
    float cell_v[BYPASS_MAX_CELLS]; // each cell's voltage at the MPP (negative = reverse biased)
    float cell_i[BYPASS_MAX_CELLS]; // each cell's current at the MPP
    bool cell_bypassed[BYPASS_MAX_CELLS]; // cell lies inside a conducting diode's segment
} BypassDetail;

// Solve the string I-V curve with physical bypass diodes.
//  cells/cell_temp: per-cell forward I-V traces and temperatures (C), string order
//  segs: diode segments (cell index ranges); dm/fixed_vf: diode model for all of them
//  rev: cell reverse-bias model
// Fills result (same layout as the other solvers, so MpptNetPower and
// StringSim_ApplySeriesResistance work unchanged) and, if non-NULL, detail.
// Diode temperature = mean temperature of the cells it spans (no self-heating yet).
void BypassSim_SolveString(const IVTrace *cells, const float *cell_temp, int n_cells, const DiodeSegment *segs,
                           int n_segs, const DiodeModel *dm, float fixed_vf, const CellReverseModel *rev,
                           StringSimResult *result, BypassDetail *detail);

// Building blocks for fast optimisers that re-solve many segment layouts on the
// same cell data (see diode_optimizer.c):
// One cell's voltage at grid currents k*di (k = 0..k_count-1): forward curve below
// its Isc, Bishop reverse branch above.
void BypassSim_CellGrid(const IVTrace *cell, const CellReverseModel *rev, float di, int k_count, float *out_v);
// Voltage of one diode segment at external current I, given G[k] = summed voltage of
// the cells it spans on the same grid. Adds the diode's conduction (W) and leakage
// (W) losses at that current to *cond_w / *leak_w when non-NULL.
float BypassSim_SegmentVoltage(const float *G, float di, int k_count, float I, const DiodeModel *dm, float fixed_vf,
                               float tc, float *cond_w, float *leak_w);

#endif // BYPASS_MODEL_H
