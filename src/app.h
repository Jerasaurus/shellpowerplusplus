#ifndef APP_H
#define APP_H

#include <stdbool.h>
#include "raylib.h"
#include "raymath.h"
#include "simulation/iv_trace.h"

//------------------------------------------------------------------------------
// Constants
//------------------------------------------------------------------------------
#define MAX_CELLS 1000
#define MAX_STRINGS 50
#define MAX_CELLS_PER_STRING 500
#define MAX_PATH_LENGTH 512
#define MAX_MODULES 50
#define MAX_CELLS_PER_MODULE 100
#define MAX_MODULE_NAME 64
#define MODULES_DIRECTORY "modules"
#define MAX_BYPASS_DIODES 100
#define MAX_USER_PRESETS 10
#define MAX_PRESET_NAME 40
#define USER_PRESETS_FILE "user_presets.txt"

#define CELL_SURFACE_OFFSET 0.002f // Offset above mesh surface
#define MIN_CELL_DISTANCE_FACTOR 0.95f // Per-axis fraction of cell dims: <1 so gap-adjacent placement is allowed
#define MIN_UPWARD_NORMAL 0.3f

//------------------------------------------------------------------------------
// Colors
//------------------------------------------------------------------------------
#define COLOR_MESH (Color){204, 204, 204, 230}
#define COLOR_CELL_UNWIRED (Color){51, 102, 204, 230}
#define COLOR_CELL_SHADED (Color){128, 128, 128, 230}
#define COLOR_BACKGROUND (Color){245, 245, 245, 255}
#define COLOR_PANEL (Color){230, 230, 230, 255}

//------------------------------------------------------------------------------
// Enums
//------------------------------------------------------------------------------
typedef enum { MODE_IMPORT = 0, MODE_CELL_PLACEMENT, MODE_WIRING, MODE_SIMULATION } AppMode;

// Visualization modes for cells after simulation
typedef enum {
    VIS_MODE_STRING_COLOR = 0,   // Color by string power (green=max, red=low)
    VIS_MODE_CELL_FLUX,          // Color by cell irradiance flux (red=low, green=high)
    VIS_MODE_CELL_CURRENT,       // Color by cell current output
    VIS_MODE_SHADING,            // Show shaded vs unshaded
    VIS_MODE_BYPASS              // Highlight bypassed cells
} CellVisMode;

//------------------------------------------------------------------------------
// Data Structures
//------------------------------------------------------------------------------

// Solar cell preset specifications
typedef struct {
    char name[MAX_PRESET_NAME];
    float width; // meters
    float height; // meters
    float efficiency; // 0-1
    float voc; // Open circuit voltage at STC
    float isc; // Short circuit current at STC
    float vmp; // Voltage at max power
    float imp; // Current at max power
    float n_ideal; // Diode ideality factor (typically 1.0-1.5)
    float series_r; // Series resistance (ohms)
    float bypass_v_drop; // Bypass diode forward voltage drop
} CellPreset;

// Individual solar cell instance
typedef struct {
    int id;
    Vector3 local_position; // Position in mesh-local coordinates (before transform)
    Vector3 local_tangent;
    Vector3 local_normal; // Normal in mesh-local coordinates
    float surface_lift; // Offset above surface (m) so the quad clears concave shell; 0 = default
    int string_id; // -1 = unwired
    int order_in_string; // Order within string for series connection
    bool has_bypass_diode;
    bool is_shaded;
    bool is_bypassed; // True if bypass diode is conducting
    float power_output; // Calculated during simulation
    float current_output; // Photo-generated current at current conditions
    float voltage_output; // Cell voltage at operating point
} SolarCell;

