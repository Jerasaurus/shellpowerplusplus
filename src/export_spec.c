// Array wiring specification sheet (SVG).
//
// Plan view of every placed cell in the snap-grid plane (WireGridBasis), coloured
// by string, with the series order number on each cell, the series path drawn
// cell to cell, START / END markers per string, bypass diode segments as labelled
// brackets, and a per-string table (cells, diodes, segment ranges, jumper wire).
// Intended as a build document for laying up and soldering the array.

#include "app.h"
#include "raymath.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define SPEC_MARGIN 40.0f
#define SPEC_DRAW_W 1400.0f // drawing width in px (height follows the array's aspect)
#define SPEC_ROW_H 18.0f

static int SpecCellIndexById(AppState *app, int id) {
    if (id >= 0 && id < app->cell_count && app->cells[id].id == id)
        return id;
    for (int i = 0; i < app->cell_count; i++)
        if (app->cells[i].id == id)
            return i;
    return -1;
}

// Cell index of the cell at position `order` (0-based) in the string's series
// order. Scans cells by string_id like the app's own wire drawing does.
static int SpecCellAtOrder(AppState *app, const CellString *str, int order) {
    for (int c = 0; c < app->cell_count; c++)
        if (app->cells[c].string_id == str->id && app->cells[c].order_in_string == order)
            return c;
    return -1;
}

// String colour, with a fallback palette when it is unset/black (old projects)
static Color SpecStringColor(const CellString *str, int s) {
    static const Color pal[] = {{31, 119, 180, 255}, {255, 127, 14, 255}, {44, 160, 44, 255}, {214, 39, 40, 255},
                                {148, 103, 189, 255}, {140, 86, 75, 255}, {227, 119, 194, 255}, {23, 190, 207, 255}};
    Color c = str->color;
    if (c.a == 0 || (c.r + c.g + c.b) < 40)
        return pal[s % 8];
    return c;
}

static void SpecXmlText(FILE *f, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': fputs("&amp;", f); break;
        case '<': fputs("&lt;", f); break;
        case '>': fputs("&gt;", f); break;
        case '"': fputs("&quot;", f); break;
        default: fputc(*s, f);
        }
    }
}

