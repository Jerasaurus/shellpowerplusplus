/*
 * GUI implementation using raygui
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "app.h"
#include "simulation/bypass_model.h"
#include "lib/tinyfiledialogs.h"
#include "raygui.h"

//------------------------------------------------------------------------------
// File Dialog (using tinyfiledialogs)
//------------------------------------------------------------------------------
bool OpenFileDialog(char *outPath, int maxLen, const char *filter) {
    (void) filter; // unused, we use our own filter patterns

    char const *filterPatterns[] = {"*.obj", "*.stl", "*.OBJ", "*.STL"};
    char *result = tinyfd_openFileDialog("Select Mesh File", "", 4, filterPatterns, "Mesh files (*.obj, *.stl)", 0);

    if (result) {
        strncpy(outPath, result, maxLen - 1);
        outPath[maxLen - 1] = '\0';
        return true;
    }
    return false;
}

static bool OpenProjectDialog(char *outPath, int maxLen) {
    char const *patterns[] = {"*.shp", "*.SHP"};
    char *result = tinyfd_openFileDialog("Open Shellpower Project", "", 2, patterns, "Shellpower project (*.shp)", 0);
    if (result) {
        strncpy(outPath, result, maxLen - 1);
        outPath[maxLen - 1] = '\0';
        return true;
    }
    return false;
}

static bool SaveProjectDialog(char *outPath, int maxLen) {
    char const *patterns[] = {"*.shp"};
    char *result = tinyfd_saveFileDialog("Save Shellpower Project", "project.shp", 1, patterns, "Shellpower project (*.shp)");
    if (result) {
        strncpy(outPath, result, maxLen - 1);
        outPath[maxLen - 1] = '\0';
        return true;
    }
    return false;
}

static bool SaveSvgDialog(char *outPath, int maxLen) {
    char const *patterns[] = {"*.svg"};
    char *result = tinyfd_saveFileDialog("Export Array Spec Sheet", "array_spec.svg", 1, patterns, "SVG drawing (*.svg)");
    if (result) {
        strncpy(outPath, result, maxLen - 1);
        outPath[maxLen - 1] = '\0';
        return true;
    }
    return false;
}

static bool SaveDxfDialog(char *outPath, int maxLen) {
    char const *patterns[] = {"*.dxf"};
    char *result = tinyfd_saveFileDialog("Export Layout to DXF", "layout.dxf", 1, patterns, "DXF drawing (*.dxf)");
    if (result) {
        strncpy(outPath, result, maxLen - 1);
        outPath[maxLen - 1] = '\0';
        return true;
    }
    return false;
}

//------------------------------------------------------------------------------
// GUI Drawing
//------------------------------------------------------------------------------

// Dropdown state (must persist between frames for raygui)
static int g_preset_dropdown_y = 0;
static int g_vismode_dropdown_y = -1;
static bool g_preset_open = false;
static bool g_vismode_open = false;

// Sidebar scroll state
static float g_sidebar_scroll_y = 0;
static float g_sidebar_content_height = 0;

// Editable float text field. `scale` converts stored value -> displayed units (e.g. 1000 for m -> mm).
typedef struct {
    char text[16];
    bool edit;
    float last;
} FloatFieldState;

static void FloatField(AppState *app, int x, int y, const char *label, FloatFieldState *fs, float *value, float scale,
                       float minDisp, float maxDisp, const char *unit) {
    GuiLabel((Rectangle) {x, y, 75, 20}, label);
    float disp = *value * scale;
    if (!fs->edit && (disp != fs->last || !fs->text[0])) { // first draw too, so 0 isn't left blank
        snprintf(fs->text, sizeof(fs->text), "%g", disp);
        fs->last = disp;
    }
    if (GuiTextBox((Rectangle) {x + 78, y, 60, 20}, fs->text, sizeof(fs->text), fs->edit)) {
        fs->edit = !fs->edit;
        if (!fs->edit) {
            float nv = (float) atof(fs->text);
            if (nv >= minDisp && nv <= maxDisp) {
                *value = nv / scale;
            }
            snprintf(fs->text, sizeof(fs->text), "%g", *value * scale);
            fs->last = *value * scale;
        }
    }
    if (fs->edit)
        app->gui_text_editing = true;
    GuiLabel((Rectangle) {x + 143, y, 110, 20}, unit);
}

static FloatFieldState g_cell_w, g_cell_h, g_cell_eff, g_cell_gap, g_cell_gap_v;

//------------------------------------------------------------------------------
// Visualization legend (colors must match DrawCell / DrawBypassDiodes)
//------------------------------------------------------------------------------

static void LegendSwatchRow(int x, int *y, Color c, const char *text) {
    DrawRectangle(x, *y + 3, 14, 14, c);
    DrawRectangleLines(x, *y + 3, 14, 14, DARKGRAY);
    GuiLabel((Rectangle) {x + 20, *y, 200, 20}, text);
    *y += 20;
}

static void LegendGradientRow(int x, int *y, Color a, Color b, const char *text) {
    DrawRectangleGradientH(x, *y + 3, 70, 14, a, b);
    DrawRectangleLines(x, *y + 3, 70, 14, DARKGRAY);
    GuiLabel((Rectangle) {x + 76, *y, 150, 20}, text);
    *y += 20;
}

void DrawVisLegend(AppState *app) {
    if (!app->sim_run || app->cell_count == 0)
        return;

    int rows;
    const char *title;
    switch (app->vis_mode) {
        case VIS_MODE_CELL_FLUX:    title = "Cell Flux";     rows = 2; break;
        case VIS_MODE_CELL_CURRENT: title = "Cell Current";  rows = 2; break;
        case VIS_MODE_SHADING:      title = "Shading";       rows = 2; break;
        case VIS_MODE_BYPASS:       title = "Bypass Status"; rows = 6; break;
        default:                    title = "String Power";  rows = 1; break;
    }

    int w = 210;
    int h = 26 + rows * 20 + 8;
    int x = app->screen_width - w - 10;
    int y = app->screen_height - 30 - h - 10; // above status bar

    DrawRectangle(x, y, w, h, (Color) {245, 245, 245, 235});
    DrawRectangleLines(x, y, w, h, DARKGRAY);

    int cx = x + 8, cy = y + 4;
    GuiLabel((Rectangle) {cx, cy, w - 16, 20}, title);
    cy += 24;

    switch (app->vis_mode) {
        case VIS_MODE_CELL_FLUX:
            LegendGradientRow(cx, &cy, RED, GREEN, "low -> high flux");
            LegendSwatchRow(cx, &cy, COLOR_CELL_SHADED, "Shaded");
            break;
        case VIS_MODE_CELL_CURRENT:
            LegendGradientRow(cx, &cy, BLUE, YELLOW, "0 -> Isc");
            LegendSwatchRow(cx, &cy, COLOR_CELL_SHADED, "Shaded");
            break;
        case VIS_MODE_SHADING:
            LegendSwatchRow(cx, &cy, (Color) {255, 220, 100, 255}, "Sunlit");
            LegendSwatchRow(cx, &cy, (Color) {80, 80, 80, 255}, "Shaded");
            break;
        case VIS_MODE_BYPASS:
            LegendSwatchRow(cx, &cy, (Color) {255, 100, 100, 255}, "Bypassed (X mark)");
            LegendSwatchRow(cx, &cy, (Color) {255, 165, 0, 255}, "Shaded, no bypass!");
            LegendSwatchRow(cx, &cy, (Color) {100, 200, 100, 255}, "Producing");
            LegendSwatchRow(cx, &cy, COLOR_CELL_UNWIRED, "Unwired");
            LegendSwatchRow(cx, &cy, RED, "Diode arc: conducting");
            LegendSwatchRow(cx, &cy, (Color) {0, 140, 0, 255}, "Diode arc: idle");
            break;
        default:
            LegendGradientRow(cx, &cy, RED, GREEN, "0 -> 100% of ideal");
            break;
    }
}

void DrawGUI(AppState *app) {
    g_vismode_dropdown_y = -1;

    DrawSidebar(app);
    DrawStatusBar(app);
    DrawVisLegend(app);

    // Draw dropdowns last (raygui draws expanded items inline, so they get covered otherwise)
    int padding = 10;
    int w = app->sidebar_width - 2 * padding;

    // Preset dropdown: builtins + user presets (';' is raygui's item separator)
    char presetList[1024]; // comfortably fits (builtins + MAX_USER_PRESETS) * MAX_PRESET_NAME
    presetList[0] = '\0';
    for (int i = 0; i < CELL_PRESET_COUNT + app->user_preset_count; i++) {
        if (i > 0)
            strncat(presetList, ";", sizeof(presetList) - strlen(presetList) - 1);
        strncat(presetList, GetPreset(app, i)->name, sizeof(presetList) - strlen(presetList) - 1);
    }

    int prev_preset = app->selected_preset;
    if (GuiDropdownBox((Rectangle){padding, g_preset_dropdown_y, w, 25}, presetList, &app->selected_preset,
                       g_preset_open)) {
        g_preset_open = !g_preset_open;
    }
    // Reset editable cell spec when preset changes
    if (app->selected_preset != prev_preset) {
        app->cell = *GetPreset(app, app->selected_preset);
    }

    // Vis mode dropdown (only after simulation)
    if (g_vismode_dropdown_y >= 0) {
        int vismode = (int)app->vis_mode;
        if (GuiDropdownBox((Rectangle){padding, g_vismode_dropdown_y, w, 22},
                           "String Power;Cell Flux;Cell Current;Shading;Bypass Status",
                           &vismode, g_vismode_open)) {
            g_vismode_open = !g_vismode_open;
        }
        app->vis_mode = (CellVisMode)vismode;
    }
}

void DrawSidebar(AppState *app) {
    int sw = app->sidebar_width;
    int sh = app->screen_height - 30;

    // While a dropdown is expanded (drawn later, on top), lock everything underneath
    // so clicks on the open list can't also hit sidebar widgets. Dropdowns in edit
    // mode ignore the lock.
    if (g_preset_open || g_vismode_open)
        GuiLock();

    // Reset text editing flag (will be set true by any active text box)
    app->gui_text_editing = false;

    // Background
    DrawRectangle(0, 0, sw, sh, COLOR_PANEL);
    DrawLine(sw, 0, sw, sh, DARKGRAY);

    int padding = 10;
    int w = sw - 2 * padding;

    // Handle scrolling when mouse is over sidebar
    Vector2 mouse = GetMousePosition();
    if (mouse.x < sw && mouse.x >= 0 && mouse.y >= 0 && mouse.y < sh) {
        float wheel = GetMouseWheelMove();
        if (wheel != 0) {
            g_sidebar_scroll_y -= wheel * 30.0f;
            // Clamp scroll
            float maxScroll = g_sidebar_content_height - sh + 20;
            if (maxScroll < 0) maxScroll = 0;
            if (g_sidebar_scroll_y < 0) g_sidebar_scroll_y = 0;
            if (g_sidebar_scroll_y > maxScroll) g_sidebar_scroll_y = maxScroll;
        }
    }

    // Start scissor mode for clipping
    BeginScissorMode(0, 0, sw, sh);

    // Apply scroll offset
    int y = 10 - (int)g_sidebar_scroll_y;

    // Title
    GuiSetStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_CENTER);
    GuiLabel((Rectangle) {padding, y, w, 25}, "SOLAR ARRAY DESIGNER");
    y += 30;

    GuiLine((Rectangle) {padding, y, w, 1}, NULL);
    y += 10;

    // Mode buttons
    GuiSetStyle(LABEL, TEXT_ALIGNMENT, TEXT_ALIGN_LEFT);
    GuiLabel((Rectangle) {padding, y, w, 20}, "Mode:");
    y += 22;

    int bw = (w - 6) / 4;
    if (GuiButton((Rectangle) {padding, y, bw, 25}, app->mode == MODE_IMPORT ? "#12#Import" : "Import")) {
        if (app->mode != MODE_IMPORT && app->cam.is_orthographic) {
            CameraSetOrthographic(&app->cam, false);
        }
        app->mode = MODE_IMPORT;
    }
    if (GuiButton((Rectangle) {padding + bw + 2, y, bw, 25}, app->mode == MODE_CELL_PLACEMENT ? "#12#Cells" : "Cells"))
        app->mode = MODE_CELL_PLACEMENT;
    if (GuiButton((Rectangle) {padding + 2 * (bw + 2), y, bw, 25}, app->mode == MODE_WIRING ? "#12#Wire" : "Wire"))
        app->mode = MODE_WIRING;
    if (GuiButton((Rectangle) {padding + 3 * (bw + 2), y, bw, 25}, app->mode == MODE_SIMULATION ? "#12#Sim" : "Sim"))
        app->mode = MODE_SIMULATION;
    y += 35;

    GuiLine((Rectangle) {padding, y, w, 1}, NULL);
    y += 10;

    // Mode-specific panels
    switch (app->mode) {
        case MODE_IMPORT:
            y = DrawImportPanel(app, padding, y, w);
            break;
        case MODE_CELL_PLACEMENT:
            y = DrawCellPanel(app, padding, y, w);
            break;
        case MODE_WIRING:
            y = DrawWiringPanel(app, padding, y, w);
            break;
        case MODE_SIMULATION:
            y = DrawSimulationPanel(app, padding, y, w);
            break;
    }

    // Cell preset selector: every tab except a simplified Sim tab
    if (app->mode == MODE_SIMULATION && !app->sim_show_advanced) {
        g_preset_dropdown_y = -1000; // off-screen: nothing to draw
        goto sidebar_end;
    }
    y += 10;
    GuiLine((Rectangle) {padding, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {padding, y, w, 20}, "Cell Preset:");
    y += 22;

    // Preset dropdown - reserve space, drawn in DrawGUI
    g_preset_dropdown_y = y;
    y += 30;

    // Editable cell spec (working copy; pick a preset to reset it)
    FloatField(app, padding, y, "Width:", &g_cell_w, &app->cell.width, 1000.0f, 5.0f, 500.0f, "mm");
    y += 24;
    FloatField(app, padding, y, "Height:", &g_cell_h, &app->cell.height, 1000.0f, 5.0f, 500.0f, "mm");
    y += 24;
    FloatField(app, padding, y, "Effic.:", &g_cell_eff, &app->cell.efficiency, 100.0f, 1.0f, 100.0f, "%");
    y += 24;

    static bool g_show_elec = false;
    GuiCheckBox((Rectangle) {padding, y, 20, 20}, "Electrical params...", &g_show_elec);
    y += 24;

    if (g_show_elec) {
        static FloatFieldState g_voc, g_isc, g_vmp, g_imp, g_nid, g_rs, g_vf;
        FloatField(app, padding, y, "Voc:", &g_voc, &app->cell.voc, 1.0f, 0.1f, 2.0f, "V");
        y += 24;
        FloatField(app, padding, y, "Isc:", &g_isc, &app->cell.isc, 1.0f, 0.1f, 30.0f, "A");
        y += 24;
        FloatField(app, padding, y, "Vmp:", &g_vmp, &app->cell.vmp, 1.0f, 0.1f, 2.0f, "V");
        y += 24;
        FloatField(app, padding, y, "Imp:", &g_imp, &app->cell.imp, 1.0f, 0.1f, 30.0f, "A");
        y += 24;
        FloatField(app, padding, y, "Ideality:", &g_nid, &app->cell.n_ideal, 1.0f, 0.8f, 2.5f, "");
        y += 24;
        FloatField(app, padding, y, "Rs:", &g_rs, &app->cell.series_r, 1000.0f, 0.0f, 100.0f, "mOhm");
        y += 24;
        FloatField(app, padding, y, "Byp Vf:", &g_vf, &app->cell.bypass_v_drop, 1.0f, 0.0f, 2.0f, "V");
        y += 24;
    }

    char presetInfo[64];
    snprintf(presetInfo, sizeof(presetInfo), "Pmp: %.2f W/cell", app->cell.vmp * app->cell.imp);
    GuiLabel((Rectangle) {padding, y, w, 20}, presetInfo);
    y += 22;

    // Name + save/delete as user preset
    GuiLabel((Rectangle) {padding, y, 60, 20}, "Name:");
    static char g_name_text[MAX_PRESET_NAME];
    static bool g_name_edit = false;
    if (!g_name_edit) {
        snprintf(g_name_text, sizeof(g_name_text), "%s", app->cell.name);
    }
    if (GuiTextBox((Rectangle) {padding + 45, y, w - 45, 20}, g_name_text, sizeof(g_name_text), g_name_edit)) {
        g_name_edit = !g_name_edit;
        if (!g_name_edit) {
            for (char *c = g_name_text; *c; c++)
                if (*c == ';') // ';' is the dropdown item separator
                    *c = ' ';
            snprintf(app->cell.name, sizeof(app->cell.name), "%s", g_name_text);
        }
    }
    if (g_name_edit)
        app->gui_text_editing = true;
    y += 24;

    int userIdx = app->selected_preset - CELL_PRESET_COUNT;
    if (userIdx >= 0 && userIdx < app->user_preset_count) {
        int bw2 = (w - 4) / 2;
        if (GuiButton((Rectangle) {padding, y, bw2, 25}, "Update Preset")) {
            app->user_presets[userIdx] = app->cell;
            SaveUserPresets(app);
            SetStatus(app, "Updated preset '%s'", app->cell.name);
        }
        if (GuiButton((Rectangle) {padding + bw2 + 4, y, bw2, 25}, "Delete")) {
            for (int i = userIdx; i < app->user_preset_count - 1; i++) {
                app->user_presets[i] = app->user_presets[i + 1];
            }
            app->user_preset_count--;
            app->selected_preset = 0;
            SaveUserPresets(app);
            SetStatus(app, "Deleted preset");
        }
    } else {
        if (GuiButton((Rectangle) {padding, y, w, 25}, "Save as New Preset")) {
            if (app->user_preset_count < MAX_USER_PRESETS) {
                app->user_presets[app->user_preset_count] = app->cell;
                app->selected_preset = CELL_PRESET_COUNT + app->user_preset_count;
                app->user_preset_count++;
                SaveUserPresets(app);
                SetStatus(app, "Saved preset '%s'", app->cell.name);
            } else {
                SetStatus(app, "Preset limit reached (%d)", MAX_USER_PRESETS);
            }
        }
    }
    y += 30;

    // Camera info
    GuiLine((Rectangle) {padding, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {padding, y, w, 20}, "Camera:");
    y += 22;

    bool ortho = app->cam.is_orthographic;
    if (GuiCheckBox((Rectangle) {padding, y, 20, 20}, "Top-Down View", &ortho)) {
        CameraSetOrthographic(&app->cam, ortho);
    }
    y += 25;

    if (GuiButton((Rectangle) {padding, y, w, 25}, "Reset Camera (R)")) {
        CameraReset(&app->cam, app->mesh_bounds);
    }
    y += 30;

    // Help text
    GuiLabel((Rectangle) {padding, y, w, 60}, "Drag: Rotate\nScroll: Zoom\nMiddle: Pan");
    y += 70;

sidebar_end:
    // End scissor mode
    EndScissorMode();

    // Calculate content height for scroll bounds (add back the scroll offset)
    g_sidebar_content_height = y + (int)g_sidebar_scroll_y;

    // Draw scroll indicator if content is scrollable
    float maxScroll = g_sidebar_content_height - sh + 20;
    if (maxScroll > 0) {
        float scrollRatio = g_sidebar_scroll_y / maxScroll;
        float indicatorHeight = (float)sh * sh / g_sidebar_content_height;
        if (indicatorHeight < 30) indicatorHeight = 30;
        float indicatorY = scrollRatio * (sh - indicatorHeight);
        DrawRectangle(sw - 6, (int)indicatorY, 4, (int)indicatorHeight, (Color){150, 150, 150, 200});
    }

    GuiUnlock(); // dropdowns drawn after the sidebar must stay interactive
}

int DrawImportPanel(AppState *app, int x, int y, int w) {
    GuiLabel((Rectangle) {x, y, w, 20}, "MESH IMPORT");
    y += 25;

    if (GuiButton((Rectangle) {x, y, w, 30}, "#05#Load Mesh File...")) {
        char path[MAX_PATH_LENGTH] = {0};
        if (OpenFileDialog(path, MAX_PATH_LENGTH, NULL)) {
            LoadVehicleMesh(app, path);
        }
    }
    y += 35;

    // Scale input
    GuiLabel((Rectangle) {x, y, 50, 20}, "Scale:");
    static char scaleText[16] = "0.001";
    static bool scaleEditMode = false;
    static float lastScale = 0.001f;

    // Only update text from app state when not editing and scale changed externally
    if (!scaleEditMode && app->mesh_scale != lastScale) {
        snprintf(scaleText, sizeof(scaleText), "%.6f", app->mesh_scale);
        lastScale = app->mesh_scale;
    }

    if (GuiTextBox((Rectangle) {x + 55, y, w - 55, 25}, scaleText, 16, scaleEditMode)) {
        scaleEditMode = !scaleEditMode;
        // When exiting edit mode, apply the new scale
        if (!scaleEditMode) {
            float newScale = atof(scaleText);
            if (newScale > 0) {
                app->mesh_scale = newScale;
                lastScale = newScale;
                if (app->mesh_loaded) {
                    UpdateMeshTransform(app);
                    CameraFitToBounds(&app->cam, app->mesh_bounds);
                }
            } else {
                // Invalid input, restore previous value
                snprintf(scaleText, sizeof(scaleText), "%.6f", app->mesh_scale);
            }
        }
    }
    if (scaleEditMode) app->gui_text_editing = true;
    y += 28;

    GuiLabel((Rectangle) {x, y, w, 20}, "(0.001 = mm to meters)");
    y += 25;

    // Rotation controls
    if (app->mesh_loaded) {
        GuiLabel((Rectangle) {x, y, w, 20}, "Rotation (degrees):");
        y += 22;

        bool transformChanged = false;
        int btnW = 35;
        int sliderW = w - 90;

        // X rotation
        GuiLabel((Rectangle) {x, y, 15, 20}, "X:");
        if (GuiButton((Rectangle) {x + 18, y, btnW, 20}, "-90")) {
            app->mesh_rotation.x -= 90;
            transformChanged = true;
        }
        float rotX = app->mesh_rotation.x;
        if (GuiSlider((Rectangle) {x + 18 + btnW + 2, y, sliderW, 20}, NULL, NULL, &rotX, -180, 180)) {
            app->mesh_rotation.x = rotX;
            transformChanged = true;
        }
        if (GuiButton((Rectangle) {x + 18 + btnW + 4 + sliderW, y, btnW, 20}, "+90")) {
            app->mesh_rotation.x += 90;
            transformChanged = true;
        }
        char rotXText[16];
        snprintf(rotXText, sizeof(rotXText), "%.0f", app->mesh_rotation.x);
        GuiLabel((Rectangle) {x + w - 30, y, 30, 20}, rotXText);
        y += 24;

        // Y rotation
        GuiLabel((Rectangle) {x, y, 15, 20}, "Y:");
        if (GuiButton((Rectangle) {x + 18, y, btnW, 20}, "-90")) {
            app->mesh_rotation.y -= 90;
            transformChanged = true;
        }
        float rotY = app->mesh_rotation.y;
        if (GuiSlider((Rectangle) {x + 18 + btnW + 2, y, sliderW, 20}, NULL, NULL, &rotY, -180, 180)) {
            app->mesh_rotation.y = rotY;
            transformChanged = true;
        }
        if (GuiButton((Rectangle) {x + 18 + btnW + 4 + sliderW, y, btnW, 20}, "+90")) {
            app->mesh_rotation.y += 90;
            transformChanged = true;
        }
        if (transformChanged) {
            RunStaticSimulation(app);
        }
        char rotYText[16];
        snprintf(rotYText, sizeof(rotYText), "%.0f", app->mesh_rotation.y);
        GuiLabel((Rectangle) {x + w - 30, y, 30, 20}, rotYText);
        y += 24;

        // Z rotation
        GuiLabel((Rectangle) {x, y, 15, 20}, "Z:");
        if (GuiButton((Rectangle) {x + 18, y, btnW, 20}, "-90")) {
            app->mesh_rotation.z -= 90;
            transformChanged = true;
        }
        float rotZ = app->mesh_rotation.z;
        if (GuiSlider((Rectangle) {x + 18 + btnW + 2, y, sliderW, 20}, NULL, NULL, &rotZ, -180, 180)) {
            app->mesh_rotation.z = rotZ;
            transformChanged = true;
        }
        if (GuiButton((Rectangle) {x + 18 + btnW + 4 + sliderW, y, btnW, 20}, "+90")) {
            app->mesh_rotation.z += 90;
            transformChanged = true;
        }
        char rotZText[16];
        snprintf(rotZText, sizeof(rotZText), "%.0f", app->mesh_rotation.z);
        GuiLabel((Rectangle) {x + w - 30, y, 30, 20}, rotZText);
        y += 27;

        // Reset rotation button
        if (GuiButton((Rectangle) {x, y, w, 22}, "Reset Rotation")) {
            app->mesh_rotation = (Vector3) {0, 0, 0};
            transformChanged = true;
        }
        y += 27;

        if (transformChanged) {
            UpdateMeshTransform(app);
        }
    }

    // Mesh info
    if (app->mesh_loaded) {
        char info[256];
        Vector3 size = Vector3Subtract(app->mesh_bounds.max, app->mesh_bounds.min);
        snprintf(info, sizeof(info), "Mesh: %s\nSize: %.2f x %.2f x %.2f m\nCells: %d", GetFileName(app->mesh_path),
                 size.x, size.y, size.z, app->cell_count);
        GuiLabel((Rectangle) {x, y, w, 60}, info);
        y += 65;
    } else {
        GuiLabel((Rectangle) {x, y, w, 20}, "No mesh loaded");
        y += 25;
    }

    // Project save / load + DXF export
    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {x, y, w, 20}, "PROJECT");
    y += 25;

    int half = (w - 4) / 2;
    if (GuiButton((Rectangle) {x, y, half, 25}, "#02#Save Project")) {
        char path[MAX_PATH_LENGTH] = {0};
        if (SaveProjectDialog(path, MAX_PATH_LENGTH)) {
            // Append .shp if user didn't include an extension
            const char *dot = strrchr(path, '.');
            const char *slash = strrchr(path, '/');
            const char *bslash = strrchr(path, '\\');
            const char *lastSep = slash > bslash ? slash : bslash;
            if (!dot || (lastSep && dot < lastSep)) {
                size_t len = strlen(path);
                if (len + 4 < MAX_PATH_LENGTH) {
                    strcpy(path + len, ".shp");
                }
            }
            SaveProject(app, path);
        }
    }
    if (GuiButton((Rectangle) {x + half + 4, y, half, 25}, "#01#Load Project")) {
        char path[MAX_PATH_LENGTH] = {0};
        if (OpenProjectDialog(path, MAX_PATH_LENGTH)) {
            LoadProject(app, path);
        }
    }
    y += 30;

    if (GuiButton((Rectangle) {x, y, w, 25}, "#07#Export DXF (Top-Down, mm)")) {
        if (app->cell_count == 0) {
            SetStatus(app, "Place cells before exporting");
        } else {
            char path[MAX_PATH_LENGTH] = {0};
            if (SaveDxfDialog(path, MAX_PATH_LENGTH)) {
                const char *dot = strrchr(path, '.');
                const char *slash = strrchr(path, '/');
                const char *bslash = strrchr(path, '\\');
                const char *lastSep = slash > bslash ? slash : bslash;
                if (!dot || (lastSep && dot < lastSep)) {
                    size_t len = strlen(path);
                    if (len + 4 < MAX_PATH_LENGTH) {
                        strcpy(path + len, ".dxf");
                    }
                }
                ExportLayoutDXF(app, path);
            }
        }
    }
    y += 30;

    return y;
}

int DrawCellPanel(AppState *app, int x, int y, int w) {
    GuiLabel((Rectangle) {x, y, w, 20}, "CELL PLACEMENT");
    y += 25;

    // Mode toggle: single cell vs module placement
    if (app->placing_module && app->selected_module >= 0) {
        GuiLabel((Rectangle) {x, y, w, 20}, "Placing module:");
        y += 20;
        GuiLabel((Rectangle) {x, y, w, 20}, app->modules[app->selected_module].name);
        y += 22;

        if (GuiButton((Rectangle) {x, y, w, 25}, "Cancel Module Placement")) {
            app->placing_module = false;
        }
        y += 30;
    } else {
        char placeHint[96];
        snprintf(placeHint, sizeof(placeHint), "Click on mesh to place\nRight-click to remove\nR: rotate 90 (now %.0f deg)",
                 app->snap.place_rotation);
        GuiLabel((Rectangle) {x, y, w, 58}, placeHint);
        y += 62;
    }

    char cellInfo[64];
    snprintf(cellInfo, sizeof(cellInfo), "Cells placed: %d", app->cell_count);
    GuiLabel((Rectangle) {x, y, w, 20}, cellInfo);
    y += 25;

    if (GuiButton((Rectangle) {x, y, w, 25}, "Clear All Cells")) {
        ClearAllCells(app);
    }
    y += 35;

    // Grid Snap section
    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {x, y, w, 20}, "GRID SNAP");
    y += 25;

    // Enable Grid Snap checkbox
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Enable Grid Snap", &app->snap.grid_snap_enabled);
    y += 24;

    // Show Grid checkbox
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Show Grid", &app->snap.show_grid);
    y += 24;

    // Per-axis gap between cells; grid pitch = cell dim + gap
    FloatField(app, x, y, "Gap W:", &g_cell_gap, &app->snap.cell_gap, 1000.0f, 0.0f, 100.0f, "mm");
    y += 24;
    FloatField(app, x, y, "Gap H:", &g_cell_gap_v, &app->snap.cell_gap_v, 1000.0f, 0.0f, 100.0f, "mm");
    y += 24;

    // Rotation slider (0-90 degrees)
    GuiLabel((Rectangle) {x, y, 55, 20}, "Rotation:");
    GuiSlider((Rectangle) {x + 60, y, w - 100, 20}, NULL, NULL, &app->snap.grid_rotation, 0, 90);
    char rotText[16];
    snprintf(rotText, sizeof(rotText), "%.0f", app->snap.grid_rotation);
    GuiLabel((Rectangle) {x + w - 35, y, 35, 20}, rotText);
    y += 24;

    // Centerline lock: forces grid_origin's cross-axis to 0 so the grid is
    // symmetric across the car's centerline (mesh is auto-centered at X=0/Z=0).
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Lock to centerline", &app->snap.lock_to_centerline);
    y += 24;

    if (app->snap.lock_to_centerline) {
        GuiLabel((Rectangle) {x, y, 70, 20}, "Width axis:");
        GuiToggleGroup((Rectangle) {x + 75, y, 40, 20}, "X;Z", &app->snap.centerline_axis);
        y += 24;
    }

    // Set Grid Origin button
    const char *originBtnText = app->snap.setting_grid_origin ? "[Click Mesh]" : "Set Grid Origin";
    if (GuiButton((Rectangle) {x, y, w, 25}, originBtnText)) {
        app->snap.setting_grid_origin = !app->snap.setting_grid_origin;
        if (app->snap.setting_grid_origin) {
            if (app->snap.lock_to_centerline) {
                SetStatus(app, "Click on mesh to set grid origin (locked to %s=0)",
                          app->snap.centerline_axis == 0 ? "X" : "Z");
            } else {
                SetStatus(app, "Click on mesh to set grid origin");
            }
        }
    }
    y += 28;

    // Show current origin coordinates (or setup requirement)
    char originText[64];
    if (app->snap.grid_configured) {
        snprintf(originText, sizeof(originText), "Origin: (%.2f, %.2f, %.2f)",
                 app->snap.grid_origin.x, app->snap.grid_origin.y, app->snap.grid_origin.z);
    } else {
        snprintf(originText, sizeof(originText), "Origin: not set (required for auto-layout)");
    }
    GuiLabel((Rectangle) {x, y, w, 20}, originText);
    y += 25;

    // Module section
    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {x, y, w, 20}, "MODULES");
    y += 25;

    // Create module from current cells
    static char moduleNameText[MAX_MODULE_NAME] = "Module1";
    static bool moduleNameEdit = false;

    GuiLabel((Rectangle) {x, y, w, 20}, "Create from cells:");
    y += 22;

    if (GuiTextBox((Rectangle) {x, y, w - 60, 22}, moduleNameText, MAX_MODULE_NAME, moduleNameEdit)) {
        moduleNameEdit = !moduleNameEdit;
    }
    if (moduleNameEdit) app->gui_text_editing = true;

    if (GuiButton((Rectangle) {x + w - 55, y, 55, 22}, "Create")) {
        if (strlen(moduleNameText) > 0 && app->cell_count > 0) {
            CreateModuleFromCells(app, moduleNameText);
            // Generate next module name
            static int moduleNum = 2;
            snprintf(moduleNameText, sizeof(moduleNameText), "Module%d", moduleNum++);
        }
    }
    y += 27;

    // List saved modules
    if (app->module_count > 0) {
        GuiLabel((Rectangle) {x, y, w, 20}, "Saved modules:");
        y += 22;

        // Simple list (show up to 5 modules)
        for (int i = 0; i < app->module_count && i < 5; i++) {
            CellModule *mod = &app->modules[i];
            char modLabel[128];
            snprintf(modLabel, sizeof(modLabel), "%s (%d cells)", mod->name, mod->cell_count);

            bool selected = (app->selected_module == i);
            if (GuiToggle((Rectangle) {x, y, w - 30, 20}, modLabel, &selected)) {
                app->selected_module = selected ? i : -1;
            }

            // Delete button
            if (GuiButton((Rectangle) {x + w - 25, y, 25, 20}, "X")) {
                DeleteModule(app, i);
                if (app->selected_module == i)
                    app->selected_module = -1;
            }
            y += 22;
        }

        if (app->module_count > 5) {
            char moreText[32];
            snprintf(moreText, sizeof(moreText), "...and %d more", app->module_count - 5);
            GuiLabel((Rectangle) {x, y, w, 20}, moreText);
            y += 22;
        }

        // Place selected module button
        if (app->selected_module >= 0) {
            if (GuiButton((Rectangle) {x, y, w, 25}, "Place Selected Module")) {
                app->placing_module = true;
            }
            y += 28;
        }
    } else {
        GuiLabel((Rectangle) {x, y, w, 20}, "No saved modules");
        y += 22;
    }

    // Reload modules button
    if (GuiButton((Rectangle) {x, y, w, 22}, "Reload Modules")) {
        LoadAllModules(app);
    }
    y += 27;

    // Auto-layout section
    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {x, y, w, 20}, "AUTO-LAYOUT");
    y += 25;

    // Target area
    GuiLabel((Rectangle) {x, y, 80, 20}, "Target area:");
    static char areaText[16] = "1.0";
    static bool areaEditMode = false;
    static float lastArea = 1.0f;

    if (!areaEditMode && app->auto_layout.target_area != lastArea) {
        snprintf(areaText, sizeof(areaText), "%.2f", app->auto_layout.target_area);
        lastArea = app->auto_layout.target_area;
    }

    if (GuiTextBox((Rectangle) {x + 85, y, 60, 20}, areaText, 16, areaEditMode)) {
        areaEditMode = !areaEditMode;
        if (!areaEditMode) {
            float newArea = atof(areaText);
            if (newArea > 0) {
                app->auto_layout.target_area = newArea;
                lastArea = newArea;
            } else {
                snprintf(areaText, sizeof(areaText), "%.2f", app->auto_layout.target_area);
            }
        }
    }
    if (areaEditMode) app->gui_text_editing = true;
    GuiLabel((Rectangle) {x + 150, y, 30, 20}, "m2");
    y += 24;

    // Surface angle constraints
    GuiLabel((Rectangle) {x, y, w, 20}, "Surface angle (from horizontal):");
    y += 20;

    GuiLabel((Rectangle) {x, y, 30, 20}, "Min:");
    GuiSlider((Rectangle) {x + 35, y, w - 80, 20}, NULL, NULL, &app->auto_layout.min_normal_angle, 0, 90);
    char minAngleText[16];
    snprintf(minAngleText, sizeof(minAngleText), "%.0f", app->auto_layout.min_normal_angle);
    GuiLabel((Rectangle) {x + w - 40, y, 40, 20}, minAngleText);
    y += 22;

    GuiLabel((Rectangle) {x, y, 30, 20}, "Max:");
    GuiSlider((Rectangle) {x + 35, y, w - 80, 20}, NULL, NULL, &app->auto_layout.max_normal_angle, 0, 90);
    char maxAngleText[16];
    snprintf(maxAngleText, sizeof(maxAngleText), "%.0f", app->auto_layout.max_normal_angle);
    GuiLabel((Rectangle) {x + w - 40, y, 40, 20}, maxAngleText);
    y += 24;

    // Optimization toggle
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Optimize for min occlusion", &app->auto_layout.optimize_occlusion);
    y += 24;

    // Preview surface toggle
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Preview valid surfaces", &app->auto_layout.preview_surface);
    y += 24;

    // Auto-layout now always follows the snap grid configuration.
    GuiLabel((Rectangle) {x, y, w, 20}, "Uses snap grid (size/origin/rotation)");
    y += 22;

    // Height constraint section
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Limit height (exclude canopy)", &app->auto_layout.use_height_constraint);
    y += 22;

    if (app->auto_layout.use_height_constraint) {
        // Auto-detect checkbox
        GuiCheckBox((Rectangle) {x, y, 20, 20}, "Auto-detect shell top", &app->auto_layout.auto_detect_height);
        y += 22;

        if (!app->auto_layout.auto_detect_height) {
            // Button to enter visual editing mode
            if (GuiButton((Rectangle) {x, y, w, 25}, "Set Bounds Visually")) {
                RunHeightBoundsEditor(app);
            }
            y += 28;

            // Manual sliders
            float y_min_bound = app->mesh_loaded ? app->mesh_bounds.min.y : 0.0f;
            float y_max_bound = app->mesh_loaded ? app->mesh_bounds.max.y : 10.0f;

            GuiLabel((Rectangle) {x, y, 60, 20}, "Min height:");
            GuiSlider((Rectangle) {x + 65, y, w - 110, 20}, NULL, NULL, &app->auto_layout.min_height, y_min_bound,
                      y_max_bound);
            char minHText[16];
            snprintf(minHText, sizeof(minHText), "%.2f", app->auto_layout.min_height);
            GuiLabel((Rectangle) {x + w - 40, y, 40, 20}, minHText);
            y += 22;

            GuiLabel((Rectangle) {x, y, 60, 20}, "Max height:");
            GuiSlider((Rectangle) {x + 65, y, w - 110, 20}, NULL, NULL, &app->auto_layout.max_height, y_min_bound,
                      y_max_bound);
            char maxHText[16];
            snprintf(maxHText, sizeof(maxHText), "%.2f", app->auto_layout.max_height);
            GuiLabel((Rectangle) {x + w - 40, y, 40, 20}, maxHText);
            y += 24;
        } else {
            // Show current detected range (read-only)
            char rangeText[64];
            snprintf(rangeText, sizeof(rangeText), "Range: %.2f - %.2f m", app->auto_layout.min_height,
                     app->auto_layout.max_height);
            GuiLabel((Rectangle) {x, y, w, 20}, rangeText);
            y += 24;
        }
    }

    y += 4;

    // Run auto-layout button
    if (app->auto_layout_running) {
        // Progress bar
        float progress = (float) app->auto_layout_progress;
        GuiProgressBar((Rectangle) {x, y, w, 25}, NULL, NULL, &progress, 0, 100);
        y += 28;
    } else {
        if (GuiButton((Rectangle) {x, y, w, 25}, "Run Auto-Layout")) {
            RunAutoLayout(app);
        }
        y += 28;
    }

    return y;
}

int DrawWiringPanel(AppState *app, int x, int y, int w) {
    GuiLabel((Rectangle) {x, y, w, 20}, "SPEC SHEET");
    y += 22;

    // Build-document export: layout + string order + polarity + diode junctions
    if (GuiButton((Rectangle) {x, y, w, 25}, "#02#Export Spec Sheet (SVG)")) {
        char path[MAX_PATH_LENGTH] = {0};
        if (SaveSvgDialog(path, MAX_PATH_LENGTH)) {
            if (ExportArraySpecSVG(app, path)) {
                SetStatus(app, "Exported array spec: %s", path);
            } else {
                SetStatus(app, "Spec export failed (no cells, or file not writable)");
            }
        }
    }
    y += 30;

    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 10;

    GuiLabel((Rectangle) {x, y, w, 20}, "WIRING");
    y += 25;

    GuiLabel((Rectangle) {x, y, w, 40}, "Click cells to add to string\nRight-click to end string");
    y += 45;

    if (GuiButton((Rectangle) {x, y, w, 25}, "Group Select Cells")) {
        RunGroupCellSelect(app);
    }
    y += 30;

    char stringInfo[64];
    snprintf(stringInfo, sizeof(stringInfo), "Strings: %d", app->string_count);
    GuiLabel((Rectangle) {x, y, w, 20}, stringInfo);
    y += 22;

    if (app->active_string_id >= 0) {
        // Find active string cell count
        int cellCount = 0;
        for (int s = 0; s < app->string_count; s++) {
            if (app->strings[s].id == app->active_string_id) {
                cellCount = app->strings[s].cell_count;
                break;
            }
        }
        snprintf(stringInfo, sizeof(stringInfo), "Current: #%d (%d cells)", app->active_string_id, cellCount);
    } else {
        snprintf(stringInfo, sizeof(stringInfo), "Current: None");
    }
    GuiLabel((Rectangle) {x, y, w, 20}, stringInfo);
    y += 25;

    int bw = (w - 4) / 2;
    if (GuiButton((Rectangle) {x, y, bw, 25}, "New (N)")) {
        StartNewString(app);
    }
    if (GuiButton((Rectangle) {x + bw + 4, y, bw, 25}, "End (E)")) {
        EndCurrentString(app);
    }
    y += 30;

    if (GuiButton((Rectangle) {x, y, w, 25}, "Undo Last Cell (Ctrl+Z)")) {
        UndoLastCellInString(app);
    }
    y += 30;

    if (GuiButton((Rectangle) {x, y, w, 25}, "Clear All Wiring")) {
        ClearAllWiring(app);
    }
    y += 35;

    // Bypass Diodes section
    GuiLabel((Rectangle) {x, y, w, 20}, "BYPASS DIODES");
    y += 22;

    GuiLabel((Rectangle) {x, y, w, 30}, "Click cell to start,\nclick another to bypass segment");
    y += 35;

    char diodeInfo[64];
    snprintf(diodeInfo, sizeof(diodeInfo), "Bypass Diodes: %d", app->bypass_diode_count);
    GuiLabel((Rectangle) {x, y, w, 20}, diodeInfo);
    y += 22;

    // Toggle bypass diode placement mode
    const char *bypassBtnText = app->placing_bypass_diode ? "[Active] Place Diode" : "Place Bypass Diode";
    if (GuiButton((Rectangle) {x, y, w, 25}, bypassBtnText)) {
        app->placing_bypass_diode = !app->placing_bypass_diode;
        app->bypass_diode_start_cell = -1; // Reset selection
    }
    y += 28;

    // Show selection status when placing
    if (app->placing_bypass_diode) {
        if (app->bypass_diode_start_cell >= 0) {
            snprintf(diodeInfo, sizeof(diodeInfo), "Start cell: #%d (click end)", app->bypass_diode_start_cell);
        } else {
            snprintf(diodeInfo, sizeof(diodeInfo), "Click first cell...");
        }
        GuiLabel((Rectangle) {x, y, w, 20}, diodeInfo);
        y += 22;
    }

    if (GuiButton((Rectangle) {x, y, w, 25}, "Clear All Bypass Diodes")) {
        ClearAllBypassDiodes(app);
    }
    y += 30;

    GuiLabel((Rectangle) {x, y, 90, 20}, "Marker size:");
    GuiSlider((Rectangle) {x + 95, y, w - 95, 20}, NULL, NULL, &app->bypass_marker_scale, 0.5f, 4.0f);
    y += 24;

    return y;
}

// Multi-line info text in a smaller font, word-wrapped to the panel width
// (continuation lines indented); advances *y by the lines drawn
static void InfoText(int x, int *y, int w, const char *text) {
    int size = GuiGetStyle(DEFAULT, TEXT_SIZE);
    GuiSetStyle(DEFAULT, TEXT_SIZE, 15);
    Font font = GuiGetFont();
    float spacing = (float)GuiGetStyle(DEFAULT, TEXT_SPACING);
    const int lh = 17;
    float maxw = (float)w - 6;
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        int pos = 0;
        bool first = true;
        do {
            const char *indent = first ? "" : "  ";
            int fit = len - pos;
            char line[600];
            for (;;) {
                snprintf(line, sizeof(line), "%s%.*s", indent, fit, p + pos);
                if (fit <= 1 || MeasureTextEx(font, line, 15, spacing).x <= maxw) break;
                // back up to the previous space or comma
                int k = fit - 1;
                while (k > 1 && p[pos + k - 1] != ' ' && p[pos + k - 1] != ',') k--;
                fit = k > 1 ? k : fit - 1;
            }
            GuiLabel((Rectangle) {x, *y, w, lh}, line);
            *y += lh;
            pos += fit;
            while (pos < len && p[pos] == ' ') pos++;
            first = false;
        } while (pos < len);
        if (!e) break;
        p = e + 1;
    }
    GuiSetStyle(DEFAULT, TEXT_SIZE, size);
    *y += 4;
}

static void SectionHeader(int x, int *y, int w, const char *title) {
    GuiLine((Rectangle) {x, *y, w, 1}, NULL);
    *y += 8;
    GuiLabel((Rectangle) {x, *y, w, 20}, title);
    *y += 22;
}

// Single-instant check and one-day sim (advanced: the route tools above cover the race)
static int DrawInstantAndDayTools(AppState *app, int x, int y, int w) {
    SectionHeader(x, &y, w, "SINGLE INSTANT (ANY PLACE)");

    static FloatFieldState g_lat, g_lon, g_heading;
    FloatField(app, x, y, "Lat:", &g_lat, &app->sim_settings.latitude, 1.0f, -90.0f, 90.0f, "deg");
    y += 24;
    FloatField(app, x, y, "Lon:", &g_lon, &app->sim_settings.longitude, 1.0f, -180.0f, 180.0f, "deg");
    y += 24;
    // Car compass heading (rotates the sun around the car; 0 N, 90 E, 180 S)
    FloatField(app, x, y, "Heading:", &g_heading, &app->sim_settings.heading, 1.0f, 0.0f, 360.0f, "deg");
    y += 24;
    GuiLabel((Rectangle) {x, y, 60, 20}, "Month:");
    GuiSpinner((Rectangle) {x + 65, y, w - 65, 20}, NULL, &app->sim_settings.month, 1, 12, false);
    y += 24;
    GuiLabel((Rectangle) {x, y, 60, 20}, "Day:");
    GuiSpinner((Rectangle) {x + 65, y, w - 65, 20}, NULL, &app->sim_settings.day, 1, 31, false);
    y += 24;
    static FloatFieldState g_irr, g_ambient;
    FloatField(app, x, y, "Irrad.:", &g_irr, &app->sim_settings.irradiance, 1.0f, 0.0f, 2000.0f, "W/m2");
    y += 24;
    FloatField(app, x, y, "Ambient:", &g_ambient, &app->sim_settings.ambient_temp, 1.0f, -20.0f, 60.0f, "C");
    y += 24;

    GuiLabel((Rectangle) {x, y, 50, 20}, "Hour:");
    static float lastHour = 12.0f;
    GuiSlider((Rectangle) {x + 55, y, w - 90, 20}, "0", NULL, &app->sim_settings.hour, 0, 24);
    char hourText[8];
    snprintf(hourText, sizeof(hourText), "%.1f", app->sim_settings.hour);
    GuiLabel((Rectangle) {x + w - 30, y, 30, 20}, hourText);
    if (app->sim_settings.hour != lastHour && app->cell_count > 0) {
        RunStaticSimulation(app);
        lastHour = app->sim_settings.hour;
    }
    y += 25;
    if (GuiButton((Rectangle) {x, y, w, 25}, "#04#Run Instant Simulation")) {
        app->time_sim_run = false;
        RunStaticSimulation(app);
    }
    y += 30;

    if (app->sim_run && !app->time_sim_run) {
        char b[512];
        int total_bypassed = 0;
        for (int s = 0; s < app->string_count; s++)
            total_bypassed += app->strings[s].bypassed_count;
        int l = snprintf(b, sizeof(b), "Power %.1f W, shaded %.1f%%\nSun alt %.1f, az %.1f deg\nBypassed cells: %d\n",
                         app->sim_results.total_power, app->sim_results.shaded_percentage, app->sim_results.sun_altitude,
                         app->sim_results.sun_azimuth, total_bypassed);
        if (app->sim_settings.mppt_type != MPPT_NONE)
            l += snprintf(b + l, sizeof(b) - l, "Into battery: %.1f W\n", app->sim_results.net_power);
        l += snprintf(b + l, sizeof(b) - l, "Diodes %.2f W fwd + %.2f W leak\n", app->sim_results.diode_cond_w,
                      app->sim_results.diode_leak_w);
        if (app->sim_results.hotspot_cell_id >= 0)
            l += snprintf(b + l, sizeof(b) - l, "Hotspot %.1f W in cell %d\n", app->sim_results.hotspot_w,
                          app->sim_results.hotspot_cell_id);
        if (app->sim_settings.wire_mohm_per_m > 0)
            l += snprintf(b + l, sizeof(b) - l, "Wiring loss %.2f W\n", app->sim_results.wire_loss_w);
        if (app->sim_results.diode_vr_violations > 0)
            l += snprintf(b + l, sizeof(b) - l, "WARN: %d segment(s) exceed diode Vr\n",
                          app->sim_results.diode_vr_violations);
        if (app->sim_results.diode_segments_ignored > 0)
            l += snprintf(b + l, sizeof(b) - l, "WARN: %d overlapping diode(s) ignored\n",
                          app->sim_results.diode_segments_ignored);
        for (int s = 0; s < app->string_count && s < 8 && l < (int)sizeof(b); s++) {
            CellString *str = &app->strings[s];
            l += snprintf(b + l, sizeof(b) - l, " S%d: %.0f V, %.1f W\n", str->id, str->string_voltage,
                          app->sim_settings.mppt_type != MPPT_NONE ? str->net_power : str->total_power);
        }
        InfoText(x, &y, w, b);
    }
    if (app->sim_run) {
        GuiLabel((Rectangle) {x, y, w, 20}, "Cell Color Mode:");
        y += 20;
        g_vismode_dropdown_y = y; // drawn last in DrawGUI
        y += 28;
    }

    SectionHeader(x, &y, w, "ONE DAY, ALL HEADINGS");
    GuiLabel((Rectangle) {x, y, w, 20}, "Time samples:");
    static int timeSamples = 48;
    GuiSpinner((Rectangle) {x + 110, y, 80, 20}, NULL, &timeSamples, 12, 96, false);
    y += 24;
    GuiLabel((Rectangle) {x, y, w, 20}, "Heading samples:");
    static int headingSamples = 12;
    GuiSpinner((Rectangle) {x + 110, y, 80, 20}, NULL, &headingSamples, 4, 36, false);
    y += 26;
    if (GuiButton((Rectangle) {x, y, w, 25}, "#131#Run Daily Simulation")) RunTimeSimulationAnimated(app);
    y += 30;
    if (app->time_sim_run) {
        char b[256];
        snprintf(b, sizeof(b), "Day: %.0f Wh, avg %.0f W, peak %.0f W\nAvg shaded %.1f%%\nDiodes %.1f Wh fwd + %.2f Wh leak",
                 app->time_sim_results.total_energy_wh, app->time_sim_results.average_power_w,
                 app->time_sim_results.peak_power_w, app->time_sim_results.average_shaded_pct,
                 app->time_sim_results.diode_cond_wh, app->time_sim_results.diode_leak_wh);
        InfoText(x, &y, w, b);
    }
    return y;
}

int DrawSimulationPanel(AppState *app, int x, int y, int w) {
    RouteSimSettings *rs = &app->route_settings;

    // ---- What will be simulated ----
    GuiLabel((Rectangle) {x, y, w, 20}, "ROUTE: DARWIN - ADELAIDE");
    y += 22;
    {
        char b[512];
        int diodes = app->bypass_diode_count;
        int wired = 0;
        for (int s = 0; s < app->string_count; s++)
            wired += app->strings[s].cell_count;
        int l = snprintf(b, sizeof(b), "Route: %s\n",
                         app->route_path[0] ? GetFileName(app->route_path) : "built-in GPX track, 3024 km");
        if (rs->use_log) l += snprintf(b + l, sizeof(b) - l, "Plan: %s\n", RoutePlanDescription(app));
        else l += snprintf(b + l, sizeof(b) - l, "Speed: constant %.0f km/h\n", rs->speed_kmh);
        l += snprintf(b + l, sizeof(b) - l, "Weather: %s\n",
                      rs->use_weather ? "NASA clear sky, 2005-24 mean" : "simple clear-sky model");
        snprintf(b + l, sizeof(b) - l, "Array: %d cells, %d strings (%d wired)\nDiodes: %d x %s", app->cell_count,
                 app->string_count, wired, diodes, DIODE_MODELS[app->sim_settings.diode_model].short_name);
        InfoText(x, &y, w, b);
    }

    // ---- The two actions ----
    if (GuiButton((Rectangle) {x, y, w, 34}, "#131#Route power")) RunRouteSimulation(app);
    y += 38;
    if (GuiButton((Rectangle) {x, y, w, 34}, "#79#Optimise bypass diodes")) RunDiodeOptimizer(app);
    y += 38;
    GuiLabel((Rectangle) {x, y, 90, 20}, "Max diodes:");
    static bool maxdEdit = false;
    if (GuiSpinner((Rectangle) {x + 95, y, w - 95, 20}, NULL, &app->diode_opt.max_diodes, 0, MAX_BYPASS_DIODES,
                   maxdEdit))
        maxdEdit = !maxdEdit;
    if (maxdEdit) app->gui_text_editing = true;
    y += 24;
    InfoText(x, &y, w, "Optimiser replaces all diodes on the\nwired strings. Keep a layout with\nImport tab > Save Project.");

    // ---- Results ----
    RouteSimResults *rr = &app->route_results;
    if (rr->valid) {
        SectionHeader(x, &y, w, "ROUTE RESULT");
        char b[640];
        int l = snprintf(b, sizeof(b), "Into battery: %.0f Wh in %d days\n", rr->total_wh, rr->days);
        l += snprintf(b + l, sizeof(b) - l, " driving %.0f, stops %.0f\n charging %.0f Wh\n", rr->drive_wh, rr->stop_wh,
                      rr->static_wh);
        l += snprintf(b + l, sizeof(b) - l, "Per day (Wh):");
        for (int d = 0; d < rr->days && d < ROUTE_MAX_DAYS && l < (int)sizeof(b); d++)
            l += snprintf(b + l, sizeof(b) - l, " %.0f", rr->day_wh[d]);
        l += snprintf(b + l, sizeof(b) - l, "\n");
        if (!rr->used_plan && l < (int)sizeof(b))
            l += snprintf(b + l, sizeof(b) - l, "%s day %d %02d:%02d, %.0f km\n", rr->finished ? "Finish" : "Stopped",
                          rr->days, (int)rr->finish_hour, (int)((rr->finish_hour - (int)rr->finish_hour) * 60), rr->km);
        if (l < (int)sizeof(b))
            l += snprintf(b + l, sizeof(b) - l, "Peak %.0f W, hotspot %.1f W\nDiode loss %.1f Wh fwd + %.2f leak\n",
                          rr->peak_w, rr->max_hotspot_w, rr->diode_cond_wh, rr->diode_leak_wh);
        if (rr->has_ref && l < (int)sizeof(b))
            snprintf(b + l, sizeof(b) - l, "Plan's own solar estimate: %.0f Wh\n", rr->ref_total_wh);
        InfoText(x, &y, w, b);
    }
    if (app->diode_opt_report[0]) {
        SectionHeader(x, &y, w, "DIODE OPTIMISER");
        InfoText(x, &y, w, app->diode_opt_report);
    }

    // ---- Advanced ----
    GuiLine((Rectangle) {x, y, w, 1}, NULL);
    y += 8;
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Show advanced settings", &app->sim_show_advanced);
    y += 28;
    if (!app->sim_show_advanced) return y;

    SectionHeader(x, &y, w, "RACE SCENARIO");
    int mode = rs->use_log ? 0 : 1;
    GuiToggleGroup((Rectangle) {x, y, (w - 2) / 2, 22}, "Race plan;Constant speed", &mode);
    rs->use_log = mode == 0;
    y += 26;
    float bw2 = (w - 4) / 2.0f;
    if (rs->use_log) {
        if (GuiButton((Rectangle) {x, y, bw2, 22}, "Load plan CSV")) {
            char path[MAX_PATH_LENGTH] = {0};
            if (OpenFileDialog(path, MAX_PATH_LENGTH, NULL)) {
                if (LoadRouteLogCSV(app, path)) SetStatus(app, "Race plan loaded: %d rows", app->route_log_count);
                else SetStatus(app, "Could not read plan (simtool speed_vs_time.csv or hourly race log)");
            }
        }
        if (GuiButton((Rectangle) {x + bw2 + 4, y, bw2, 22}, "Built-in plan")) {
            LoadRouteLogCSV(app, NULL);
            SetStatus(app, "Using the built-in race plan");
        }
        y += 26;
    } else {
        static FloatFieldState g_rspeed;
        FloatField(app, x, y, "Speed:", &g_rspeed, &rs->speed_kmh, 1.0f, 10.0f, 150.0f, "km/h");
        y += 24;
        if (GuiButton((Rectangle) {x, y, w, 22}, "Compare 70/80/90 km/h + plan")) RunRouteSpeedSweep(app);
        y += 26;
        if (app->route_report[0]) InfoText(x, &y, w, app->route_report);
    }
    if (GuiButton((Rectangle) {x, y, bw2, 22}, "Load route CSV")) {
        char path[MAX_PATH_LENGTH] = {0};
        if (OpenFileDialog(path, MAX_PATH_LENGTH, NULL)) {
            if (LoadRouteCSV(app, path)) SetStatus(app, "Route loaded: %d points", app->route_point_count);
            else SetStatus(app, "Could not read route CSV (lat,lon per line)");
        }
    }
    if (GuiButton((Rectangle) {x + bw2 + 4, y, bw2, 22}, "Built-in route")) LoadRouteCSV(app, NULL);
    y += 26;
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "NASA clear-sky weather", &rs->use_weather);
    y += 24;
    if (!rs->use_weather) {
        static FloatFieldState g_irr2, g_amb2;
        FloatField(app, x, y, "Irrad.:", &g_irr2, &app->sim_settings.irradiance, 1.0f, 0.0f, 2000.0f, "W/m2");
        y += 24;
        FloatField(app, x, y, "Ambient:", &g_amb2, &app->sim_settings.ambient_temp, 1.0f, -20.0f, 60.0f, "C");
        y += 24;
    }
    GuiCheckBox((Rectangle) {x, y, 20, 20}, "Charging windows (parked)", &rs->static_charging);
    y += 24;
    static FloatFieldState g_rtilt, g_rstep;
    FloatField(app, x, y, "Tilt max:", &g_rtilt, &rs->tilt_max_deg, 1.0f, 0.0f, 90.0f, "deg");
    y += 24;
    FloatField(app, x, y, "Step:", &g_rstep, &rs->step_min, 1.0f, 1.0f, 120.0f, "min");
    y += 26;

    SectionHeader(x, &y, w, "ELECTRICAL");
    GuiLabel((Rectangle) {x, y, 50, 20}, "MPPT:");
    GuiToggleGroup((Rectangle) {x + 55, y, (w - 55 - 4) / 3, 20}, "None;Photon;TPEE", &app->sim_settings.mppt_type);
    y += 24;
    if (app->sim_settings.mppt_type != MPPT_NONE) {
        static FloatFieldState g_vbatt, g_vinmin;
        FloatField(app, x, y, "Battery:", &g_vbatt, &app->sim_settings.battery_voltage, 1.0f, 12.0f, 1000.0f, "V");
        y += 24;
        FloatField(app, x, y, "Vin min:", &g_vinmin, &app->sim_settings.mppt_vin_min, 1.0f, 0.0f, 500.0f, "V");
        y += 24;
        if (app->sim_settings.mppt_type == MPPT_TPEE) {
            float vb = app->sim_settings.battery_voltage;
            InfoText(x, &y, w,
                     (vb < 30.0f || vb > 175.0f) ? "SEC-B175-10A: battery must be 30-175 V"
                                                 : "SEC-B175-10A: Vin 6 V-0.97 Vbatt, 10 A max");
        }
    }
    static char diodeNames[256] = {0};
    if (!diodeNames[0]) {
        for (int i = 0; i < DIODE_MODEL_COUNT; i++) {
            if (i) strncat(diodeNames, ";", sizeof(diodeNames) - strlen(diodeNames) - 1);
            strncat(diodeNames, DIODE_MODELS[i].short_name, sizeof(diodeNames) - strlen(diodeNames) - 1);
        }
    }
    GuiLabel((Rectangle) {x, y, 55, 20}, "Diode:");
    GuiComboBox((Rectangle) {x + 55, y, w - 55, 20}, diodeNames, &app->sim_settings.diode_model);
    y += 24;
    static FloatFieldState g_mingain;
    FloatField(app, x, y, "Min gain:", &g_mingain, &app->diode_opt.min_gain_wh, 1.0f, 0.0f, 1000.0f, "Wh per diode");
    y += 24;
    static FloatFieldState g_wire_r, g_wire_lead;
    FloatField(app, x, y, "Wire R:", &g_wire_r, &app->sim_settings.wire_mohm_per_m, 1.0f, 0.0f, 1000.0f, "mOhm/m");
    y += 24;
    FloatField(app, x, y, "Leads:", &g_wire_lead, &app->sim_settings.wire_lead_m, 1.0f, 0.0f, 100.0f, "m/str");
    y += 24;
    // Cell reverse-bias branch (Bishop model) - placeholders until reverse I-V is measured
    static FloatFieldState g_rsh, g_vbr, g_reva, g_revm;
    FloatField(app, x, y, "Rev Rsh:", &g_rsh, &app->sim_settings.rev_rsh, 1.0f, 0.1f, 100000.0f, "ohm");
    y += 24;
    FloatField(app, x, y, "Rev Vbr:", &g_vbr, &app->sim_settings.rev_vbr, 1.0f, 0.5f, 100.0f, "V");
    y += 24;
    FloatField(app, x, y, "Rev a:", &g_reva, &app->sim_settings.rev_a, 1.0f, 0.0f, 10.0f, "");
    y += 24;
    FloatField(app, x, y, "Rev m:", &g_revm, &app->sim_settings.rev_m, 1.0f, 0.5f, 10.0f, "");
    y += 26;

    return DrawInstantAndDayTools(app, x, y, w);
}
void DrawStatusBar(AppState *app) {
    int y = app->screen_height - 25;

    DrawRectangle(0, y, app->screen_width, 25, (Color) {220, 220, 220, 255});
    DrawLine(0, y, app->screen_width, y, DARKGRAY);

    // Status message
    GuiLabel((Rectangle) {10, y + 3, app->screen_width - 200, 20}, app->status_msg);

    // Mode indicator
    const char *modeNames[] = {"IMPORT", "CELLS", "WIRING", "SIMULATE"};
    char modeText[32];
    snprintf(modeText, sizeof(modeText), "Mode: %s", modeNames[app->mode]);
    GuiLabel((Rectangle) {app->screen_width - 150, y + 3, 140, 20}, modeText);
}
