// tlou-prep: the game preparation of the Xbox app as a command line tool (PC, Linux, tests).
//   tlou-prep --game <CUSA00552> [--update <CUSA00552-patch>|--no-update] --out <folder>
//             [--no-red-zone] [--intermediate] [--resolution WxH] [--aim-assist-off]
//   tlou-prep --red-zone-table <boot-linked.bin> --out <folder>
// Writes what probe_tlou.py --stage writes: boot-linked.bin, content.bin, patches.bin,
// red-zone.bin and boot.json, without Python.
#include "tlou_prep.h"

#include <cstring>
#include <ctime>
#include <iostream>

int main(int argc, char** argv) {
    using namespace tlouprep;
    fs::path game, update, out, table_of;
    bool no_update = false;
    StageOptions options;
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) throw Error(a + " needs a value");
            return argv[++i];
        };
        try {
            if (a == "--game") game = fs::u8path(next());
            else if (a == "--update") update = fs::u8path(next());
            else if (a == "--no-update") no_update = true;
            else if (a == "--out" || a == "--stage") out = fs::u8path(next());
            else if (a == "--no-red-zone") options.red_zone = false;
            else if (a == "--red-zone-table") table_of = fs::u8path(next());
            else if (a == "--intermediate") options.intermediate = true;
            else if (a == "--aim-assist-off") options.patches.aim_assist_off = true;
            else if (a == "--made") options.made = next();
            else if (a == "--resolution") {
                const auto size = ParseSize(next());
                if (!size) throw Error("--resolution: <width>x<height>");
                options.patches.width = size->first, options.patches.height = size->second;
            } else {
                std::cerr << "unknown argument " << a << "\n";
                return 2;
            }
        } catch (const Error& e) {
            std::cerr << e.what() << "\n";
            return 2;
        }
    }
    if (!table_of.empty() && !out.empty()) {
        // Only the red-zone table of a linked image (red_zone_table.py <boot-linked.bin> --out).
        try {
            const RedZoneResult table = RedZoneTable(ReadFile(table_of));
            WriteFile(out / "red-zone.bin", table.file);
            std::cout << table.summary << "\n";
        } catch (const std::exception& e) {
            std::cerr << "Red zone: protection unavailable (" << e.what() << ")\n";
            return 1;
        }
        return 0;
    }
    if (game.empty() || out.empty()) {
        std::cerr << "usage: tlou-prep --game <CUSA00552> [--update <folder>|--no-update] --out <folder> "
                     "[--no-red-zone] [--intermediate] [--resolution WxH] [--aim-assist-off]\n";
        return 2;
    }
    if (update.empty() && !no_update) update = FindUpdate(game);
    if (options.made.empty()) {
        const std::time_t now = std::time(nullptr);
        char buf[32];
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", std::localtime(&now));
        options.made = buf;
    }
    try {
        Stage(game, update, out, options, [](const std::string& line) { std::cout << line << "\n"; });
    } catch (const std::exception& e) {
        std::cerr << "prepare failed: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
