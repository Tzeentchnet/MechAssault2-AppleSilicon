// The Scenario Editor's own settings (editor/src/app/settings.cpp Settings::load): ScenarioEditor.ini with its
// hotkeys (parse_key), and the Scenarios.ini folder file it shares with the game. The settings path is pointed at a
// scratch file (Settings::set_ini_override), so nothing of the player's is read or written.
#include <cmath>
#include <string>
#include "fuzz_common.h"
#include "settings.h"

static int fuzz_one(const uint8_t *data, size_t size)
{
    // one input: the editor ini, and (after a "\n#--\n" line) the Scenarios.ini next to it
    std::string all((const char *)data, size), scen;
    size_t cut = all.find("\n#--\n");
    if (cut != std::string::npos) { scen = all.substr(cut + 5); all.resize(cut); }
    const fs::path dir = fs::path(ma2::widen(fuzz_temp_path(".dir")));
    std::error_code ec;
    fs::create_directories(dir, ec);
    ma2::write_file(dir / L"ScenarioEditor.ini", Bytes(all.begin(), all.end()));
    ma2::write_file(dir / L"Scenarios.ini", Bytes(scen.begin(), scen.end()));
    ed::Settings::set_ini_override(dir / L"ScenarioEditor.ini");
    ed::Settings s;
    s.load();
    // what the UI then uses as sizes and speeds must be real numbers inside the ranges load() clamps to
    const float f[] = {s.edge_speed, s.pan_speed, s.rotate_speed, s.zoom_speed, s.ui_scale, s.left_panel, s.raise_amount,
                       s.ramp_width, s.sc_density, s.sc_spacing, s.sc_lean, s.sc_slope, s.tool_strength[0], s.tool_strength[4],
                       s.snap.grid_m, s.snap.angle_deg, s.snap.reach_px};
    for (float v : f)
        if (!std::isfinite(v)) { fprintf(stderr, "settings value not finite\n"); abort(); }
    for (int a = 0; a < ed::A_COUNT; a++)
        for (int k = 0; k < 2; k++) ed::key_text(s.keys[a][k]), ed::key_label(s.keys[a][k]);
    return 0;
}
