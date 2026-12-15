#include "bypass_model.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

//------------------------------------------------------------------------------
// Diode models
//------------------------------------------------------------------------------
// Values are typical, not worst case. Leakage is a power law in reverse voltage
// with an exponential temperature term, fitted to each datasheet's own points.
const DiodeModel DIODE_MODELS[] = {
    {
        .name = "Ideal (fixed Vf from cell preset)",
        .short_name = "Fixed Vf",
        .kind = DIODE_KIND_FIXED,
        .in_laminate = true,
        .vr_max = 1e9f,
        .provenance = "Constant forward drop = cell preset 'Byp Vf'; no leakage. Matches the old model's drop.",
    },
    {
        .name = "Nexperia PMEG045T100EPE (trench Schottky)",
        .short_name = "PMEG045T100EPE",
        .kind = DIODE_KIND_SPICE,
        .in_laminate = true,
        .height_mm = 0.95f,
        .vr_max = 45.0f,
        // Nexperia SPICE model (extracted wk26/2020): IS 2.4e-6, N 1, RS 0.0085, EG 0.69, XTI 2.
        // Matches datasheet typ VF within ~6 mV at 25 C (1/5/10 A) and ~20 mV at -40/125 C.
        .is = 2.4e-6f,
        .n = 1.0f,
        .rs = 0.0085f,
        .eg = 0.69f,
        .xti = 2.0f,
        // Datasheet typ IR: 11 uA @10 V, 17 @30 V, 22 @45 V (25 C); 15 mA @45 V, 125 C.
        // (The SPICE model's own leakage is ~5x low when hot, so it isn't used.)
        .leak_a_ua = 3.80f,
        .leak_b = 0.461f,
        .leak_tdouble = 10.63f,
        .provenance = "Forward: Nexperia SPICE model. Leakage: fit to datasheet typ points.",
    },
    {
        .name = "ST SPV1001N30 (smart, in-laminate)",
        .short_name = "SPV1001N30",
        .kind = DIODE_KIND_SMART,
        .in_laminate = true,
        .height_mm = 0.85f,
        .vr_max = 30.0f,
        // Datasheet average VF: 70 mV @5 A, 120 mV @10 A (25 C); 240 mV @5 A (125 C).
        // Includes the body-diode intervals (FET on 95% @25 C, 75% @125 C).
        .v0 = 0.020f,
        .r_on = 0.010f,
        .hot_scale = 3.43f,
        // IR: 1 uA @30 V (25 C), 10 uA (125 C); voltage exponent assumed 0.5.
        .leak_a_ua = 0.1826f,
        .leak_b = 0.5f,
        .leak_tdouble = 30.1f,
        .provenance = "Datasheet averages (2011 rev). Switching dynamics not modelled (Phase 3).",
    },
    {
        .name = "TI SM74611 (smart, off-laminate TO-263)",
        .short_name = "SM74611",
        .kind = DIODE_KIND_SMART,
        .in_laminate = false,
        .height_mm = 4.5f,
        .vr_max = 28.0f,
        // Datasheet: 26 mV avg @8 A (25 C); 695 mW @15 A (25 C), 1389 mW @15 A (125 C).
        .v0 = 0.0028f,
        .r_on = 0.0029f,
        .hot_scale = 2.0f,
        // IR: 0.3 uA @28 V (25 C), 3.3 uA (125 C); voltage exponent assumed 0.5.
        .leak_a_ua = 0.0567f,
        .leak_b = 0.5f,
        .leak_tdouble = 28.9f,
        .provenance = "Datasheet averages. Off-laminate wiring not included. Switching dynamics not modelled.",
    },
};
const int DIODE_MODEL_COUNT = sizeof(DIODE_MODELS) / sizeof(DIODE_MODELS[0]);

#define K_BOLTZ_EV 8.617333e-5f
#define T_NOM_K 300.15f // SPICE TNOM = 27 C