// A string of series-connected cells
typedef struct {
    int id;
    Color color;
    int cell_ids[MAX_CELLS_PER_STRING];
    int cell_count;
    float total_power; // String power output (W) - with series constraints
    float total_energy_wh;
    float string_current; // Operating current of entire string (A)
    float string_voltage; // Total string voltage (V)
    int bypassed_count;   // Number of cells being bypassed
    float power_ideal;    // Power if all cells were in full sun
    float boost_ratio;    // VBattery / string Vmp (per-string MPPT)
    float mppt_eff;       // Converter efficiency at that boost ratio
    float net_power;      // total_power * mppt_eff (into the battery)
    float wire_jumper_m;  // Wire length between non-adjacent consecutive cells (m)
    float wire_res_ohm;   // Lumped wiring resistance used by the sim (ohm)
    float wire_loss_w;    // I^2 R wiring loss at the string's operating point (W)
    float diode_loss_w;   // bypass diode conduction + leakage loss at the operating point (W)
    float hotspot_w;      // largest power dissipated in one reverse-biased cell (W)
} CellString;

// Bypass diode segment - bypasses cells between start and end (inclusive)
typedef struct {
    int id;
    int string_id;          // Which string this diode is on
    int start_cell_id;      // First cell in bypassed segment
    int end_cell_id;        // Last cell in bypassed segment
    bool is_conducting;     // True if diode is active (bypassing cells)
    float voltage_drop;     // Forward voltage drop when conducting
} BypassDiode;

// Cell template within a module (relative position)
typedef struct {
    Vector3 offset; // Position relative to module origin
    Vector3 normal; // Normal direction (usually up)
} CellTemplate;

// A module is a reusable pattern of cells
typedef struct {
    char name[MAX_MODULE_NAME];
    CellTemplate cells[MAX_CELLS_PER_MODULE];
    int cell_count;
    int preset_index; // Which cell preset this module uses
    float width; // Bounding width for preview
    float height; // Bounding height for preview
} CellModule;

// MPPT converter models (see MPPT_NOTES.md)
typedef enum { MPPT_NONE = 0, MPPT_PHOTON, MPPT_TPEE } MpptType;

// Simulation settings
typedef struct {
    float latitude; // degrees
    float longitude; // degrees
    // Clock time zone (hours from UTC). <= -50 = derive from longitude (old behaviour,
    // which gives +9 on the race route; NT and SA actually run on +9.5 in August).
    float tz_hours;
    int year;
    int month;
    int day;
    float hour; // 0-24 decimal hours
    float heading; // Compass direction the car's nose points (deg: 0 N, 90 E, 180 S); mesh nose = -Z
    float irradiance; // W/m^2
    int mppt_type; // MpptType: converter efficiency model per string
    float battery_voltage; // Pack voltage for boost ratio
    float mppt_vin_min; // Converter minimum input voltage (V); 0 = unconstrained
    float ambient_temp; // Ambient air temperature (C); cell temp via NOCT model
    // Wiring resistance (0 = off). Applied per string as one lumped series R:
    // (jumper length between non-adjacent consecutive cells + lead length) * R/m.
    // Copper at 20 C: 18 AWG ~21, 16 AWG ~13.2, 14 AWG ~8.3, 12 AWG ~5.2 mOhm/m.
    float wire_mohm_per_m; // Conductor resistance per metre of wire (mOhm/m)
    float wire_lead_m;     // Total length of both string leads to the MPPT, per string (m)
    // Bypass diode model (index into DIODE_MODELS, simulation/bypass_model.h) and the
    // cells' reverse-bias branch (Bishop model). Placeholders until reverse I-V is measured.
    int diode_model;
    float rev_rsh; // cell shunt resistance in reverse bias (ohm)
    float rev_vbr; // cell breakdown voltage magnitude (V)
    float rev_a;   // Bishop avalanche fraction
    float rev_m;   // Bishop avalanche exponent
} SimSettings;

// Auto-layout settings
typedef struct {
    float target_area; // Target coverage area in m^2
    float min_normal_angle; // Minimum angle from horizontal (degrees) to consider
    float max_normal_angle; // Maximum angle from horizontal (degrees)
    float surface_threshold; // Maximum angle between adjacent triangles (degrees)
    int time_samples; // Number of time samples for occlusion scoring
    bool optimize_occlusion; // Whether to optimize for minimal occlusion
    bool preview_surface; // Show surface selection preview
    bool use_height_constraint; // Enable height constraint (to exclude canopy)
    bool auto_detect_height; // Automatically find optimal height range
    float height_tolerance; // Vertical tolerance for auto-detect (default 0.1m)
    float min_height; // Minimum height for cell placement
    float max_height; // Maximum height for cell placement
    bool use_grid_layout; // Use grid-based layout instead of mesh triangles
} AutoLayoutSettings;

