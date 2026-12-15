// Bypass diode placement optimiser.
//
// Works on the strings exactly as wired. Each string is a chain of "blocks" (runs of
// consecutive cells), each either covered by one bypass diode or not.
// 1. Run the route scenario once and cache every step's per-cell irradiance and air
//    temperature (shading does not depend on the diodes, so the ray casts happen once).
// 2. Per string, cache each step's cell voltages on a current grid as prefix sums, so
//    any run of cells' summed voltage is one subtraction.
// 3. Greedy: every string starts with no diodes. Each move adds one or two diodes:
//      - an uncovered run gets a diode over its first part, its last part, its whole
//        length, or is split into two diode segments;
//      - a diode segment is split into two.
//    The move with the highest route-energy gain per added diode is applied, again and
//    again, until no move gains energy (or gains less than diode_opt.min_gain_wh per
//    diode) or the diode budget is used up. Strings are coupled only through the shared
//    budget, because each has its own MPPT.
// 4. Diode segments longer than the diode's reverse-voltage rating allows are split.
// 5. Refinement: slide every segment boundary a few cells either way and remove any
//    diode whose losses outweigh its gain, while route energy keeps rising.
// Energies use the same physics as the route sim (bypass_model.c, wiring resistance,
// MPPT model) on a coarser current grid; the final layout is re-run through the normal
// route sim for the reported numbers.

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "simulation/bypass_model.h"

#define OPT_K 80
#define OPT_MAX_BLOCKS 200
#define OPT_EPS_WH 0.01f // gains below this are noise

//------------------------------------------------------------------------------
// Step cache (filled by the route sim through a sink)
//------------------------------------------------------------------------------
typedef struct {
    int n_cells, steps, cap;
    float *poa; // steps x n_cells
    float *amb; // air temperature per step (C)
    float *w;   // step length (h)
} StepCache;

static float CacheSink(void *user, const float *poa, float ambient_c, float step_h) {
    StepCache *c = (StepCache *)user;
    if (c->steps == c->cap) {
        int ncap = c->cap ? c->cap * 2 : 256;
        float *np = (float *)realloc(c->poa, (size_t)ncap * c->n_cells * sizeof(float));
        if (np) c->poa = np;
        float *nw = (float *)realloc(c->w, (size_t)ncap * sizeof(float));
        if (nw) c->w = nw;
        float *na = (float *)realloc(c->amb, (size_t)ncap * sizeof(float));
        if (na) c->amb = na;
        if (!np || !nw || !na) return 0;
        c->cap = ncap;
    }
    memcpy(c->poa + (size_t)c->steps * c->n_cells, poa, c->n_cells * sizeof(float));
    c->amb[c->steps] = ambient_c;
    c->w[c->steps++] = step_h;
    return 0;
}

//------------------------------------------------------------------------------
// Per-string optimisation state
//------------------------------------------------------------------------------
enum { MOVE_NONE, MOVE_SPLIT2, MOVE_PREFIX, MOVE_SUFFIX, MOVE_SPLIT1 };

typedef struct {
    int a, b;   // inclusive cell range (string order)
    bool diode; // has a bypass diode across it
    float *E;   // steps x K: block voltage vs grid current
    // best move on this block, evaluated against string version `cand_ver`
    int cand_move;
    int cand_p;
    int cand_add; // diodes the move adds
    float cand_gain;
    int cand_ver;
    bool fresh; // created by the last change: needs a score
} Block;

typedef struct {
    int sid;     // index into app->strings
    int n;       // cells
    int *cell;   // app->cells index per string position
    int steps;
    float *pref; // steps x (n+1) x K prefix sums of cell voltage
    float *tpref; // steps x (n+1) prefix sums of cell temperature
    float *di;   // steps: grid step (A)
    float *Vtot; // steps x K: string voltage (sum of blocks)
    float wire_r;
    float energy; // current race energy of this string (Wh)
    float e_none; // with no diodes
    float sun_min, sun_max; // least and most sunlit cell over the race (Wh/m2)
    int version;
    Block blocks[OPT_MAX_BLOCKS];
    int nb;
} StrOpt;

