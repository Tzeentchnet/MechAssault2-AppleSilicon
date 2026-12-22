// The Scenario Editor's File > Open of a shared .ma2map (editor/src/core/scenario.cpp ScenarioIO::load), then a save
// of what was loaded (ScenarioIO::build). With MA2_FUZZ_GAME = an installed game folder the game data is opened (Base
// archive textures, trigger prototypes, templates); without it the load runs on an empty GameData, as when no
// install is set, which is what the gate's regression run does.
#include <cstdlib>
#include <string>
#include <vector>
#include "fuzz_common.h"
#include "scenario.h"
#include "util.h"

using namespace ma2;

static GameData *g_gd;
static TemplateCatalog *g_cat;
static ScenarioIO *g_io;
static bool g_game;

static void init_once()
{
    if (g_io) return;
    g_gd = new GameData();
    g_cat = new TemplateCatalog();
    const char *g = getenv("MA2_FUZZ_GAME");
    if (g && *g) {
        std::string err;
        g_game = g_gd->open(fs::path(widen(g)), &err) && g_cat->load(*g_gd, &err);
        if (!g_game) fprintf(stderr, "MA2_FUZZ_GAME: %s (running without game data)\n", err.c_str());
    }
    g_io = new ScenarioIO(*g_gd, *g_cat);
}

static int fuzz_one(const uint8_t *data, size_t size)
{
    init_once();
    const fs::path path = fs::path(widen(fuzz_temp_path(".ma2map")));
    if (!write_file(path, Bytes(data, data + size))) return 0;
    Scenario s;
    std::string err;
    std::vector<std::string> warnings;
    if (g_io->load(path, s, &err, &warnings) && g_game) {
        Bytes out;
        SaveReport rep;
        g_io->build(s, out, &rep, &err);
    }
    return 0;
}