// Auto-wire settings
typedef struct {
    int num_strings;    // target number of strings
    int total_diodes;   // global bypass diode budget, spread optimally across strings
    int max_per_string; // electrical limit on cells per string (strings need NOT be equal)
    int orientation;    // 0 = auto (pick better by simulation), 1 = rows (along grid U), 2 = columns
} AutoWireSettings;

// Candidate position for auto-layout
typedef struct {
    Vector3 position;
    Vector3 normal;
    float occlusion_score; // 0 = no occlusion, 1 = always occluded
    bool valid;
} LayoutCandidate;

// Snap settings for cell placement
typedef struct {
    bool grid_snap_enabled; // Snap to grid
    float cell_gap; // Gap between cells along the width axis (m); grid pitch = cell dim + gap
    float cell_gap_v; // Gap along the height axis (m) - between rows
    bool align_to_surface; // Align cell orientation to surface
    bool show_grid; // Show grid overlay

    // Grid positioning
    Vector3 grid_origin; // Grid anchor point (world coordinates)
    Vector3 grid_normal; // Normal at grid origin
    float grid_rotation; // Grid rotation degrees (0-90)
    float place_rotation; // Extra per-placement rotation (deg) about the normal; R toggles 0/90

    // Centerline lock: force the cross-axis of grid_origin to 0 so the grid
    // is symmetric across the car's centerline (mesh is auto-centered at X=0/Z=0 on load).
    bool lock_to_centerline;
    int centerline_axis; // 0 = X is the car's width (snap X to 0), 1 = Z is the width (snap Z to 0)

    // Interaction state
    bool setting_grid_origin; // True when in "set origin" mode
    bool grid_configured; // True after user explicitly sets grid origin on mesh
} SnapSettings;

// Simulation results
typedef struct {
    float total_power;
    float net_power; // Wired strings' power after MPPT conversion (into battery)
    float wire_loss_w; // Total I^2 R wiring loss across strings (W, already deducted)
    float diode_cond_w;  // bypass diode forward (conduction) loss, all strings (W)
    float diode_leak_w;  // bypass diode leakage loss, all strings (W)
    float hotspot_w;     // worst single-cell reverse-bias dissipation (W)
    int hotspot_cell_id; // id of that cell (-1 = none)
    int diode_vr_violations; // segments whose open-circuit voltage exceeds the diode's rating
    int diode_segments_ignored; // partially overlapping segments skipped by the solver
    float shaded_percentage;
    int shaded_count;
    Vector3 sun_direction;
    float sun_altitude;
    float sun_azimuth;
    bool is_daytime;
} SimResults;
// Route simulation (route_sim.c): drive the Darwin-Adelaide route with road headings
#define ROUTE_PROFILE_HOURS 9 // average speed for 08-09, 09-10, ... 16-17
#define ROUTE_MAX_DAYS 8
typedef struct {
    float speed_kmh;                         // constant cruise speed
    bool use_profile;                        // use profile_kmh instead of speed_kmh
    float profile_kmh[ROUTE_PROFILE_HOURS];  // hourly average speeds (km/h), 08:00-17:00
    bool static_charging;                    // charge sunrise-08:00 and 17:00-sunset
    float tilt_max_deg;                      // static-charging roll toward the sun (0 = flat)
    bool skip_day1_morning;                  // no static charging before the Darwin start
    float tz_hours;                          // clock zone for race times (ACST = 9.5)
    float step_min;                          // time step (minutes, default 60)
    bool use_log;                            // follow the race plan (built-in or loaded) - the default
    bool use_weather;                        // NASA POWER clear-sky DNI/DHI/air temp along the route
} RouteSimSettings;