typedef struct {
    AppState *app;
    const DiodeModel *dm;
    float fixed_vf;
    const float *w;
    int max_seg;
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

// Race energy if blocks j..j+nrep-1 were replaced by up to three runs [a_i, b_i] with
// diode flags d_i (a run with b_i < a_i is skipped).
static float ReplaceEnergy(const OptCtx *oc, const StrOpt *so, int j, int nrep, const int *ra, const int *rb,
                           const bool *rd, int nr) {
    float E[OPT_K], V[OPT_K];
    double e = 0;
    for (int t = 0; t < so->steps; t++) {
        const float *Vt = so->Vtot + (size_t)t * OPT_K;
        for (int k = 0; k < OPT_K; k++)
            V[k] = Vt[k];
        for (int q = 0; q < nrep; q++) {
            const float *Eb = so->blocks[j + q].E + (size_t)t * OPT_K;
            for (int k = 0; k < OPT_K; k++)
                V[k] -= Eb[k];
        }
        for (int r = 0; r < nr; r++) {
            if (rb[r] < ra[r]) continue;
            BlockVoltage(oc, so, t, ra[r], rb[r], rd[r], E);
            for (int k = 0; k < OPT_K; k++)
                V[k] += E[k];
        }
        e += StepNet(oc, so, t, V) * oc->w[t];
    }
    return (float)e;
}

// Runs a move on block j produces (split after position p)
static int MoveRuns(const Block *bl, int move, int p, int *ra, int *rb, bool *rd) {
    switch (move) {
    case MOVE_SPLIT1: // diode block -> two diode blocks
    case MOVE_SPLIT2: // uncovered block -> two diode blocks
        ra[0] = bl->a, rb[0] = p, rd[0] = true;
        ra[1] = p + 1, rb[1] = bl->b, rd[1] = true;
        return 2;
    case MOVE_PREFIX: // diode on [a, p], rest uncovered (p == b: whole block)
        ra[0] = bl->a, rb[0] = p, rd[0] = true;
        ra[1] = p + 1, rb[1] = bl->b, rd[1] = false;
        return 2;
    case MOVE_SUFFIX: // uncovered [a, p], diode on the rest
        ra[0] = bl->a, rb[0] = p, rd[0] = false;
        ra[1] = p + 1, rb[1] = bl->b, rd[1] = true;
        return 2;
    }
    return 0;
}

static int MoveAdds(int move) { return move == MOVE_SPLIT2 ? 2 : 1; }

static float MoveEnergy(const OptCtx *oc, const StrOpt *so, int j, int move, int p) {
    int ra[3], rb[3];
    bool rd[3];
    int nr = MoveRuns(&so->blocks[j], move, p, ra, rb, rd);
    return ReplaceEnergy(oc, so, j, 1, ra, rb, rd, nr);
}

// Scan split positions for one move type: coarse stride, then refine around the best
static void ScanMove(const OptCtx *oc, const StrOpt *so, int j, int move, int lo, int hi, float *best_gain,
                     int *best_move, int *best_p) {
    if (hi < lo) return;
    int len = hi - lo + 1;
    int stride = len > 24 ? 4 : (len > 10 ? 2 : 1);
    int add = MoveAdds(move);
    float best = -1e30f;
    int bp = -1;
    for (int p = lo; p <= hi; p += stride) {
        float g = (MoveEnergy(oc, so, j, move, p) - so->energy) / add;
        if (g > best) best = g, bp = p;
    }
    if (stride > 1) {
        int a = bp - stride + 1, b = bp + stride - 1;
        if (a < lo) a = lo;
        if (b > hi) b = hi;
        for (int p = a; p <= b; p++) {
            if (p == bp) continue;
            float g = (MoveEnergy(oc, so, j, move, p) - so->energy) / add;
            if (g > best) best = g, bp = p;
        }
    }
    if (bp >= 0 && best > *best_gain) {
        *best_gain = best;
        *best_move = move;
        *best_p = bp;
    }
}

// Best move on block j (gain per added diode)
static void EvalCandidate(const OptCtx *oc, StrOpt *so, int j) {
    Block *bl = &so->blocks[j];
    bl->cand_move = MOVE_NONE;
    bl->cand_ver = so->version;
    bl->fresh = false;
    float best = -1e30f;
    int mv = MOVE_NONE, p = -1;
    if (bl->diode) {
        ScanMove(oc, so, j, MOVE_SPLIT1, bl->a, bl->b - 1, &best, &mv, &p);
    } else {
        // A diode over the whole string does nothing useful; otherwise the whole block is allowed
        bool whole_string = bl->a == 0 && bl->b == so->n - 1;
        ScanMove(oc, so, j, MOVE_PREFIX, bl->a, whole_string ? bl->b - 1 : bl->b, &best, &mv, &p);
        ScanMove(oc, so, j, MOVE_SUFFIX, bl->a, bl->b - 1, &best, &mv, &p);
        ScanMove(oc, so, j, MOVE_SPLIT2, bl->a, bl->b - 1, &best, &mv, &p);
    }
    bl->cand_move = mv;
    bl->cand_p = p;
    bl->cand_add = mv != MOVE_NONE ? MoveAdds(mv) : 0;
    bl->cand_gain = best;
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

static float *NewE(const StrOpt *so) { return (float *)malloc((size_t)so->steps * OPT_K * sizeof(float)); }

// Replace blocks j..j+nrep-1 with runs (empty runs skipped); merges neighbouring
// uncovered blocks so they never sit side by side.
static bool ReplaceBlocks(const OptCtx *oc, StrOpt *so, int j, int nrep, const int *ra, const int *rb, const bool *rd,
                          int nr) {
    Block nbk[3];
    int m = 0;
    for (int r = 0; r < nr; r++) {
        if (rb[r] < ra[r]) continue;
        if (m > 0 && !nbk[m - 1].diode && !rd[r]) {
            nbk[m - 1].b = rb[r];
            continue;
        }
        memset(&nbk[m], 0, sizeof(Block));
        nbk[m].a = ra[r];
        nbk[m].b = rb[r];
        nbk[m].diode = rd[r];
        nbk[m].fresh = true;
        m++;
    }
    if (so->nb - nrep + m > OPT_MAX_BLOCKS) return false;
    for (int q = 0; q < m; q++) {
        nbk[q].E = NewE(so);
        if (!nbk[q].E) {
            for (int z = 0; z < q; z++)
                free(nbk[z].E);
            return false;
        }
        FillBlock(oc, so, &nbk[q]);
    }
    for (int q = 0; q < nrep; q++)
        free(so->blocks[j + q].E);
    int tail = so->nb - (j + nrep);
    memmove(&so->blocks[j + m], &so->blocks[j + nrep], tail * sizeof(Block));
    for (int q = 0; q < m; q++)
        so->blocks[j + q] = nbk[q];
    so->nb = so->nb - nrep + m;
    // Merge uncovered neighbours (a removed diode can leave two side by side)
    for (int q = 0; q + 1 < so->nb;) {
        if (!so->blocks[q].diode && !so->blocks[q + 1].diode) {
            so->blocks[q].b = so->blocks[q + 1].b;
            so->blocks[q].fresh = true;
            FillBlock(oc, so, &so->blocks[q]);
            free(so->blocks[q + 1].E);
            memmove(&so->blocks[q + 1], &so->blocks[q + 2], (so->nb - q - 2) * sizeof(Block));
            so->nb--;
        } else {
            q++;
        }
    }
    so->version++;
    RebuildTotals(oc, so);
    return true;
}

static bool ApplyMove(const OptCtx *oc, StrOpt *so, int j, int move, int p) {
    int ra[3], rb[3];
    bool rd[3];
    int nr = MoveRuns(&so->blocks[j], move, p, ra, rb, rd);
    return ReplaceBlocks(oc, so, j, 1, ra, rb, rd, nr);
}

static int DiodeCount(const StrOpt *so) {
    int d = 0;
    for (int j = 0; j < so->nb; j++)
        if (so->blocks[j].diode) d++;
    return d;
}

// Slide boundaries and drop costly diodes while energy rises. Returns diodes removed.
static int Refine(const OptCtx *oc, StrOpt *so, bool (*cancel)(void)) {
    int removed = 0;
    for (int pass = 0; pass < 25; pass++) {
        bool improved = false;
        // Boundary between blocks j and j+1: try moving it up to 4 cells either way
        for (int j = 0; j + 1 < so->nb; j++) {
            Block *L = &so->blocks[j], *R = &so->blocks[j + 1];
            float best = so->energy + OPT_EPS_WH;
            int bq = -1;
            for (int dq = -4; dq <= 4; dq++) {
                if (dq == 0) continue;
                int q = L->b + dq; // new last cell of the left block
                if (q < L->a || q >= R->b) continue;
                if (L->diode && q - L->a + 1 > oc->max_seg) continue;
                if (R->diode && R->b - q > oc->max_seg) continue;
                int ra[2] = {L->a, q + 1}, rb[2] = {q, R->b};
                bool rd[2] = {L->diode, R->diode};
                float e = ReplaceEnergy(oc, so, j, 2, ra, rb, rd, 2);
                if (e > best) best = e, bq = q;
            }
            if (bq >= 0) {
                int ra[2] = {L->a, bq + 1}, rb[2] = {bq, R->b};
                bool rd[2] = {L->diode, R->diode};
                if (ReplaceBlocks(oc, so, j, 2, ra, rb, rd, 2)) improved = true;
            }
        }
        // Drop a diode if the string does better without it
        for (int j = 0; j < so->nb; j++) {
            if (!so->blocks[j].diode) continue;
            int ra[1] = {so->blocks[j].a}, rb[1] = {so->blocks[j].b};
            bool rd[1] = {false};
            if (ReplaceEnergy(oc, so, j, 1, ra, rb, rd, 1) > so->energy + OPT_EPS_WH) {
                if (ReplaceBlocks(oc, so, j, 1, ra, rb, rd, 1)) {
                    removed++;
                    improved = true;
                    j = -1; // indices shifted: restart the scan
                }
            }
        }
        if (!improved || (cancel && cancel())) break;
    }
    return removed;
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

typedef struct {
    int c, ord;
} OrdCell;

static int CmpOrd(const void *a, const void *b) { return ((const OrdCell *)a)->ord - ((const OrdCell *)b)->ord; }

void RunDiodeOptimizer(AppState *app) {
    int wired = 0;
    for (int s = 0; s < app->string_count; s++)
        if (app->strings[s].cell_count >= 2) wired++;
    if (app->cell_count == 0 || !app->mesh_loaded || wired == 0) {
        SetStatus(app, "Diode optimiser: wire at least one string of 2+ cells first (Wire tab)");
        snprintf(app->diode_opt_report, sizeof(app->diode_opt_report),
                 "Nothing to optimise: no wired strings.\nWire the array in the Wire tab first.\n");
        return;
    }
    RouteSimSettings *rs = &app->route_settings;
    int dmi = app->sim_settings.diode_model;
    if (dmi < 0 || dmi >= DIODE_MODEL_COUNT) dmi = 1;
    const DiodeModel *dm = &DIODE_MODELS[dmi];
    int budget = app->diode_opt.max_diodes;
    if (budget > MAX_BYPASS_DIODES) budget = MAX_BYPASS_DIODES;
    if (budget < 0) budget = 0;
    float min_gain = app->diode_opt.min_gain_wh > 0.05f ? app->diode_opt.min_gain_wh : 0.05f;

    // 1. Cache the race's per-cell irradiance
    StepCache cache = {app->cell_count, 0, 0, NULL, NULL, NULL};
    RouteSimResults dummy;
    if (!RouteSimCore(app, rs->use_log ? false : rs->use_profile, rs->use_log ? 0 : rs->speed_kmh, &dummy,
                      "Diode optimiser: tracing the race (esc)", true, CacheSink, &cache) ||
        cache.steps == 0) {
        free(cache.poa);
        free(cache.w);
        free(cache.amb);
        SetStatus(app, cache.steps == 0 ? "Diode optimiser: no daylight steps" : "Diode optimiser cancelled");
        return;
    }

    CellPreset *preset = &app->cell;
    CellReverseModel rev = {app->sim_settings.rev_rsh, app->sim_settings.rev_vbr, app->sim_settings.rev_a,
                            app->sim_settings.rev_m};

    // Longest segment the diode's reverse rating allows (cold-morning Voc at 10 C)
    float voc_cold = preset->voc * (1.0f + 0.0027f * 15.0f);
    int max_seg = dm->vr_max < 1e6f ? (int)floorf(dm->vr_max / voc_cold) : 100000;
    if (max_seg < 1) max_seg = 1;
    OptCtx oc = {app, dm, app->cell.bypass_v_drop, cache.w, max_seg};

    // 2. Per-string caches (cells in series order, whatever gaps the order numbers have)
    StrOpt *so = (StrOpt *)calloc(app->string_count, sizeof(StrOpt));
    OrdCell *oc_buf = (OrdCell *)malloc(app->cell_count * sizeof(OrdCell));
    int ns = 0;
    bool oom = !so || !oc_buf;
    for (int s = 0; s < app->string_count && !oom; s++) {
        CellString *str = &app->strings[s];
        int n = 0;
        for (int c = 0; c < app->cell_count; c++)
            if (app->cells[c].string_id == str->id) oc_buf[n].c = c, oc_buf[n].ord = app->cells[c].order_in_string, n++;
        if (n < 2) continue;
        if (n > MAX_CELLS_PER_STRING) n = MAX_CELLS_PER_STRING;
        qsort(oc_buf, n, sizeof(OrdCell), CmpOrd);
        StrOpt *o = &so[ns];
        o->sid = s;
        o->cell = (int *)malloc(n * sizeof(int));
        for (int i = 0; o->cell && i < n; i++)
            o->cell[i] = oc_buf[i].c;
        o->n = n;
        o->steps = cache.steps;
        o->wire_r = StringWiringResistance(app, str, NULL);
        o->pref = (float *)malloc((size_t)cache.steps * (n + 1) * OPT_K * sizeof(float));
        o->tpref = (float *)malloc((size_t)cache.steps * (n + 1) * sizeof(float));
        o->di = (float *)malloc(cache.steps * sizeof(float));
        o->Vtot = (float *)malloc((size_t)cache.steps * OPT_K * sizeof(float));
        o->blocks[0].E = NewE(o);
        if (!o->cell || !o->pref || !o->tpref || !o->di || !o->Vtot || !o->blocks[0].E) {
            oom = true;
            o->nb = 1;
            FreeStr(o);
            break;
        }
        static IVTrace tr[MAX_CELLS_PER_STRING];
        float row[OPT_K];
        float *sun = (float *)calloc(n, sizeof(float));
        for (int t = 0; t < cache.steps; t++) {
            const float *poa = cache.poa + (size_t)t * app->cell_count;
            float imax = 0;
            float *T = o->tpref + (size_t)t * (n + 1);
            T[0] = 0;
            for (int i = 0; i < n; i++) {
                float poa_i = poa[o->cell[i]];
                if (sun) sun[i] += poa_i * cache.w[t];
                float tc = CellTempFromIrradiance(cache.amb[t], poa_i);
                IVTrace_CreateCellTrace(&tr[i], preset->voc, preset->isc, preset->n_ideal, preset->series_r,
                                        poa_i / 1000.0f, tc);
                if (tr[i].Isc > imax) imax = tr[i].Isc;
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
        o->sun_min = 1e30f;
        o->sun_max = 0;
        for (int i = 0; sun && i < n; i++) {
            if (sun[i] < o->sun_min) o->sun_min = sun[i];
            if (sun[i] > o->sun_max) o->sun_max = sun[i];
        }
        free(sun);
        o->blocks[0].a = 0;
        o->blocks[0].b = n - 1;
        o->blocks[0].diode = false;
        o->nb = 1;
        FillBlock(&oc, o, &o->blocks[0]);
        RebuildTotals(&oc, o);
        o->e_none = o->energy;
        ns++;
        Progress(app, "Diode optimiser: preparing strings (esc)", TextFormat("string %d/%d", ns, wired),
                 (float)ns / wired);
    }
    free(cache.poa);
    free(cache.amb);
    free(oc_buf);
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
    int curve_n[MAX_BYPASS_DIODES + 4];
    float curve_e[MAX_BYPASS_DIODES + 4];
    int nc = 0;
    curve_n[nc] = 0;
    curve_e[nc++] = e0;
    float first_best = -1e30f; // best single move from no diodes (diagnostics)
    for (int i = 0; i < ns; i++) {
        Progress(app, "Diode optimiser: scoring first diodes (esc)", TextFormat("string %d/%d", i + 1, ns),
                 (float)i / ns);
        EvalCandidate(&oc, &so[i], 0);
        if (so[i].blocks[0].cand_move != MOVE_NONE) {
            float g = so[i].blocks[0].cand_gain * so[i].blocks[0].cand_add;
            if (g > first_best) first_best = g;
        }
        if (Cancelled()) break;
    }
    bool cancelled = Cancelled();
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
                if (bl->cand_move == MOVE_NONE) continue;
                if (total + bl->cand_add > budget) continue;
                if (bl->cand_gain > best) best = bl->cand_gain, bi = i, bj = j;
            }
        if (bi < 0 || best < min_gain) {
            // Out-of-date scores can understate a move: re-score every stale block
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
        int add = bl->cand_add;
        if (!ApplyMove(&oc, &so[bi], bj, bl->cand_move, bl->cand_p)) break;
        total += add;
        float et = 0;
        for (int i = 0; i < ns; i++)
            et += so[i].energy;
        if (nc < MAX_BYPASS_DIODES + 4) {
            curve_n[nc] = total;
            curve_e[nc++] = et;
        }
        // The blocks the move created need scores; older ones are re-scored lazily
        for (int j = 0; j < so[bi].nb; j++)
            if (so[bi].blocks[j].fresh) EvalCandidate(&oc, &so[bi], j);
        Progress(app, "Diode optimiser: placing diodes (esc)",
                 TextFormat("%d diodes, %+.0f Wh vs no diodes", total, et - e0), (float)total / (budget > 0 ? budget : 1));
    }
    if (cancelled) {
        for (int i = 0; i < ns; i++)
            FreeStr(&so[i]);
        free(so);
        free(cache.w);
        SetStatus(app, "Diode optimiser cancelled (diodes unchanged)");
        return;
    }

    // 4. Reverse-voltage rating: split over-long diode segments (best position)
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
            float bg = -1e30f;
            int mv = MOVE_NONE, p = -1;
            ScanMove(&oc, &so[i], j, MOVE_SPLIT1, so[i].blocks[j].a, so[i].blocks[j].b - 1, &bg, &mv, &p);
            if (mv == MOVE_NONE || !ApplyMove(&oc, &so[i], j, MOVE_SPLIT1, p)) break;
            forced++;
        }
    }

    // 5. Refine: slide boundaries, drop diodes that cost energy
    int dropped = 0;
    for (int i = 0; i < ns; i++) {
        Progress(app, "Diode optimiser: fine-tuning boundaries (esc)", TextFormat("string %d/%d", i + 1, ns),
                 (float)i / ns);
        dropped += Refine(&oc, &so[i], Cancelled);
    }
    total = 0;
    for (int i = 0; i < ns; i++)
        total += DiodeCount(&so[i]);

    // 6. Write the layout into the project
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
        e_uni += d > 0 ? UniformEnergy(&oc, &so[i], d) : so[i].energy;
    }
#define REP(...)                                                                                                      \
    do {                                                                                                              \
        if (len < (int)cap) len += snprintf(rep + len, cap - len, __VA_ARGS__);                                       \
    } while (0)
    REP("%s diodes, %s\n", dm->short_name, rs->use_log ? "race plan" : "constant speed");
    if (total == 0) {
        REP("No diode placement raises route energy\nby %.1f Wh or more.\n", min_gain);
        REP("Best single change: %+.1f Wh over the race\n", first_best > -1e29f ? first_best : 0.0f);
        float worst = 1.0f;
        for (int i = 0; i < ns; i++)
            if (so[i].sun_max > 0 && so[i].sun_min / so[i].sun_max < worst) worst = so[i].sun_min / so[i].sun_max;
        REP("Least-lit cell gets %.0f%% of the best-lit\n", worst * 100.0f);
        REP("cell's sunlight in its string: too little\nmismatch for a diode to pay for itself.\n");
    } else {
        REP("Route energy %.0f Wh (%+.0f vs no diodes)\n", e_opt, e_opt - e0);
        REP("%d diodes, %+.0f Wh vs evenly spaced\n", total, e_opt - e_uni);
        if (forced) REP("%d split for the %.0f V rating (max %d cells)\n", forced, dm->vr_max, max_seg);
        if (dropped) REP("Fine-tuning removed %d (cost > gain)\n", dropped);
        if (total >= budget) REP("Budget of %d used: raise it to try more\n", budget);
        // Gain curve: race energy after the greedy step that reached each diode count
        REP("Gain by diode count (n: Wh):");
        int marks[] = {0, 1, 2, 5, 10, 15, 20, 30, 40, 60, 80, 100};
        int last_printed = -1;
        for (int m = 0; m < (int)(sizeof(marks) / sizeof(marks[0])); m++) {
            int idx = -1;
            for (int c = 0; c < nc; c++)
                if (curve_n[c] <= marks[m]) idx = c;
            if (idx < 0 || idx == last_printed) continue;
            REP(" %d:%+.0f", curve_n[idx], curve_e[idx] - e0);
            last_printed = idx;
        }
        if (last_printed != nc - 1) REP(" %d:%+.0f", curve_n[nc - 1], curve_e[nc - 1] - e0);
        REP("\n");
    }
    for (int i = 0; i < ns; i++) {
        int d = DiodeCount(&so[i]);
        if (d) REP("S%d (%d cells): %d diodes, %+.0f Wh\n", app->strings[so[i].sid].id, so[i].n, d,
                   so[i].energy - so[i].e_none);
        else REP("S%d (%d cells): no diodes\n", app->strings[so[i].sid].id, so[i].n);
    }
    REP("Cell ranges: Wire tab > Export Spec Sheet\n");
#undef REP

    for (int i = 0; i < ns; i++)
        FreeStr(&so[i]);
    free(so);
    free(cache.w);

    // Full-resolution numbers for the new layout
    RunRouteSimulation(app);
    if (total > 0)
        SetStatus(app, "Diode optimiser: %d diodes placed, %+.0f Wh vs no diodes (Import tab > Save Project to keep)",
                  total, e_opt - e0);
    else
        SetStatus(app, "Diode optimiser: no diode placement raises route energy for this wiring (see report)");
}