bool ExportArraySpecSVG(AppState *app, const char *path) {
    if (app->cell_count <= 0 || !path || !path[0])
        return false;

    Vector3 t1, t2;
    WireGridBasis(app, &t1, &t2);

    // Project cell centres into grid UV (metres)
    static float cu[MAX_CELLS], cv[MAX_CELLS];
    float umin = 1e9f, umax = -1e9f, vmin = 1e9f, vmax = -1e9f;
    float half = 0.5f * fmaxf(app->cell.width, app->cell.height);
    for (int i = 0; i < app->cell_count; i++) {
        Vector3 p = CellGetWorldPosition(app, &app->cells[i]);
        cu[i] = Vector3DotProduct(p, t1);
        cv[i] = Vector3DotProduct(p, t2);
        umin = fminf(umin, cu[i] - half);
        umax = fmaxf(umax, cu[i] + half);
        vmin = fminf(vmin, cv[i] - half);
        vmax = fmaxf(vmax, cv[i] + half);
    }
    float spanU = fmaxf(umax - umin, 0.01f), spanV = fmaxf(vmax - vmin, 0.01f);
    float scale = SPEC_DRAW_W / spanU; // px per metre
    if (spanV * scale > 1600.0f)
        scale = 1600.0f / spanV;
    float drawW = spanU * scale, drawH = spanV * scale;

    int diodeRows = 0;
    for (int s = 0; s < app->string_count; s++) {
        int n = 0;
        for (int d = 0; d < app->bypass_diode_count; d++)
            if (app->bypass_diodes[d].string_id == app->strings[s].id)
                n++;
        diodeRows += n > 0 ? n : 0;
    }
    float tableTop = SPEC_MARGIN + 60.0f + drawH + 40.0f;
    float tableH = SPEC_ROW_H * (4 + app->string_count + diodeRows + app->string_count);
    float W = fmaxf(drawW, 900.0f) + 2 * SPEC_MARGIN;
    float H = tableTop + tableH + SPEC_MARGIN;

    FILE *f = fopen(path, "w");
    if (!f)
        return false;

// Map UV (m) to SVG px. V grows upward on the sheet.
#define SX(u) (SPEC_MARGIN + ((u) - umin) * scale)
#define SY(v) (SPEC_MARGIN + 60.0f + (vmax - (v)) * scale)

    fprintf(f,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%.0f\" height=\"%.0f\" viewBox=\"0 0 %.0f %.0f\" "
            "font-family=\"Helvetica, Arial, sans-serif\">\n"
            "<rect width=\"100%%\" height=\"100%%\" fill=\"white\"/>\n",
            W, H, W, H);

    int wired = 0;
    for (int i = 0; i < app->cell_count; i++)
        if (app->cells[i].string_id >= 0)
            wired++;
    fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" font-size=\"20\" font-weight=\"bold\">Array wiring specification</text>\n",
            SPEC_MARGIN, SPEC_MARGIN);
    fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" font-size=\"12\">", SPEC_MARGIN, SPEC_MARGIN + 20);
    char line[512];
    snprintf(line, sizeof line,
             "Cell: %s (%.1f x %.1f mm) | %d cells (%d wired) | %d strings | %d bypass diodes | "
             "plan view in the snap-grid plane, scale %.0f px/m",
             app->cell.name, app->cell.width * 1000.0f, app->cell.height * 1000.0f, app->cell_count, wired,
             app->string_count, app->bypass_diode_count, scale);
    SpecXmlText(f, line);
    fputs("</text>\n", f);

    // Car nose (-Z) direction arrow, projected into the sheet plane
    {
        float nu = -t1.z, nv = -t2.z; // dot((0,0,-1), t)
        float len = sqrtf(nu * nu + nv * nv);
        if (len > 0.1f) {
            nu /= len;
            nv /= len;
            float ax = W - SPEC_MARGIN - 40, ay = SPEC_MARGIN + 10;
            fprintf(f,
                    "<line x1=\"%.1f\" y1=\"%.1f\" x2=\"%.1f\" y2=\"%.1f\" stroke=\"black\" stroke-width=\"2\" "
                    "marker-end=\"url(#arr)\"/>\n"
                    "<text x=\"%.1f\" y=\"%.1f\" font-size=\"11\" text-anchor=\"middle\">nose</text>\n",
                    ax - nu * 20, ay + 20 + nv * 20, ax + nu * 20, ay + 20 - nv * 20, ax, ay + 52);
        }
    }

    fputs("<defs><marker id=\"arr\" viewBox=\"0 0 10 10\" refX=\"9\" refY=\"5\" markerWidth=\"6\" "
          "markerHeight=\"6\" orient=\"auto\"><path d=\"M0,0 L10,5 L0,10 z\" fill=\"black\"/></marker></defs>\n",
          f);

    // Cells
    for (int i = 0; i < app->cell_count; i++) {
        SolarCell *c = &app->cells[i];
        Vector3 tw = CellGetWorldTangent(app, c);
        Vector3 nw = CellGetWorldNormal(app, c);
        Vector3 th = Vector3Normalize(Vector3CrossProduct(nw, tw));
        float hw = 0.5f * app->cell.width, hh = 0.5f * app->cell.height;
        float au = Vector3DotProduct(tw, t1) * hw, av = Vector3DotProduct(tw, t2) * hw;
        float bu = Vector3DotProduct(th, t1) * hh, bv = Vector3DotProduct(th, t2) * hh;

        Color col = {200, 200, 200, 255};
        for (int s = 0; s < app->string_count; s++)
            if (app->strings[s].id == c->string_id)
                col = SpecStringColor(&app->strings[s], s);

        fprintf(f, "<polygon points=\"%.1f,%.1f %.1f,%.1f %.1f,%.1f %.1f,%.1f\" fill=\"rgb(%d,%d,%d)\" "
                   "fill-opacity=\"0.55\" stroke=\"#333\" stroke-width=\"0.6\"/>\n",
                SX(cu[i] - au - bu), SY(cv[i] - av - bv), SX(cu[i] + au - bu), SY(cv[i] + av - bv),
                SX(cu[i] + au + bu), SY(cv[i] + av + bv), SX(cu[i] - au + bu), SY(cv[i] - av + bv), col.r, col.g,
                col.b);
    }

    // Series path, START/END markers
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        if (str->cell_count <= 0)
            continue;
        Color sc = SpecStringColor(str, s);
        fprintf(f, "<polyline fill=\"none\" stroke=\"rgb(%d,%d,%d)\" stroke-width=\"2.5\" points=\"", sc.r, sc.g,
                sc.b);
        int first = -1, last = -1;
        for (int o = 0; o < str->cell_count; o++) {
            int ci = SpecCellAtOrder(app, str, o);
            if (ci < 0)
                continue;
            if (first < 0)
                first = ci;
            last = ci;
            fprintf(f, "%.1f,%.1f ", SX(cu[ci]), SY(cv[ci]));
        }
        fputs("\"/>\n", f);
        if (first >= 0)
            fprintf(f,
                    "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"6\" fill=\"none\" stroke=\"black\" stroke-width=\"2\"/>\n"
                    "<text x=\"%.1f\" y=\"%.1f\" font-size=\"11\" font-weight=\"bold\">S%d START</text>\n",
                    SX(cu[first]), SY(cv[first]), SX(cu[first]) + 8, SY(cv[first]) - 8, s + 1);
        if (last >= 0 && last != first)
            fprintf(f,
                    "<rect x=\"%.1f\" y=\"%.1f\" width=\"12\" height=\"12\" fill=\"none\" stroke=\"black\" "
                    "stroke-width=\"2\"/>\n"
                    "<text x=\"%.1f\" y=\"%.1f\" font-size=\"11\" font-weight=\"bold\">S%d END</text>\n",
                    SX(cu[last]) - 6, SY(cv[last]) - 6, SX(cu[last]) + 8, SY(cv[last]) - 8, s + 1);
    }

    // Bypass diode segments: dashed line joining the first and last cell spanned
    for (int d = 0; d < app->bypass_diode_count; d++) {
        BypassDiode *bd = &app->bypass_diodes[d];
        int a = SpecCellIndexById(app, bd->start_cell_id), b = SpecCellIndexById(app, bd->end_cell_id);
        if (a < 0 || b < 0)
            continue;
        fprintf(f,
                "<line x1=\"%.1f\" y1=\"%.1f\" x2=\"%.1f\" y2=\"%.1f\" stroke=\"black\" stroke-width=\"1.2\" "
                "stroke-dasharray=\"4,3\"/>\n"
                "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"2.5\"/><circle cx=\"%.1f\" cy=\"%.1f\" r=\"2.5\"/>\n"
                "<text x=\"%.1f\" y=\"%.1f\" font-size=\"10\" fill=\"#a00\">D%d</text>\n",
                SX(cu[a]), SY(cv[a]), SX(cu[b]), SY(cv[b]), SX(cu[a]), SY(cv[a]), SX(cu[b]), SY(cv[b]),
                0.5f * (SX(cu[a]) + SX(cu[b])) + 4, 0.5f * (SY(cv[a]) + SY(cv[b])) + 13, d + 1);
    }
    // Per-cell diode flags (single-cell diodes)
    for (int i = 0; i < app->cell_count; i++)
        if (app->cells[i].has_bypass_diode)
            fprintf(f, "<circle cx=\"%.1f\" cy=\"%.1f\" r=\"4\" fill=\"#a00\"/>\n", SX(cu[i]) + 8, SY(cv[i]) + 8);

    // Series order numbers on top of everything, with a white halo
    {
        float fs = fmaxf(6.0f, fminf(12.0f, 0.35f * fminf(app->cell.width, app->cell.height) * scale));
        for (int i = 0; i < app->cell_count; i++)
            if (app->cells[i].string_id >= 0)
                fprintf(f,
                        "<text x=\"%.1f\" y=\"%.1f\" font-size=\"%.1f\" text-anchor=\"middle\" stroke=\"white\" "
                        "stroke-width=\"3\" paint-order=\"stroke\">%d</text>\n",
                        SX(cu[i]), SY(cv[i]) - fs * 0.4f, fs, app->cells[i].order_in_string + 1);
    }

    // Table
    float y = tableTop;
    fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" font-size=\"14\" font-weight=\"bold\">Strings</text>\n", SPEC_MARGIN, y);
    y += SPEC_ROW_H + 4;
    static const float colX[] = {14, 80, 140, 210, 330};
    static const char *hdr[] = {"String", "Cells", "Diodes", "Jumper wire (m)", "Wire R (mOhm)"};
    for (int k = 0; k < 5; k++)
        fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" font-size=\"11\" font-weight=\"bold\">%s</text>\n",
                SPEC_MARGIN + colX[k], y, hdr[k]);
    y += SPEC_ROW_H;
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        float jumper = 0.0f;
        float r = StringWiringResistance(app, str, &jumper);
        int nd = 0;
        for (int d = 0; d < app->bypass_diode_count; d++)
            if (app->bypass_diodes[d].string_id == str->id)
                nd++;
        Color sc = SpecStringColor(str, s);
        char cols[5][32];
        snprintf(cols[0], 32, "S%d", s + 1);
        snprintf(cols[1], 32, "%d", str->cell_count);
        snprintf(cols[2], 32, "%d", nd);
        snprintf(cols[3], 32, "%.2f", jumper);
        snprintf(cols[4], 32, "%.1f", r * 1000.0f);
        fprintf(f, "<rect x=\"%.0f\" y=\"%.0f\" width=\"10\" height=\"10\" fill=\"rgb(%d,%d,%d)\"/>\n", SPEC_MARGIN,
                y - 9, sc.r, sc.g, sc.b);
        for (int k = 0; k < 5; k++)
            fprintf(f, "<text x=\"%.0f\" y=\"%.0f\" font-size=\"11\">%s</text>\n", SPEC_MARGIN + colX[k], y, cols[k]);
        y += SPEC_ROW_H;
    }

    y += 8;
    fprintf(f,
            "<text x=\"%.0f\" y=\"%.0f\" font-size=\"14\" font-weight=\"bold\">Bypass diodes (cell numbers are "
            "the series order shown on each cell)</text>\n",
            SPEC_MARGIN, y);
    y += SPEC_ROW_H + 2;
    for (int s = 0; s < app->string_count; s++) {
        CellString *str = &app->strings[s];
        for (int d = 0; d < app->bypass_diode_count; d++) {
            BypassDiode *bd = &app->bypass_diodes[d];
            if (bd->string_id != str->id)
                continue;
            int a = SpecCellIndexById(app, bd->start_cell_id), b = SpecCellIndexById(app, bd->end_cell_id);
            if (a < 0 || b < 0)
                continue;
            int oa = app->cells[a].order_in_string + 1, ob = app->cells[b].order_in_string + 1;
            if (oa > ob) {
                int t = oa;
                oa = ob;
                ob = t;
            }
            fprintf(f,
                    "<text x=\"%.0f\" y=\"%.0f\" font-size=\"11\">D%d   string S%d   cells %d to %d   (%d cells)"
                    "</text>\n",
                    SPEC_MARGIN, y, d + 1, s + 1, oa, ob, ob - oa + 1);
            y += SPEC_ROW_H;
        }
    }

#undef SX
#undef SY
    fputs("</svg>\n", f);
    bool ok = !ferror(f);
    fclose(f);
    return ok;
}