float Diode_Vf(const DiodeModel *dm, float i, float tc, float fixed_vf) {
    if (i <= 0)
        return 0;
    switch (dm->kind) {
    case DIODE_KIND_FIXED:
        return fixed_vf;
    case DIODE_KIND_SPICE: {
        // IS(T) depends only on the model and temperature: cache the last one
        static const DiodeModel *c_dm = NULL;
        static float c_tc = -1e9f, c_vt = 0, c_is = 0;
        if (dm != c_dm || tc != c_tc) {
            float T = tc + 273.15f;
            c_vt = K_BOLTZ_EV * T;
            float ratio = T / T_NOM_K;
            c_is = dm->is * powf(ratio, dm->xti / dm->n) * expf((ratio - 1.0f) * dm->eg / (dm->n * c_vt));
            c_dm = dm;
            c_tc = tc;
        }
        return dm->n * c_vt * logf(i / c_is + 1.0f) + i * dm->rs;
    }
    case DIODE_KIND_SMART: {
        float scale = 1.0f + (dm->hot_scale - 1.0f) * (tc - 25.0f) / 100.0f;
        if (scale < 0.2f)
            scale = 0.2f;
        return (dm->v0 + dm->r_on * i) * scale;
    }
    }
    return fixed_vf;
}

float Diode_LeakA(const DiodeModel *dm, float vr, float tc) {
    if (vr <= 0 || dm->leak_a_ua <= 0)
        return 0;
    return 1e-6f * dm->leak_a_ua * powf(vr, dm->leak_b) * powf(2.0f, (tc - 25.0f) / dm->leak_tdouble);
}

//------------------------------------------------------------------------------
// Cell reverse branch: table of excess current vs reverse voltage, inverted by search
//------------------------------------------------------------------------------
#define REV_TABLE_N 1024
static float g_rev_v[REV_TABLE_N], g_rev_i[REV_TABLE_N];
static CellReverseModel g_rev_cached = {-1, -1, -1, -1};

static void BuildReverseTable(const CellReverseModel *rev) {
    if (memcmp(rev, &g_rev_cached, sizeof(*rev)) == 0)
        return;
    g_rev_cached = *rev;
    float rsh = rev->rsh > 1e-3f ? rev->rsh : 1e-3f;
    float vbr = rev->vbr > 0.1f ? rev->vbr : 0.1f;
    float vmax = rev->a > 0 ? vbr * 0.9999f : vbr; // with a = 0, vbr just caps the voltage
    for (int j = 0; j < REV_TABLE_N; j++) {
        float v = vmax * (float)j / (float)(REV_TABLE_N - 1);
        float av = 1.0f;
        if (rev->a > 0)
            av += rev->a * powf(1.0f - v / vbr, -rev->m);
        g_rev_v[j] = v;
        g_rev_i[j] = v / rsh * av;
    }
}

// Reverse voltage magnitude needed to pass excess current di above Isc
static float ReverseVoltage(float di) {
    if (di <= 0)
        return 0;
    if (di >= g_rev_i[REV_TABLE_N - 1])
        return g_rev_v[REV_TABLE_N - 1];
    int lo = 0, hi = REV_TABLE_N - 1;
    while (hi - lo > 1) {
        int mid = (lo + hi) / 2;
        if (g_rev_i[mid] < di)
            lo = mid;
        else
            hi = mid;
    }
    float t = (di - g_rev_i[lo]) / (g_rev_i[hi] - g_rev_i[lo]);
    return g_rev_v[lo] + t * (g_rev_v[hi] - g_rev_v[lo]);
}

//------------------------------------------------------------------------------
// Segment solve on a shared current grid
//------------------------------------------------------------------------------
typedef struct {
    int k;    // grid size
    float di; // grid step (A)
} Grid;

