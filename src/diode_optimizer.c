// Bypass diode placement optimiser.
//
// 1. Run the route scenario once and cache every step's per-cell irradiance
//    (shading does not depend on the diodes, so the expensive ray casts happen once).
// 2. Per string, cache each step's cell voltages on a current grid as prefix sums,
//    so any segment's summed voltage is one subtraction.
// 3. Greedy: every string starts with no diodes. The best "split" of any block
//    (split a diode-less block into two diode segments, or a diode segment into
//    two) is applied repeatedly, highest race-energy gain per added diode first,
//    until the budget runs out or the gain drops below min_gain_wh. Strings are
//    coupled only through the shared budget, because each has its own MPPT.
// 4. Diode segments longer than the diode's reverse-voltage rating allows are
//    split afterwards (best position), even if that costs a little energy.
// Energies use the same physics as the route sim (bypass_model.c, wiring
// resistance, MPPT model) on a coarser current grid; the final layout is then
// re-run through the normal route sim for the reported numbers.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "simulation/bypass_model.h"

#define OPT_K 80
#define OPT_MAX_BLOCKS 160

//------------------------------------------------------------------------------
// Step cache (filled by the route sim through a sink)
//------------------------------------------------------------------------------
typedef struct {
    int n_cells, steps, cap;
    float *poa; // steps x n_cells
    float *w;   // step length (h)
} StepCache;

static float CacheSink(void *user, const float *poa, float step_h) {
    StepCache *c = (StepCache *)user;
    if (c->steps == c->cap) {
        int ncap = c->cap ? c->cap * 2 : 256;
        float *np = (float *)realloc(c->poa, (size_t)ncap * c->n_cells * sizeof(float));
        float *nw = (float *)realloc(c->w, (size_t)ncap * sizeof(float));
        if (!np || !nw) {
            if (np) c->poa = np;
            if (nw) c->w = nw;
            return 0;
        }
        c->poa = np;
        c->w = nw;
        c->cap = ncap;
    }
    memcpy(c->poa + (size_t)c->steps * c->n_cells, poa, c->n_cells * sizeof(float));
    c->w[c->steps++] = step_h;
    return 0;
}

//------------------------------------------------------------------------------
// Per-string optimisation state
//------------------------------------------------------------------------------
typedef struct {
    int a, b;     // inclusive cell range (string order)
    bool diode;   // has a bypass diode across it
    float *E;     // steps x K: block voltage vs grid current
    // best split candidate, evaluated against string version `cand_ver`
    bool cand_ok;
    int cand_p;   // split after cell index cand_p
    float cand_gain;
    int cand_ver;
} Block;

typedef struct {
    int sid;           // index into app->strings
    int n;             // cells
    int *cell;         // app->cells index per string position
    int steps;
    float *pref;       // steps x (n+1) x K prefix sums of cell voltage
    float *tpref;      // steps x (n+1) prefix sums of cell temperature
    float *di;         // steps: grid step (A)
    float *Vtot;       // steps x K: string voltage (sum of blocks)
    float wire_r;
    float energy;      // current race energy of this string (Wh)
    int version;
    Block blocks[OPT_MAX_BLOCKS];
    int nb;
} StrOpt;

typedef struct {
    AppState *app;
    const DiodeModel *dm;
    float fixed_vf;
    const float *w;
} OptCtx;

static float StepNet(const OptCtx *oc, const StrOpt *so, int t, const float *V) {
    IVTrace tr;
    tr.n_samples = OPT_K;
    float di = so->di[t], best = 0;
    int mp = 0;
    for (int k = 0; k < OPT_K; k++) {
        float I = k * di;
        float v = V[k] - I * so->wire_r;
        tr.I[k] = I;
        tr.V[k] = v > 0 ? v : 0;
        if (I * tr.V[k] > best) {
            best = I * tr.V[k];
            mp = k;
        }
    }
    tr.Voc = tr.V[0];
    tr.Isc = tr.I[OPT_K - 1];
    tr.Vmp = tr.V[mp];
    tr.Imp = tr.I[mp];
    AppState *app = oc->app;
    return MpptNetPower(app->sim_settings.mppt_type, app->sim_settings.battery_voltage, app->sim_settings.mppt_vin_min,
                        &tr, NULL, NULL, NULL);
}