typedef struct {
    bool valid;
    bool finished;           // reached Adelaide within ROUTE_MAX_DAYS
    int days;                // race days used
    float finish_hour;       // clock time of arrival on the last day
    float km;                // distance covered
    float total_wh, drive_wh, static_wh, stop_wh; // net energy into the battery by activity
    float day_wh[ROUTE_MAX_DAYS];
    float diode_cond_wh, diode_leak_wh, max_hotspot_w;
    bool has_ref;                     // race log carried its own solar estimate
    float ref_total_wh, ref_day_wh[ROUTE_MAX_DAYS];
    bool used_plan;                   // followed a race plan (built-in or loaded)
    bool used_weather;                // irradiance/temperature from the weather data
    float peak_w;                     // highest net power seen in one step
} RouteSimResults;

// Receives each route step's per-cell irradiance (W/m2, indexed like app->cells),
// the air temperature (C) and the step length (h); returns the net power to book.
typedef float (*RouteStepSink)(void *user, const float *poa_by_cell, float ambient_c, float step_h);

// Bypass diode placement optimiser (diode_optimizer.c)
typedef struct {
    int max_diodes;          // total budget across all strings (<= MAX_BYPASS_DIODES)
    float min_gain_wh;       // stop when the next diode adds less race energy than this (Wh over the race, default 0.5)
} DiodeOptSettings;

typedef struct TimeSimResults {
    float total_energy_wh; // Total energy over the day (Watt-hours)
    float average_power_w; // Average power over daylight hours
    float peak_power_w; // Maximum instantaneous power
    float average_shaded_pct; // Average shading percentage
    float min_power_w; // Minimum power (when not zero)
    float energy_by_hour[24]; // Energy breakdown by hour (optional)
    float diode_cond_wh; // bypass diode conduction loss over the day (Wh, heading-averaged)
    float diode_leak_wh; // bypass diode leakage loss over the day (Wh, heading-averaged)
    float max_hotspot_w; // worst single-cell reverse-bias dissipation seen (W)
} TimeSimResults;
// Camera controller state
typedef struct {
    Camera3D camera;
    Vector3 target; // Orbit center
    float distance; // Distance from target
    float azimuth; // Horizontal angle (degrees)
    float elevation; // Vertical angle (degrees)
    bool is_orthographic;
    float ortho_scale; // Zoom for orthographic
} CameraController;

// Main application state
typedef struct {
    // Application mode
    AppMode mode;

    // Mesh
    Model vehicle_model;
    Mesh vehicle_mesh; // Copy for raycasting
    BoundingBox mesh_bounds;
    BoundingBox mesh_bounds_raw; // Original bounds before transform
    Vector3 mesh_center_raw; // Original center for rotation pivot
    bool mesh_loaded;
    float mesh_scale;
    Vector3 mesh_rotation; // Euler angles in degrees (X, Y, Z)
    char mesh_path[MAX_PATH_LENGTH];

    // Cells
    SolarCell cells[MAX_CELLS];
    int cell_count;
    int next_cell_id;
    int selected_preset; // 0..CELL_PRESET_COUNT-1 = builtin, then user presets
    CellPreset cell; // Editable working copy of the selected preset (everything tweakable)
    CellPreset user_presets[MAX_USER_PRESETS];
    int user_preset_count;

    // Strings
    CellString strings[MAX_STRINGS];
    int string_count;
    int next_string_id;
    int active_string_id; // Currently building string, -1 = none

    // Bypass diodes
    BypassDiode bypass_diodes[MAX_BYPASS_DIODES];
    int bypass_diode_count;
    int next_bypass_diode_id;
    bool placing_bypass_diode;      // True when in bypass diode placement mode
    int bypass_diode_start_cell;    // First cell selected for bypass, -1 = none

    // Modules
    CellModule modules[MAX_MODULES];
    int module_count;
    int selected_module; // Currently selected module for placement, -1 = none
    bool placing_module; // True when in module placement mode

    // Auto-layout
    AutoLayoutSettings auto_layout;
    bool auto_layout_running;
    int auto_layout_progress; // 0-100 progress percentage

    // Auto-wire
    AutoWireSettings auto_wire;
    char sweep_report[1024]; // Last string-count sweep result (shown in Wire panel)

    // Route simulation
    RouteSimSettings route_settings;
    RouteSimResults route_results;
    char route_report[1024];   // speed-sweep table (Sim panel)
    char route_path[MAX_PATH_LENGTH]; // custom route CSV ("" = built-in Darwin-Adelaide)
    void *route_points;        // loaded custom route (RoutePoint array, owned by route_sim.c)
    int route_point_count;
    void *route_log;           // loaded race log (RouteLogRow array, owned by route_sim.c)
    int route_log_count;
    char route_log_path[MAX_PATH_LENGTH];

    // Bypass diode optimiser
    DiodeOptSettings diode_opt;
    char diode_opt_report[2048];
    bool sim_show_advanced;    // Sim tab: show the advanced settings and the single-instant/day tools

    // Snap settings
    SnapSettings snap;

    // Camera
    CameraController cam;

    // Simulation
    SimSettings sim_settings;
    SimResults sim_results;
    bool sim_run; // Has simulation been run?
    bool time_sim_run;
    TimeSimResults time_sim_results;
    CellVisMode vis_mode; // How to color cells after simulation
    float bypass_marker_scale; // Visual size multiplier for bypass diode arcs (1 = default)

    // UI state
    bool show_file_dialog;
    int hovered_cell_id; // -1 = none
    char status_msg[256];
    bool gui_text_editing; // True when any text field is in edit mode

    // Update check state
    bool update_check_done;
    bool update_available;
    bool should_exit_for_update;
    char latest_version[32];

    // Wiring drag selection
    bool is_drag_selecting;
    Vector2 drag_start;
    Vector2 drag_end;

    // Cell selection (for group operations in cell placement mode)
    bool selected_cells[MAX_CELLS];  // True if cell at index is selected
    int selected_count;              // Number of currently selected cells
    bool is_moving_selection;        // True when dragging selected cells
    Vector3 move_start_pos;          // World position where move started
    Vector3 move_offset;             // Offset from move start to mesh hit point

    // Window
    int screen_width;
    int screen_height;
    int sidebar_width;

} AppState;