static float GridInterp(const Grid *g, const float *arr, float x) {
    if (x <= 0)
        return arr[0];
    float f = x / g->di;
    int i = (int)f;
    if (i >= g->k - 1) {
        // Past the grid: extrapolate with the last slope (only ever a leakage-sized step)
        float slope = (arr[g->k - 1] - arr[g->k - 2]) / g->di;
        return arr[g->k - 1] + slope * (x - g->di * (g->k - 1));
    }
    float t = f - (float)i;
    return arr[i] + t * (arr[i + 1] - arr[i]);
}

// Voltage of one diode segment at external current I, given G = voltage of its
// contents as a function of the current through them. Reports whether the diode
// conducts, the current through the contents, and the diode's leakage (A).
static float SegmentEval(const Grid *g, const float *G, float I, const DiodeModel *dm, float fixed_vf, float tc,
                         bool *cond, float *i_contents, float *leak) {
    float gv = GridInterp(g, G, I);
    float vf_on = Diode_Vf(dm, 1e-6f, tc, fixed_vf);
    if (gv >= -vf_on) {
        float lk = Diode_LeakA(dm, gv > 0 ? gv : 0, tc);
        *cond = false;
        *leak = lk;
        *i_contents = I + lk;
        return lk > 0 ? GridInterp(g, G, I + lk) : gv;
    }
    // Conducting: split I between contents (ic) and diode (I - ic) so that
    // G(ic) = -Vf(I - ic). f(ic) = G(ic) + Vf(I - ic) falls monotonically in ic.
    float lo = 0, hi = I;
    for (int it = 0; it < 32; it++) {
        float mid = 0.5f * (lo + hi);
        float f = GridInterp(g, G, mid) + Diode_Vf(dm, I - mid, tc, fixed_vf);
        if (f > 0)
            lo = mid;
        else
            hi = mid;
    }
    float ic = 0.5f * (lo + hi);
    *cond = true;
    *leak = 0;
    *i_contents = ic;
    return -Diode_Vf(dm, I - ic, tc, fixed_vf);
}

typedef struct {
    int start, end, size, src;
} SegWork;

static int CmpSegSize(const void *a, const void *b) {
    const SegWork *x = (const SegWork *)a, *y = (const SegWork *)b;
    if (x->size != y->size)
        return x->size - y->size;
    return x->src - y->src;
}

