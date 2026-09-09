/*
 * Main entry point
 */

#include "raylib.h"

#define RAYGUI_IMPLEMENTATION
#include "raygui.h"

#include <stdio.h>
#include <stdlib.h>
#include "app.h"
#include "inter_font.h"

// Global font
static Font appFont = {0};

int main(int argc, char *argv[]) {
    (void) argc;
    (void) argv;

    // Initialize window
    const int screenWidth = 1280;
    const int screenHeight = 800;

    SetConfigFlags(FLAG_MSAA_4X_HINT | FLAG_WINDOW_RESIZABLE);
    InitWindow(screenWidth, screenHeight, "Solar Array Designer");
    SetExitKey(KEY_NULL); // ESC cancels in-app actions; it should never close the window
    SetTargetFPS(60);

    // Load embedded Inter font
    appFont = LoadFontFromMemory(".otf", assets_Inter_Regular_otf,
                                  assets_Inter_Regular_otf_len, 24, NULL, 256);

    if (appFont.texture.id == 0) {
        // Fallback to default font
        appFont = GetFontDefault();
        TraceLog(LOG_WARNING, "Failed to load embedded font, using default");
    } else {
        // Enable font filtering for smoother text
        SetTextureFilter(appFont.texture, TEXTURE_FILTER_BILINEAR);
        TraceLog(LOG_INFO, "Loaded embedded Inter font");
    }

    // Set font for raygui
    GuiSetFont(appFont);
    GuiSetStyle(DEFAULT, TEXT_SIZE, 18);
    GuiSetStyle(DEFAULT, TEXT_SPACING, 1);

    // Initialize application state
    AppState app = {0};
    app.screen_width = screenWidth;
    app.screen_height = screenHeight;
    AppInit(&app);

    // Start async update check (non-blocking)
    CheckForUpdatesOnStartup(&app);

    // Main loop
    while (!WindowShouldClose() && !app.should_exit_for_update) {
        // Poll for async update check completion
        CheckForUpdatesOnStartup(&app);
        // Handle window resize
        if (IsWindowResized()) {
            app.screen_width = GetScreenWidth();
            app.screen_height = GetScreenHeight();
        }

        // Update
        AppUpdate(&app);

        // Draw
        BeginDrawing();
        ClearBackground(COLOR_BACKGROUND);

        AppDraw(&app);

        EndDrawing();
    }

    // Cleanup
    AppClose(&app);
    UnloadFont(appFont);
    CloseWindow();

    return 0;
}