//------------------------------------------------------------------------------
// Cell Presets (defined in app.c)
//------------------------------------------------------------------------------
extern const CellPreset CELL_PRESETS[];
extern const int CELL_PRESET_COUNT;

// User presets (builtin presets first, user presets after; index is the combined list)
const CellPreset *GetPreset(AppState *app, int index);
void LoadUserPresets(AppState *app);
void SaveUserPresets(AppState *app);

//------------------------------------------------------------------------------
// Function Declarations
//------------------------------------------------------------------------------

// App lifecycle
void AppInit(AppState *app);
void AppUpdate(AppState *app);
void AppDraw(AppState *app);
void AppClose(AppState *app);

// Mesh loading
bool LoadVehicleMesh(AppState *app, const char *path);
void UpdateMeshTransform(AppState *app);

// Camera
void CameraInit(CameraController *cam);
void CameraUpdate(CameraController *cam, AppState *app);
void CameraSetOrthographic(CameraController *cam, bool ortho);
void CameraReset(CameraController *cam, BoundingBox bounds);
void CameraFitToBounds(CameraController *cam, BoundingBox bounds);

// Cells
int PlaceCell(AppState *app, Vector3 world_position, Vector3 world_normal);
int PlaceCellEx(AppState *app, Vector3 world_position, Vector3 world_normal, bool check_overlap);
void RemoveCell(AppState *app, int cell_id);
void ClearAllCells(AppState *app);
int FindCellAtPosition(AppState *app, Vector3 pos, float threshold);
int FindCellNearRay(AppState *app, Ray ray, float *out_distance);
void UpdateCellVisuals(AppState *app);
Vector3 CellGetWorldPosition(AppState *app, SolarCell *cell);
Vector3 CellGetWorldNormal(AppState *app, SolarCell *cell);
Vector3 CellGetWorldTangent(AppState *app, SolarCell *cell);
Vector3 PlacementTangent(AppState *app, Vector3 world_normal);
float ComputeSurfaceLift(AppState *app, Vector3 pos, Vector3 normal, Vector3 tangent);
float CellLift(SolarCell *cell);
void RecomputeCellLift(AppState *app, SolarCell *cell);