void BypassSim_SolveString(const IVTrace *cells, const float *cell_temp, int n_cells, const DiodeSegment *segs,
                           int n_segs, const DiodeModel *dm, float fixed_vf, const CellReverseModel *rev,
                           StringSimResult *result, BypassDetail *detail) {
    memset(result, 0, sizeof(*result));
    if (detail) {
        memset(detail, 0, sizeof(*detail));
        detail->max_cell_idx = -1;
    }
    if (n_cells <= 0)
        return;
    if (n_cells > BYPASS_MAX_CELLS)
        n_cells = BYPASS_MAX_CELLS;
    if (n_segs > BYPASS_MAX_SEGMENTS)
        n_segs = BYPASS_MAX_SEGMENTS;
    if (n_segs < 0)
        n_segs = 0;

    float imax = 0;
    for (int i = 0; i < n_cells; i++)
        if (cells[i].Isc > imax)
            imax = cells[i].Isc;
    if (imax <= 0)
        return;

    Grid g = {STRING_SIM_SAMPLES, imax / (float)(STRING_SIM_SAMPLES - 1)};
    const int K = g.k;
    BuildReverseTable(rev);

    // Accept segments: valid ranges, smallest first, no partial overlaps or duplicates
    SegWork *sw = (SegWork *)malloc((n_segs > 0 ? n_segs : 1) * sizeof(SegWork));
    int ns = 0, ignored = 0;
    for (int s = 0; s < n_segs; s++) {
        int a = segs[s].start_idx, b = segs[s].end_idx;
        if (a > b) {
            int t = a;
            a = b;
            b = t;
        }
        if (a < 0 || b >= n_cells) {
            ignored++;
            continue;
        }
        sw[ns++] = (SegWork){a, b, b - a + 1, s};
    }
    qsort(sw, ns, sizeof(SegWork), CmpSegSize);
    int nacc = 0;
    for (int s = 0; s < ns; s++) {
        bool ok = true;
        for (int t = 0; t < nacc && ok; t++) {
            bool disjoint = sw[s].end < sw[t].start || sw[s].start > sw[t].end;
            bool contains = sw[s].start <= sw[t].start && sw[s].end >= sw[t].end;
            bool same = sw[s].start == sw[t].start && sw[s].end == sw[t].end;
            if (same || (!disjoint && !contains))
                ok = false;
        }
        if (ok)
            sw[nacc++] = sw[s];
        else
            ignored++;
    }

    float *Vc = (float *)malloc((size_t)n_cells * K * sizeof(float));
    float *G = (float *)malloc((size_t)(nacc > 0 ? nacc : 1) * K * sizeof(float));
    float *E = (float *)malloc((size_t)(nacc > 0 ? nacc : 1) * K * sizeof(float));
    float *seg_t = (float *)malloc((nacc > 0 ? nacc : 1) * sizeof(float));
    int owner[BYPASS_MAX_CELLS];
    if (!Vc || !G || !E || !seg_t) {
        free(sw), free(Vc), free(G), free(E), free(seg_t);
        return;
    }

    // Each cell's voltage across the grid: forward curve below Isc, reverse branch above
    for (int i = 0; i < n_cells; i++) {
        float *row = Vc + (size_t)i * K;
        for (int k = 0; k < K; k++) {
            float I = k * g.di;
            row[k] = (I < cells[i].Isc) ? IVTrace_InterpV(&cells[i], I) : -ReverseVoltage(I - cells[i].Isc);
        }
        owner[i] = -1;
    }

    // Smallest segments first: contents = loose cells + already-solved child segments
    for (int s = 0; s < nacc; s++) {
        float *Gs = G + (size_t)s * K, *Es = E + (size_t)s * K;
        float tsum = 0;
        for (int i = sw[s].start; i <= sw[s].end; i++)
            tsum += cell_temp ? cell_temp[i] : 25.0f;
        seg_t[s] = tsum / sw[s].size;

        for (int k = 0; k < K; k++)
            Gs[k] = 0;
        for (int i = sw[s].start; i <= sw[s].end;) {
            int o = owner[i];
            if (o >= 0) {
                const float *Eo = E + (size_t)o * K;
                for (int k = 0; k < K; k++)
                    Gs[k] += Eo[k];
                i = sw[o].end + 1;
            } else {
                const float *row = Vc + (size_t)i * K;
                for (int k = 0; k < K; k++)
                    Gs[k] += row[k];
                i++;
            }
        }
        for (int k = 0; k < K; k++) {
            bool cond;
            float ic, lk;
            Es[k] = SegmentEval(&g, Gs, k * g.di, dm, fixed_vf, seg_t[s], &cond, &ic, &lk);
        }
        for (int i = sw[s].start; i <= sw[s].end; i++)
            owner[i] = s;
    }

    // String voltage: top-level loose cells + top-level segments
    float *vec_i = result->iv_trace.I, *vec_v = result->iv_trace.V;
    float max_power = 0;
    int mp = 0;
    for (int k = 0; k < K; k++) {
        float v = 0;
        for (int i = 0; i < n_cells;) {
            int o = owner[i];
            if (o >= 0) {
                v += E[(size_t)o * K + k];
                i = sw[o].end + 1;
            } else {
                v += Vc[(size_t)i * K + k];
                i++;
            }
        }
        if (v < 0)
            v = 0;
        vec_i[k] = k * g.di;
        vec_v[k] = v;
        float p = vec_i[k] * v;
        if (p > max_power) {
            max_power = p;
            mp = k;
        }
    }
    result->iv_trace.n_samples = K;
    result->iv_trace.Isc = vec_i[K - 1];
    result->iv_trace.Voc = vec_v[0];
    result->iv_trace.Imp = vec_i[mp];
    result->iv_trace.Vmp = vec_v[mp];
    result->power_out = max_power;
    result->voltage = vec_v[mp];
    result->current = vec_i[mp];

    // Operating-point details: walk segments largest-first, splitting current downwards
    float cur[BYPASS_MAX_CELLS];
    bool byp[BYPASS_MAX_CELLS];
    float i_mpp = vec_i[mp];
    for (int i = 0; i < n_cells; i++) {
        cur[i] = i_mpp;
        byp[i] = false;
    }
    float cond_w = 0, leak_w = 0, max_diode = 0;
    int vr_viol = 0;
    bool seg_cond[BYPASS_MAX_SEGMENTS] = {false};
    for (int s = nacc - 1; s >= 0; s--) {
        const float *Gs = G + (size_t)s * K;
        float I_in = cur[sw[s].start];
        bool cond;
        float ic, lk;
        SegmentEval(&g, Gs, I_in, dm, fixed_vf, seg_t[s], &cond, &ic, &lk);
        if (cond) {
            float id = I_in - ic;
            float pd = Diode_Vf(dm, id, seg_t[s], fixed_vf) * id;
            cond_w += pd;
            if (pd > max_diode)
                max_diode = pd;
            for (int i = sw[s].start; i <= sw[s].end; i++)
                byp[i] = true;
        } else {
            float vseg = GridInterp(&g, Gs, I_in);
            leak_w += lk * (vseg > 0 ? vseg : 0);
        }
        for (int i = sw[s].start; i <= sw[s].end; i++)
            cur[i] = ic;
        if (Gs[0] > dm->vr_max)
            vr_viol++;
        if (sw[s].src < BYPASS_MAX_SEGMENTS)
            seg_cond[sw[s].src] = cond;
    }

    int n_byp = 0;
    float max_diss = 0;
    int max_idx = -1;
    for (int i = 0; i < n_cells; i++) {
        float v = GridInterp(&g, Vc + (size_t)i * K, cur[i]);
        if (detail) {
            detail->cell_v[i] = v;
            detail->cell_i[i] = cur[i];
            detail->cell_bypassed[i] = byp[i];
        }
        if (v < 0 && -v * cur[i] > max_diss) {
            max_diss = -v * cur[i];
            max_idx = i;
        }
        if (byp[i])
            n_byp++;
    }
    result->cells_bypassed = n_byp;
    if (detail) {
        detail->diode_cond_w = cond_w;
        detail->diode_leak_w = leak_w;
        detail->max_cell_diss_w = max_diss;
        detail->max_cell_idx = max_idx;
        detail->max_diode_w = max_diode;
        detail->vr_violations = vr_viol;
        detail->segments_ignored = ignored;
        detail->cells_bypassed = n_byp;
        memcpy(detail->seg_conducting, seg_cond, sizeof(seg_cond));
    }

    free(sw);
    free(Vc);
    free(G);
    free(E);
    free(seg_t);
}

void BypassSim_CellGrid(const IVTrace *cell, const CellReverseModel *rev, float di, int k_count, float *out_v) {
    BuildReverseTable(rev);
    for (int k = 0; k < k_count; k++) {
        float I = k * di;
        out_v[k] = (I < cell->Isc) ? IVTrace_InterpV(cell, I) : -ReverseVoltage(I - cell->Isc);
    }
}

float BypassSim_SegmentVoltage(const float *G, float di, int k_count, float I, const DiodeModel *dm, float fixed_vf,
                               float tc, float *cond_w, float *leak_w) {
    Grid g = {k_count, di};
    bool cond;
    float ic, lk;
    float v = SegmentEval(&g, G, I, dm, fixed_vf, tc, &cond, &ic, &lk);
    if (cond) {
        if (cond_w) *cond_w += Diode_Vf(dm, I - ic, tc, fixed_vf) * (I - ic);
    } else if (leak_w) {
        *leak_w += lk * (v > 0 ? v : 0);
    }
    return v;
}
