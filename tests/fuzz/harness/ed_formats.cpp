// The Scenario Editor's parsers one by one, on bytes a shared .ma2map can carry (editor/src/core): the first input
// byte picks the parser, the rest is the file. Hermetic (no game data); the full open is ed_scenario.
//   0 world.wdf (Wdf::parse, then the terrain, weather-free repairs and the object tree)
//   1 MGIc picture (.tif: Mgic::parse, read_picture, decode_picture of every level)
//   2 editor/project.json (Json::parse)
//   3 scenario.ini / editor ini (IniFile::parse, both comment modes)
//   4 ground layers store (decode_ground_layers)
//   5 lossless colour-map store (colormap_restore)
//   6 crop / layer / basin strings (crop::parse, parse_layer)
//   7 MGF archive from a file (MgfReader with checksums, every file read)
//   8 water vertex file (water_custom extent / plain / generate)
//   9 particle XML (parse_particle)
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>
#include "fuzz_common.h"
#include "crop.h"
#include "gamedata.h"
#include "ground_layers.h"
#include "json.h"
#include "lossless.h"
#include "mgf.h"
#include "mgic.h"
#include "particles.h"
#include "placement.h"
#include "scenario.h"
#include "terrain.h"
#include "triggers.h"
#include "util.h"
#include "water_custom.h"
#include "wdf.h"

using namespace ma2;

static int fuzz_one(const uint8_t *data, size_t size)
{
    if (!size) return 0;
    const int sel = data[0] % 10;
    const Bytes b(data + 1, data + size);
    const std::string text(b.begin(), b.end());
    std::string err;
    switch (sel) {
    case 0: {
        Wdf w;
        if (!w.parse(b, &err)) break;
        Terrain t;
        if (t.load_from_world(w, &err) && !(std::isfinite(t.min_h) && std::isfinite(t.max_h) && std::isfinite(t.step()))) {
            fprintf(stderr, "terrain height limits are not numbers\n"); abort();
        }
        WTree tree;
        tree.build(w);
        for (size_t i = 0; i < w.objs.size(); i++) {   // every tool walks up to the root (and down subtrees): no loops
            size_t depth = 0;
            for (int p = tree.parent_of[i]; p >= 0; p = tree.parent_of[size_t(p)])
                if (++depth > w.objs.size()) { fprintf(stderr, "the object tree has a loop\n"); abort(); }
        }
        fix_outside_circles(w);
        fix_win_all(w);
        Bytes again = w.serialize();
        Wdf w2;
        if (!w2.parse(again, &err)) { fprintf(stderr, "a parsed world does not parse after serialize: %s\n", err.c_str()); abort(); }
        break;
    }
    case 1: {
        Mgic m;
        Picture p;
        if (!m.parse(b, &err) || !read_picture(m, p, &err)) break;
        if (p.width > 4096 || p.height > 4096) break;   // decode_file's own limit
        for (int level = 0; level < int(p.mips) && level < 16; level++) { Image img; decode_picture(p, level, img, &err); }
        std::vector<uint8_t> s8;
        picture_samples8(p, s8);
        m.serialize();
        break;
    }
    case 2: { Json j; Json::parse(text, j, &err); break; }
    case 3: {
        IniFile a, c;
        a.parse(text, false);
        c.parse(text, true);
        a.get("Scenario", "Id"); a.get_all("Scenario", "GameType"); a.section("Strings");
        break;
    }
    case 4: { GroundLayers g; decode_ground_layers(b, g, &err); break; }
    case 5: {   // the store names the TIF it was made for by hash: a hostile file carries both, so take its own
        Image img;
        uint64_t h = 0;
        if (b.size() >= 24) memcpy(&h, b.data() + 16, 8);
        colormap_restore(b, h, img);
        break;
    }
    case 6: {
        crop::Rect r; crop::parse(text, r);
        int layer = 0; bool fixed = false; place::parse_layer(text, layer, fixed);
        break;
    }
    case 7: {
        const fs::path path = fs::path(widen(fuzz_temp_path(".mgf")));
        if (!write_file(path, b)) break;
        MgfReader r;
        if (!r.open(path, &err)) break;
        r.set_check_crc(true);
        Bytes out;
        for (int i = 0; i < int(r.files().size()) && i < 64; i++) r.read_file(i, out);
        r.find("scenario.ini");
        break;
    }
    case 8: {   // the water vertex file (water_custom: extent, plain, generate from it)
        float w = 0, l = 0;
        wcustom::extent(b, w, l);
        wcustom::Source src; src.verts = b;
        if (wcustom::plain(src)) { Bytes v, i; bool list = false; wcustom::generate(src, 64.f, 40.f, wcustom::Shape::Oval, v, i, &list, &err); }
        break;
    }
    case 9: { ParticleFx fx; parse_particle(text, fx); break; }
    }
    return 0;
}