static void BlockVoltage(const OptCtx *oc, const StrOpt *so, int t, int a, int b, bool diode, float *out) {
    const float *P = so->pref + (size_t)t * (so->n + 1) * OPT_K;
    float G[OPT_K];
    for (int k = 0; k < OPT_K; k++)
        G[k] = P[(size_t)(b + 1) * OPT_K + k] - P[(size_t)a * OPT_K + k];
    if (!diode) {
        memcpy(out, G, sizeof(G));
        return;
    }
    const float *T = so->tpref + (size_t)t * (so->n + 1);
    float tc = (T[b + 1] - T[a]) / (float)(b - a + 1);
    float di = so->di[t];
    for (int k = 0; k < OPT_K; k++)
        out[k] = BypassSim_SegmentVoltage(G, di, OPT_K, k * di, oc->dm, oc->fixed_vf, tc, NULL, NULL);
}

// Race energy if block j were split after position p (both halves get diodes)
static float SplitEnergy(const OptCtx *oc, const StrOpt *so, int j, int p) {
    const Block *bl = &so->blocks[j];
    float EL[OPT_K], ER[OPT_K], V[OPT_K];
    double e = 0;
    for (int t = 0; t < so->steps; t++) {
        BlockVoltage(oc, so, t, bl->a, p, true, EL);
        BlockVoltage(oc, so, t, p + 1, bl->b, true, ER);
        const float *Vt = so->Vtot + (size_t)t * OPT_K, *Eb = bl->E + (size_t)t * OPT_K;
        for (int k = 0; k < OPT_K; k++)
            V[k] = Vt[k] - Eb[k] + EL[k] + ER[k];
        e += StepNet(oc, so, t, V) * oc->w[t];
    }
    return (float)e;
}

// Best split of block j: coarse scan, then refine around the best coarse point
static void EvalCandidate(const OptCtx *oc, StrOpt *so, int j) {
    Block *bl = &so->blocks[j];
    bl->cand_ok = false;
    bl->cand_ver = so->version;
    int len = bl->b - bl->a + 1;
    if (len < 2) return;
    int stride = len > 24 ? 4 : (len > 10 ? 2 : 1);
    float best = -1e30f;
    int bp = -1;
    for (int p = bl->a; p < bl->b; p += stride) {
        float e = SplitEnergy(oc, so, j, p);
        if (e > best) {
            best = e;
            bp = p;
        }
    }
    if (stride > 1) {
        int lo = bp - stride + 1, hi = bp + stride - 1;
        if (lo < bl->a) lo = bl->a;
        if (hi > bl->b - 1) hi = bl->b - 1;
        for (int p = lo; p <= hi; p++) {
            if (p == bp) continue;
            float e = SplitEnergy(oc, so, j, p);
            if (e > best) {
                best = e;
                bp = p;
            }
        }
    }
    bl->cand_ok = bp >= 0;
    bl->cand_p = bp;
    bl->cand_gain = best - so->energy;
}

static float StringEnergy(const OptCtx *oc, StrOpt *so) {
    double e = 0;
    for (int t = 0; t < so->steps; t++)
        e += StepNet(oc, so, t, so->Vtot + (size_t)t * OPT_K) * oc->w[t];
    return (float)e;
}

static void RebuildTotals(const OptCtx *oc, StrOpt *so) {
    memset(so->Vtot, 0, (size_t)so->steps * OPT_K * sizeof(float));
    for (int j = 0; j < so->nb; j++)
        for (size_t i = 0; i < (size_t)so->steps * OPT_K; i++)
            so->Vtot[i] += so->blocks[j].E[i];
    so->energy = StringEnergy(oc, so);
}