// Cell Selection
void ClearCellSelection(AppState *app);
void SelectCell(AppState *app, int cell_index, bool add_to_selection);
void SelectCellsInRect(AppState *app, Vector2 screenMin, Vector2 screenMax, bool add_to_selection);
void SelectAllCells(AppState *app);
void DeleteSelectedCells(AppState *app);
void MoveSelectedCells(AppState *app, Vector3 offset);
bool IsCellSelected(AppState *app, int cell_index);

// Wiring
int StartNewString(AppState *app);
void AddCellToString(AppState *app, int cell_id);
void UndoLastCellInString(AppState *app);
void EndCurrentString(AppState *app);
void CancelCurrentString(AppState *app);
void ClearAllWiring(AppState *app);
Color GenerateStringColor(void);
int AddCellsInRectToString(AppState *app, Vector2 screenMin, Vector2 screenMax);
void DrawCellPolarityMarkers(AppState *app);
void DrawSelectionRect(AppState *app);
void RunGroupCellSelect(AppState *app);

// Bypass diodes
int AddBypassDiode(AppState *app, int start_cell_id, int end_cell_id);
void RemoveBypassDiode(AppState *app, int diode_id);
void ClearAllBypassDiodes(AppState *app);
void DrawBypassDiodes(AppState *app);

// Modules
void InitModules(AppState *app);
int CreateModuleFromCells(AppState *app, const char *name);
bool SaveModule(CellModule *module, const char *filename);
bool LoadAppModule(CellModule *module, const char *filename);
void LoadAllModules(AppState *app);
int PlaceModule(AppState *app, int module_index, Vector3 world_position, Vector3 world_normal);
void DeleteModule(AppState *app, int module_index);

// Simulation
void RunStaticSimulation(AppState *app);
void RunTimeSimulationAnimated(AppState *app);
Vector3 CalculateSunDirection(SimSettings *settings, float *altitude, float *azimuth);
bool CheckCellShading(AppState *app, SolarCell *cell, Vector3 sun_dir);
float CalculateCellPower(AppState *app, SolarCell *cell, Vector3 sun_dir, CellPreset *preset, float irradiance);

// Auto-layout
void InitAutoLayout(AppState *app);
int RunAutoLayout(AppState *app);
float CalculateOcclusionScore(AppState *app, Vector3 position, Vector3 normal);
bool IsValidSurface(AppState *app, Vector3 position, Vector3 normal);
void DrawAutoLayoutPreview(AppState *app);
void RunHeightBoundsEditor(AppState *app);

// MPPT converter efficiency at a given boost ratio (models in MPPT_NOTES.md)
float MpptEfficiency(int mppt_type, float boost_ratio);

// TPEE SEC-B175-10A converter loss (W) at an input operating point and output
// (battery) voltage, from the datasheet's power-loss charts.
float TpeeLossW(float vin, float iin, float vout);

// Net power into the battery for a solved string IV trace: picks the operating
// point that maximizes P * eff(Vbatt/V) (not the gross MPP), handles Vmp > Vbatt
// for boost-only converters. Outputs the operating point if pointers non-NULL.
float MpptNetPower(int mppt_type, float vbatt, float vin_min, const IVTrace *trace, float *out_v, float *out_i,
                   float *out_eff);

// Shared clear-sky plane-of-array irradiance model (W/m^2), used by the static
// sim, time sim, and auto-wire sampler so they score the same physics.
// g_setting: sim_settings.irradiance knob (1000 = clear day). normal_up = world
// normal Y (sky-view factor). Shaded cells keep only the diffuse component.
float ComputeCellIrradiance(float g_setting, float sun_alt_deg, float cos_inc, bool is_shaded, float normal_up);

// NOCT cell temperature (C) from ambient and plane-of-array irradiance
float CellTempFromIrradiance(float ambient_c, float poa_wm2);

// Lumped wiring resistance (ohm) for one string from sim_settings.wire_*:
// consecutive cells (by order_in_string) farther apart than ~1.5 cell pitches
// count as a jumper of their straight-line centre distance, plus the lead
// length. Returns 0 when wire_mohm_per_m is 0. out_jumper_m may be NULL.
// Call once per string per run and pass the result to StringSim_ApplySeriesResistance.
float StringWiringResistance(AppState *app, const CellString *str, float *out_jumper_m);