static void FillBlock(const OptCtx *oc, StrOpt *so, Block *bl) {
    for (int t = 0; t < so->steps; t++)
        BlockVoltage(oc, so, t, bl->a, bl->b, bl->diode, bl->E + (size_t)t * OPT_K);
}

static bool ApplySplit(const OptCtx *oc, StrOpt *so, int j, int p) {
    if (so->nb >= OPT_MAX_BLOCKS) return false;
    Block old = so->blocks[j];
    Block L = {0}, R = {0};
    L.a = old.a;
    L.b = p;
    R.a = p + 1;
    R.b = old.b;
    L.diode = R.diode = true;
    L.E = old.E; // reuse the parent's buffer
    R.E = (float *)malloc((size_t)so->steps * OPT_K * sizeof(float));
    if (!R.E) return false;
    FillBlock(oc, so, &L);
    FillBlock(oc, so, &R);
    so->blocks[j] = L;
    for (int k = so->nb; k > j + 1; k--)
        so->blocks[k] = so->blocks[k - 1];
    so->blocks[j + 1] = R;
    so->nb++;
    so->version++;
    RebuildTotals(oc, so);
    return true;
}

// Energy of this string with `d` diodes evenly spaced (for comparison)
static float UniformEnergy(const OptCtx *oc, StrOpt *so, int d) {
    float *V = (float *)calloc((size_t)so->steps * OPT_K, sizeof(float));
    float E[OPT_K];
    if (!V) return 0;
    for (int s = 0; s < (d > 0 ? d : 1); s++) {
        int a = d > 0 ? (int)((long)so->n * s / d) : 0;
        int b = d > 0 ? (int)((long)so->n * (s + 1) / d) - 1 : so->n - 1;
        for (int t = 0; t < so->steps; t++) {
            BlockVoltage(oc, so, t, a, b, d > 0, E);
            for (int k = 0; k < OPT_K; k++)
                V[(size_t)t * OPT_K + k] += E[k];
        }
    }
    double e = 0;
    for (int t = 0; t < so->steps; t++)
        e += StepNet(oc, so, t, V + (size_t)t * OPT_K) * oc->w[t];
    free(V);
    return (float)e;
}

static void FreeStr(StrOpt *so) {
    free(so->cell);
    free(so->pref);
    free(so->tpref);
    free(so->di);
    free(so->Vtot);
    for (int j = 0; j < so->nb; j++)
        free(so->blocks[j].E);
}

static void Progress(AppState *app, const char *line1, const char *line2, float frac) {
    BeginDrawing();
    ClearBackground(BLACK);
    AppDraw(app);
    int cx = app->screen_width / 2, cy = app->screen_height / 2 - 200;
    DrawRectangle(cx - 210, cy - 50, 420, 100, (Color){30, 30, 30, 245});
    DrawRectangleLines(cx - 210, cy - 50, 420, 100, WHITE);
    DrawText(line1, cx - 195, cy - 40, 18, WHITE);
    DrawText(line2, cx - 195, cy - 12, 16, LIGHTGRAY);
    DrawRectangle(cx - 190, cy + 18, 380, 14, DARKGRAY);
    DrawRectangle(cx - 190, cy + 18, (int)(380 * (frac < 0 ? 0 : (frac > 1 ? 1 : frac))), 14, GREEN);
    EndDrawing();
}

static bool Cancelled(void) {
    PollInputEvents();
    return WindowShouldClose() || IsKeyDown(KEY_ESCAPE);
}