// Net power into the battery from every string (physical bypass model, wiring
// resistance wire_r[s], MPPT) plus unwired cells, for a per-cell irradiance array
// indexed like app->cells, at air temperature ambient_c (cell temperature via NOCT).
// Adds diode losses (W) and raises *hotspot_w if larger.
float SimAllStringsNetPower(AppState *app, const float *poa_by_cell, float ambient_c, const float *wire_r,
                            float *diode_cond_w, float *diode_leak_w, float *hotspot_w);

// Route simulation (route_sim.c)
void RouteSimDefaults(RouteSimSettings *rs);
void RunRouteSimulation(AppState *app);   // one run with route_settings
void RunRouteSpeedSweep(AppState *app);   // 70/80/90 km/h (+ profile) -> route_report
// Route track: lat,lon per line, Darwin -> Adelaide (NULL/"" = built-in simtool GPX track)
bool LoadRouteCSV(AppState *app, const char *path);
bool LoadSpeedProfileCSV(AppState *app, const char *path); // hour,speed_kmh for 8..16
// Race plan (NULL/"" = back to the built-in plan). Accepts simtool's speed_vs_time.csv
// (local_time_acst, race_day, status, distance_start_km, distance_end_km, array_pointed;
// one row per minute) or an hourly log (race_day, local_hour, status, start_km, end_km
// [, solar_in_wh]). Sets route_settings.use_log.
bool LoadRouteLogCSV(AppState *app, const char *path);
// Two-line description of the active plan, e.g. "built-in (simtool, clear sky)\n22-25 Aug 2027, 4 days, 2997 km"
const char *RoutePlanDescription(AppState *app);
// One route run; const_kmh <= 0 and !use_profile follows the race plan when use_log is set.
bool RouteSimCore(AppState *app, bool use_profile, float const_kmh, RouteSimResults *out, const char *label,
                  bool draw, RouteStepSink sink, void *sink_user);

// Place bypass diodes on every wired string to maximise race energy for the current
// route scenario (race plan or constant speed) with the selected diode model: keeps
// adding the diode that raises route energy most until none helps or the budget is
// used, then fine-tunes segment boundaries and drops diodes that cost energy.
// Replaces all existing diodes; writes a summary to diode_opt_report.
void RunDiodeOptimizer(AppState *app);

// Snap-grid plane basis (unit tangents along the grid's U and V axes, including
// grid_rotation), the same basis ApplyGridSnap uses. Used by origin snapping and
// the spec-sheet export.
void WireGridBasis(AppState *app, Vector3 *t1, Vector3 *t2);

// Array wiring specification sheet (export_spec.c)
bool ExportArraySpecSVG(AppState *app, const char *path);

// Snap
void InitSnap(AppState *app);
Vector3 ApplyGridSnap(AppState *app, Vector3 position);
void GridPitch(AppState *app, float *pitchU, float *pitchV);
void DrawSnapGrid(AppState *app);

// GUI
void DrawGUI(AppState *app);
void DrawSidebar(AppState *app);
void DrawStatusBar(AppState *app);
void DrawVisLegend(AppState *app);
void SetStatus(AppState *app, const char *fmt, ...);
int DrawImportPanel(AppState *app, int x, int y, int w);
int DrawCellPanel(AppState *app, int x, int y, int w);
int DrawWiringPanel(AppState *app, int x, int y, int w);
int DrawSimulationPanel(AppState *app, int x, int y, int w);
bool OpenFileDialog(char *outPath, int maxLen, const char *filter);

// Project save/load
bool SaveProject(AppState *app, const char *path);
bool LoadProject(AppState *app, const char *path);

// DXF export (top-down 2D layout for CAD projection)
bool ExportLayoutDXF(AppState *app, const char *path);

// Update checking
void CheckForUpdatesOnStartup(AppState *app);

// Utility
Color LerpColor(Color a, Color b, float t);
float Clampf(float value, float min, float max);

#endif // APP_H