void RunDiodeOptimizer(AppState *app) {
    if (app->cell_count == 0 || !app->mesh_loaded || app->string_count == 0) {
        SetStatus(app, "Need cells, a mesh and wired strings to optimise diodes");
        return;
    }
    RouteSimSettings *rs = &app->route_settings;
    bool use_log = rs->use_log && app->route_log_count > 0;
    int dmi = app->sim_settings.diode_model;
    if (dmi < 0 || dmi >= DIODE_MODEL_COUNT) dmi = 1;
    const DiodeModel *dm = &DIODE_MODELS[dmi];
    int budget = app->diode_opt.max_diodes;
    if (budget > MAX_BYPASS_DIODES) budget = MAX_BYPASS_DIODES;
    if (budget < 0) budget = 0;

    // 1. Cache the race's per-cell irradiance
    StepCache cache = {app->cell_count, 0, 0, NULL, NULL};
    RouteSimResults dummy;
    if (!RouteSimCore(app, use_log ? false : rs->use_profile, use_log ? 0 : rs->speed_kmh, &dummy,
                      "Diode optimiser: tracing the race (esc)", true, CacheSink, &cache) ||
        cache.steps == 0) {
        free(cache.poa);
        free(cache.w);
        SetStatus(app, cache.steps == 0 ? "Diode optimiser: no daylight steps" : "Diode optimiser cancelled");
        return;
    }

    OptCtx oc = {app, dm, app->cell.bypass_v_drop, cache.w};
    CellPreset *preset = &app->cell;
    CellReverseModel rev = {app->sim_settings.rev_rsh, app->sim_settings.rev_vbr, app->sim_settings.rev_a,
                            app->sim_settings.rev_m};

    // Longest segment the diode's reverse rating allows (cold-morning Voc at 10 C)
    float voc_cold = preset->voc * (1.0f + 0.0027f * 15.0f);
    int max_seg = dm->vr_max < 1e6f ? (int)floorf(dm->vr_max / voc_cold) : 100000;
    if (max_seg < 1) max_seg = 1;

    // 2. Per-string caches
    StrOpt *so = (StrOpt *)calloc(app->string_count, sizeof(StrOpt));
    int ns = 0;
    bool oom = false;
    for (int s = 0; s < app->string_count && !oom; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count < 2) continue;
        StrOpt *o = &so[ns];
        o->sid = s;
        o->cell = (int *)malloc(str->cell_count * sizeof(int));
        int n = 0;
        for (int ord = 0; ord < str->cell_count; ord++)
            for (int c = 0; c < app->cell_count; c++)
                if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == ord) {
                    o->cell[n++] = c;
                    break;
                }
        if (n < 2) {
            free(o->cell);
            continue;
        }
        o->n = n;
        o->steps = cache.steps;
        o->wire_r = StringWiringResistance(app, str, NULL);
        o->pref = (float *)malloc((size_t)cache.steps * (n + 1) * OPT_K * sizeof(float));
        o->tpref = (float *)malloc((size_t)cache.steps * (n + 1) * sizeof(float));
        o->di = (float *)malloc(cache.steps * sizeof(float));
        o->Vtot = (float *)malloc((size_t)cache.steps * OPT_K * sizeof(float));
        o->blocks[0].E = (float *)malloc((size_t)cache.steps * OPT_K * sizeof(float));
        if (!o->pref || !o->tpref || !o->di || !o->Vtot || !o->blocks[0].E) {
            oom = true;
            FreeStr(o);
            break;
        }
        static IVTrace tr[MAX_CELLS_PER_STRING];
        float row[OPT_K];
        for (int t = 0; t < cache.steps; t++) {
            const float *poa = cache.poa + (size_t)t * app->cell_count;
            float imax = 0;
            for (int i = 0; i < n; i++) {
                float poa_i = poa[o->cell[i]];
                float tc = CellTempFromIrradiance(app->sim_settings.ambient_temp, poa_i);
                IVTrace_CreateCellTrace(&tr[i], preset->voc, preset->isc, preset->n_ideal, preset->series_r,
                                        poa_i / 1000.0f, tc);
                if (tr[i].Isc > imax) imax = tr[i].Isc;
                float *T = o->tpref + (size_t)t * (n + 1);
                if (i == 0) T[0] = 0;
                T[i + 1] = T[i] + tc;
            }
            float di = imax > 0 ? imax / (OPT_K - 1) : 1e-3f;
            o->di[t] = di;
            float *P = o->pref + (size_t)t * (n + 1) * OPT_K;
            memset(P, 0, OPT_K * sizeof(float));
            for (int i = 0; i < n; i++) {
                BypassSim_CellGrid(&tr[i], &rev, di, OPT_K, row);
                for (int k = 0; k < OPT_K; k++)
                    P[(size_t)(i + 1) * OPT_K + k] = P[(size_t)i * OPT_K + k] + row[k];
            }
        }
        o->blocks[0].a = 0;
        o->blocks[0].b = n - 1;
        o->blocks[0].diode = false;
        o->nb = 1;
        FillBlock(&oc, o, &o->blocks[0]);
        RebuildTotals(&oc, o);
        ns++;
    }
    free(cache.poa);
    if (oom) {
        for (int i = 0; i < ns; i++)
            FreeStr(&so[i]);
        free(so);
        free(cache.w);
        SetStatus(app, "Diode optimiser: out of memory (try a longer time step)");
        return;
    }

    float e0 = 0;
    for (int i = 0; i < ns; i++)
        e0 += so[i].energy;

    // 3. Greedy placement
    int total = 0;
    int curve_n[MAX_BYPASS_DIODES + 2];
    float curve_e[MAX_BYPASS_DIODES + 2];
    int nc = 0;
    curve_n[nc] = 0;
    curve_e[nc++] = e0;
    for (int i = 0; i < ns; i++) {
        Progress(app, "Diode optimiser: scoring first splits (esc)", TextFormat("string %d/%d", i + 1, ns),
                 (float)i / ns);
        EvalCandidate(&oc, &so[i], 0);
    }
    bool cancelled = false;
    while (!cancelled) {
        if (Cancelled()) {
            cancelled = true;
            break;
        }
        int bi = -1, bj = -1;
        float best = -1e30f;
        for (int i = 0; i < ns; i++)
            for (int j = 0; j < so[i].nb; j++) {
                Block *bl = &so[i].blocks[j];
                if (!bl->cand_ok) continue;
                int add = bl->diode ? 1 : 2;
                if (total + add > budget) continue;
                float g = bl->cand_gain / add;
                if (g > best) {
                    best = g;
                    bi = i;
                    bj = j;
                }
            }
        if (bi < 0 || best < app->diode_opt.min_gain_wh) {
            // Out-of-date scores can understate a split: re-score every stale block
            // before concluding nothing is worth adding.
            bool refreshed = false;
            for (int i = 0; i < ns; i++)
                for (int j = 0; j < so[i].nb; j++)
                    if (so[i].blocks[j].cand_ver != so[i].version) {
                        EvalCandidate(&oc, &so[i], j);
                        refreshed = true;
                    }
            if (refreshed) continue;
            break;
        }
        Block *bl = &so[bi].blocks[bj];
        if (bl->cand_ver != so[bi].version) { // stale: re-score against the current string, then re-pick
            EvalCandidate(&oc, &so[bi], bj);
            continue;
        }
        int add = bl->diode ? 1 : 2;
        if (!ApplySplit(&oc, &so[bi], bj, bl->cand_p)) break;
        total += add;
        float et = 0;
        for (int i = 0; i < ns; i++)
            et += so[i].energy;
        curve_n[nc] = total;
        curve_e[nc++] = et;
        EvalCandidate(&oc, &so[bi], bj);
        EvalCandidate(&oc, &so[bi], bj + 1);
        Progress(app, "Diode optimiser: placing diodes (esc)",
                 TextFormat("%d diodes, +%.0f Wh over no diodes", total, et - e0), (float)total / (budget > 0 ? budget : 1));
    }
    if (cancelled) {
        for (int i = 0; i < ns; i++)
            FreeStr(&so[i]);
        free(so);
        free(cache.w);
        SetStatus(app, "Diode optimiser cancelled (diodes unchanged)");
        return;
    }

    // 4. Reverse-voltage rating: split over-long diode segments
    int forced = 0;
    for (int i = 0; i < ns; i++) {
        for (int guard = 0; guard < OPT_MAX_BLOCKS; guard++) {
            int j = -1;
            for (int k = 0; k < so[i].nb; k++)
                if (so[i].blocks[k].diode && so[i].blocks[k].b - so[i].blocks[k].a + 1 > max_seg) {
                    j = k;
                    break;
                }
            if (j < 0) break;
            EvalCandidate(&oc, &so[i], j);
            if (!so[i].blocks[j].cand_ok || !ApplySplit(&oc, &so[i], j, so[i].blocks[j].cand_p)) break;
            total++;
            forced++;
        }
    }

    // 5. Write the layout into the project
    float e_opt = 0, e_uni = 0;
    ClearAllBypassDiodes(app);
    char *rep = app->diode_opt_report;
    size_t cap = sizeof(app->diode_opt_report);
    int len = 0;
    for (int i = 0; i < ns; i++) {
        e_opt += so[i].energy;
        int d = 0;
        for (int j = 0; j < so[i].nb; j++)
            if (so[i].blocks[j].diode) {
                AddBypassDiode(app, app->cells[so[i].cell[so[i].blocks[j].a]].id,
                               app->cells[so[i].cell[so[i].blocks[j].b]].id);
                d++;
            }
        e_uni += UniformEnergy(&oc, &so[i], d);
    }
    len += snprintf(rep + len, cap - len, "%s, %s scenario\n", dm->short_name,
                    use_log ? "race log" : (rs->use_profile ? "speed profile" : "constant speed"));
    len += snprintf(rep + len, cap - len, "Strings (optimiser model): %.0f Wh\n", e_opt);
    len += snprintf(rep + len, cap - len, " vs no diodes %+.0f Wh, vs even spacing %+.0f Wh\n", e_opt - e0,
                    e_opt - e_uni);
    len += snprintf(rep + len, cap - len, "%d diodes (max seg %d cells for %.0f V)%s\n", total, max_seg, dm->vr_max,
                    forced ? TextFormat(", %d added for Vr", forced) : "");
    // Gain curve: race energy after the greedy step that reached each diode count
    len += snprintf(rep + len, cap - len, "Gain curve (diodes: Wh):");
    int marks[] = {0, 2, 5, 10, 15, 20, 30, 40, 60, 80, 100};
    int last_printed = -1;
    for (int m = 0; m < (int)(sizeof(marks) / sizeof(marks[0])) && len < (int)cap; m++) {
        int idx = -1;
        for (int c = 0; c < nc; c++)
            if (curve_n[c] <= marks[m]) idx = c;
        if (idx < 0 || idx == last_printed) continue;
        len += snprintf(rep + len, cap - len, " %d:%.0f", curve_n[idx], curve_e[idx]);
        last_printed = idx;
    }
    if (last_printed != nc - 1 && len < (int)cap)
        len += snprintf(rep + len, cap - len, " %d:%.0f", curve_n[nc - 1], curve_e[nc - 1]);
    if (len < (int)cap) len += snprintf(rep + len, cap - len, "\n");
    for (int i = 0; i < ns && len < (int)cap; i++) {
        len += snprintf(rep + len, cap - len, "S%d (%d cells):", app->strings[so[i].sid].id, so[i].n);
        bool any = false;
        for (int j = 0; j < so[i].nb && len < (int)cap; j++)
            if (so[i].blocks[j].diode) {
                len += snprintf(rep + len, cap - len, " %d", so[i].blocks[j].b - so[i].blocks[j].a + 1);
                any = true;
            }
        if (!any && len < (int)cap) len += snprintf(rep + len, cap - len, " no diodes");
        if (len < (int)cap) len += snprintf(rep + len, cap - len, "\n");
    }

    for (int i = 0; i < ns; i++)
        FreeStr(&so[i]);
    free(so);
    free(cache.w);

    // Full-resolution numbers for the new layout
    RunRouteSimulation(app);
    SetStatus(app, "Diode optimiser: %d diodes placed, %+.0f Wh vs no diodes (Save Project to keep)", total,
              e_opt - e0);
}
