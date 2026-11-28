// tools/probe_tlou.py in C++: the changes to the executable (patches.bin) and the --stage bundle
// (boot.json and the prepared files) the Xbox app starts the game from.
#include "tlou_prep.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <regex>
#include <sstream>

namespace tlouprep {
namespace {

Bytes FromHex(const std::string& hex) {
    if (hex.size() % 2) throw Error("odd hex string");
    Bytes out;
    for (size_t i = 0; i < hex.size(); i += 2) out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    return out;
}
std::string HexOf(const void* p, size_t n) {
    static const char* d = "0123456789ABCDEF";
    std::string s;
    for (size_t i = 0; i < n; i++) {
        const uint8_t b = static_cast<const uint8_t*>(p)[i];
        s += d[b >> 4], s += d[b & 15];
    }
    return s;
}
std::string Rel(int64_t after, int64_t target) {
    const int32_t v = static_cast<int32_t>(target - after);
    return HexOf(&v, 4);
}
std::string F32(double value) {
    const float v = static_cast<float>(value);
    return HexOf(&v, 4);
}
std::string Q64(uint64_t v) { return HexOf(&v, 8); }
std::string D32(uint32_t v) { return HexOf(&v, 4); }
std::string Nops(size_t count) {
    std::string s;
    for (size_t i = 0; i < count; i++) s += "90";
    return s;
}

struct HexChange {
    uint64_t at;
    std::string original;
    std::optional<std::string> replacement;   // none: only checked
};
using Patch = std::vector<HexChange>;

// probe_tlou.py: CHEATS, JOB_SLEEP, PRO_SHADOWS, AMBIENT_SHADOWS_HALF, FIXES (the comments there
// say what each one does and why).
const Patch kFlashlight = {{0x697B98, "C4C17A1195D4070000", "C4C17A118DD4070000"}};
const Patch kJobSleep = {{0xC87D63, "7304", "EB04"}, {0xC87D96, "741B", "9090"}, {0xC873E1, "742D", "9090"}};
const Patch kProShadows = {{0xAEB313, "C6831D02000000", "C6831D02000001"}};
const Patch kAmbientShadowsHalf = {
    {0xAD64A8, "448B8574FCFFFF", "448B8578FCFFFF"},
    {0xAD64AF, "448B8DA8FCFFFF", "448B8D50FCFFFF"},
    {0xAD8A02, "448B8574FCFFFF", "448B8578FCFFFF"},
    {0xAD8A09, "448B8DA8FCFFFF", "448B8D50FCFFFF"},
    {0xAD4E06, "E89581FEFF", "E8F89AFEFF"},
    {0xABE903, "90909090909090909090909090", "4501C04501C9E992E6FFFF9090"},
};
const Patch kFrameTimeout = {{0xB3D887, "C5F82E05819F6300", "C5F82E05194D5C00"},
                             {0xB3D92F, "C5FB1005F19E6300", "C5FB1005A13D5900"},
                             {0x11025A8, "0000A041", std::nullopt},
                             {0x10D16D8, "0000000000003440", std::nullopt}};

constexpr int kRenderW = 1920, kRenderH = 1080, kGpuMemoryMib = 2588, kRenderTargetExtraMib = 500;
constexpr double kAspect169 = 16.0 / 9.0;

Patch AimAssistOff() {
    const int64_t site = 0x4B3C20, loop = 0x4B3C25, found = 0x4B3C2D;
    const int64_t cave1 = 0x4B3FE1, cave2 = 0x4B3FF1, cave3 = 0x4B4001;
    const std::string code1 = "395808" "0F85" + Rel(cave1 + 9, loop) + "E9" + Rel(cave1 + 14, cave2);
    const std::string code2 = "31C9" "894858" "894868" "E9" + Rel(cave2 + 13, cave3);
    const std::string code3 = "894878" "898888000000" "E9" + Rel(cave3 + 14, found);
    return {{uint64_t(site), "3958087408", "E9" + Rel(site + 5, cave1)},
            {uint64_t(cave1), Nops(15), code1 + Nops(15 - code1.size() / 2)},
            {uint64_t(cave2), Nops(15), code2 + Nops(15 - code2.size() / 2)},
            {uint64_t(cave3), Nops(15), code3 + Nops(15 - code3.size() / 2)}};
}

int RenderExtraMib(int w, int h) {
    const double pixels = double(w) * h / (double(kRenderW) * kRenderH);
    const long long base = static_cast<long long>(std::max(0.0, pixels - 1.0) * kRenderTargetExtraMib);
    const long long extra = (base + 63) / 64 * 64;
    return static_cast<int>(std::min<long long>(extra, 4096 - kGpuMemoryMib - 8));
}

Patch RenderSize(int w, int h, int extra_mib) {
    Patch changes = {{0x116BFBC, D32(kRenderW), D32(uint32_t(w))}, {0x116BFDC, D32(kRenderH), D32(uint32_t(h))}};
    if (extra_mib) {
        const uint64_t extra = uint64_t(extra_mib) << 20;
        const uint64_t small = std::min<uint64_t>(extra, 88ull << 20);
        const uint64_t total = 0x120000000ull + extra;
        changes.push_back({0x2F5E44, "48BA" + Q64(0x120000000ull), "48BA" + Q64(total)});
        changes.push_back({0x10B36, "49BC" + Q64(0x120000000ull), "49BC" + Q64(total)});
        changes.push_back({0x14A5908, Q64(0xA1C00000ull), Q64(0xA1C00000ull + extra)});
        changes.push_back({0x14A6708, Q64(0x2A1C000ull), Q64(0x2A1C000ull + small)});
        changes.push_back({0x14A6728, Q64(0x292B3C00ull), Q64(0x292B3C00ull + extra - small)});
    }
    return changes;
}

bool Is169(int w, int h) { return std::fabs(double(w) / h / kAspect169 - 1) < 0.003; }

Patch Aspect(int w, int h) {
    const double r = double(w) / h / kAspect169;
    Patch changes = {
        {0xAB0594, F32(kAspect169), F32(double(w) / h)},
        {0xAB091B, F32(kAspect169), F32(double(w) / h)},
        {0xA223C7, Nops(4), F32(1 / r)},
        {0xA252AC, Rel(0xA252B0, 0x115DF64), Rel(0xA252B0, 0xA223C7)},
    };
    const int64_t times_r = 0xAB0673;
    changes.push_back({uint64_t(times_r), Nops(13), "C5FA590501000000C3" + F32(r)});
    struct Site { int64_t site; std::string original; int64_t stub; size_t room; };
    for (const Site& s : {Site{0x29234C, "C5FA5985E0FDFFFF", 0xAB05F1, 13}, Site{0x29374B, "C5FA5945F0", 0xAB0663, 10},
                          Site{0x2965A4, "C5FA5985A0FEFFFF", 0xAB0691, 13}}) {
        const std::string code = s.original + "E9" + Rel(s.stub + int64_t(s.original.size() / 2) + 5, times_r);
        changes.push_back({uint64_t(s.stub), Nops(s.room), code});
        const std::string call = "E8" + Rel(s.site + 5, s.stub);
        changes.push_back({uint64_t(s.site), s.original, call + std::string("0F1F00").substr(0, s.original.size() - 10)});
    }
    const std::string ui_scale = F32(2 / (1280 * r)), ui_offset = F32(-1 / r);
    for (uint64_t at : {0x1172444ull, 0x116CED0ull, 0x116CEE0ull, 0x116CF20ull}) {
        changes.push_back({at, F32(2.0 / 1280), ui_scale});
        changes.push_back({at + 8, F32(-1.0), ui_offset});
    }
    changes.push_back({0x1186BB8, F32(1280.0), F32(1280 * r)});
    changes.push_back({0x1186BC4, F32(1280.0), F32(1280 * r)});
    changes.push_back({0x6250DC, Rel(0x6250E0, 0x10FD238), Rel(0x6250E0, 0x1186BB8)});
    changes.push_back({0x1186F80, F32(1.0), F32(r)});
    const int64_t site = 0xAAD8C1, back = 0xAAD8CD, cave = 0xC9FC61;
    changes.push_back({uint64_t(site), "C5D258EEC5D2592D" + Rel(back, 0x116BC3C), "E9" + Rel(site + 5, cave) + Nops(7)});
    changes.push_back({uint64_t(cave), Nops(29), "C5D2592D" + Rel(cave + 8, cave + 25) + "C5D258EE" + "C5D2592D" +
                                                     Rel(cave + 20, 0x116BC3C) + "E9" + Rel(cave + 25, back) + F32(r)});
    const double fov = 2 * std::atan(r * std::tan(1.0470927953720093 / 2));
    changes.push_back({0x10C9890, "2307863F", F32(fov)});
    changes.push_back({0x10C9928, "2307863F", F32(fov)});
    return changes;
}

std::string Hex(uint64_t v) {
    std::ostringstream s;
    s << "0x" << std::hex << v;
    return s.str();
}

} // namespace

std::optional<std::pair<int, int>> ParseSize(const std::string& text) {
    static const std::regex pattern(R"(\s*(\d{3,4})\s*x\s*(\d{3,4})\s*)");
    std::smatch m;
    if (!std::regex_match(text, m, pattern)) return std::nullopt;
    const int w = std::stoi(m[1].str()), h = std::stoi(m[2].str());
    if (!(640 <= w && w <= 7680 && 360 <= h && h <= 4320)) return std::nullopt;
    return std::make_pair(w & ~15, h & ~1);   // the game asserts a display width that is a multiple of 16
}

PatchResult MakePatches(const Bytes& elf, const PatchOptions& o, const Log& log) {
    std::vector<std::pair<std::string, Patch>> patches;
    if (o.fixes) patches.emplace_back("frame-timeout", kFrameTimeout);
    if (o.job_sleep) patches.emplace_back("job-sleep", kJobSleep);
    if (o.pro_shadows) patches.emplace_back("pro-shadows", kProShadows);
    if (o.ambient_shadows_half) patches.emplace_back("ambient-shadows-half", kAmbientShadowsHalf);
    if (o.aim_assist_off) patches.emplace_back("aim-assist-off", AimAssistOff());
    PatchResult result;
    int w = o.width, h = o.height;
    const auto size = ParseSize(std::to_string(w) + "x" + std::to_string(h));
    if (!size) w = kRenderW, h = kRenderH;
    else w = size->first, h = size->second;
    const std::string resolution = "resolution " + std::to_string(w) + "x" + std::to_string(h);
    const int extra = RenderExtraMib(w, h);
    if (w != kRenderW || h != kRenderH) patches.emplace_back(resolution, RenderSize(w, h, extra));
    const std::string aspect = "aspect ratio " + std::to_string(w) + ":" + std::to_string(h);
    if (!Is169(w, h) && o.aspect) patches.emplace_back(aspect, Aspect(w, h));
    for (const auto& name : o.cheats) {
        if (name == "flashlight") patches.emplace_back(name, kFlashlight);
        else if (name != "none" && log) log("Cheats: unknown '" + name + "' (known: flashlight)");
    }

    // The ELF's PT_LOAD and PT_SCE_RELRO segments (image_patches.read).
    struct Seg { uint64_t vaddr, offset, filesz; };
    std::vector<Seg> segments;
    auto get = [&](uint64_t at, size_t n) {
        if (at + n > elf.size()) throw Error("eboot.elf is truncated");
        uint64_t v = 0;
        std::memcpy(&v, elf.data() + at, n);
        return v;
    };
    const uint64_t phoff = get(0x20, 8), phentsize = get(0x36, 2), phnum = get(0x38, 2);
    for (uint64_t i = 0; i < phnum; i++) {
        const uint64_t at = phoff + i * phentsize;
        const uint32_t kind = uint32_t(get(at, 4));
        if (kind == 1 || kind == 0x61000010) segments.push_back({get(at + 16, 8), get(at + 8, 8), get(at + 32, 8)});
    }
    auto read = [&](uint64_t vaddr, size_t size) -> Bytes {
        for (const auto& s : segments)
            if (s.vaddr <= vaddr && vaddr + size <= s.vaddr + s.filesz) {
                const uint64_t from = s.offset + vaddr - s.vaddr;
                if (from >= elf.size()) return {};
                const uint64_t to = std::min<uint64_t>(from + size, elf.size());
                return Bytes(elf.begin() + static_cast<ptrdiff_t>(from), elf.begin() + static_cast<ptrdiff_t>(to));
            }
        return {};
    };
    std::vector<std::pair<uint64_t, Bytes>> entries;
    for (const auto& [name, changes] : patches) {
        bool ok = true;
        for (const auto& c : changes)
            if (read(c.at, c.original.size() / 2) != FromHex(c.original)) {
                if (log) log("Patches: '" + name + "' left out: this executable is not version 01.11's at " + Hex(c.at));
                ok = false;
                break;
            }
        if (!ok) continue;
        for (const auto& c : changes)
            if (c.replacement && !c.replacement->empty()) entries.emplace_back(c.at, FromHex(*c.replacement));
        result.applied.push_back(name);
        if (log) log("Patches: " + name + " on");
    }
    const bool resolution_on = std::find(result.applied.begin(), result.applied.end(), resolution) != result.applied.end();
    result.width = resolution_on ? w : kRenderW;
    result.height = resolution_on ? h : kRenderH;
    result.extra_mib = resolution_on ? extra : 0;
    result.aspect_applied = std::find(result.applied.begin(), result.applied.end(), aspect) != result.applied.end();
    if (entries.empty()) return result;
    Bytes& f = result.file;
    const char magic[8] = {'G', '3', 'P', 'A', 'T', 'C', 'H', '2'};
    f.insert(f.end(), magic, magic + 8);
    auto put = [&](uint64_t v) { const auto* p = reinterpret_cast<const uint8_t*>(&v); f.insert(f.end(), p, p + 8); };
    put(0), put(entries.size());
    for (const auto& [at, bytes] : entries) put(at), put(bytes.size()), f.insert(f.end(), bytes.begin(), bytes.end());
    return result;
}

// ---- --stage ----

StageResult Stage(const fs::path& game, const fs::path& update, const fs::path& out, const StageOptions& options,
                  const Log& log) {
    StageResult result;
    result.has_update = !update.empty();
    const GameView view = GameView::Make(game, update);
    fs::create_directories(out);
    // Files of an earlier stage that this one may not write again.
    for (const char* stale : {"patches.bin", "red-zone.bin", "boot.json"}) {
        std::error_code ec;
        fs::remove(out / stale, ec);
    }

    BootImage boot = Prepare(view, log);
    if (options.intermediate) {
        WriteFile(out / "boot.bin", boot.file);
        WriteFile(out / "eboot.elf", boot.elf);
    }
    LinkedImage linked = Link(view, boot.file, log);
    boot.file.clear();
    boot.file.shrink_to_fit();
    WriteFile(out / "boot-linked.bin", linked.file);
    WriteFile(out / "content.bin", ContentProfile(view));
    result.files = {"boot-linked.bin", "content.bin"};

    result.args = {"gow3-runtime", "${STAGE}/boot-linked.bin", "--no-game-hooks", "--low-image", "--content-profile",
                   "${STAGE}/content.bin", "--app0", "${GAME}", "--user", "${USER}"};
    if (result.has_update) result.args.insert(result.args.end(), {"--app0-overlay", "${UPDATE}"});
    result.args.insert(result.args.end(), {"--guest-path", "/app0/eboot.bin"});

    std::map<std::string, std::string> env = {
        {"GOW3_GPU_USER_DIR", "${USER}"}, {"GOW3_CONFIG", "${USER}/tlou.ini"},
        {"GOW3_ASYNC_SHADERS", "0"}, {"GOW3_ASYNC_SHADERS_LOCKED", "1"}, {"GOW3_DMEM_REPORT_MB", "4608"},
        {"GOW3_DIRECT_MEMORY_ACCESS", "1"}, {"GOW3_PIPELINE_CACHE", "1"}, {"GOW3_PIPELINE_BINARIES", "1"},
        {"GOW3_DRAW_PIPE", "1"}, {"GOW3_VK_RECORD_THREAD", "1"}, {"GOW3_DMA_SYNC", "pointers 256"},
        {"GOW3_FRAMES_IN_FLIGHT", "1"}, {"GOW3_GPU_THREAD_PRIORITY", "above"}, {"GOW3_FETCH_NO_BLOCK", "1"},
        {"GOW3_PREFETCH_PIPELINES", "1"}, {"GOW3_FEWER_DRAINS", "1"}, {"GOW3_VBLANK_HZ", "0"},
        {"GOW3_SHARE_UNFINISHED_WRITES", "1"}, {"GOW3_DMA_EOP_READBACK", "1"}, {"GOW3_NATIVE_TSC", "1"},
        {"GOW3_FRAME_STATS", "1"}, {"GOW3_PAD_FILE", "${USER}/probe-pad.txt"},
        {"GOW3_CAPTURE_TRIGGER", "${USER}/capture.trigger"}, {"GOW3_CAPTURE_PASSES", "400"},
        {"GOW3_SKIP_FILE", "${USER}/skip.txt"}, {"GOW3_READBACK_TRIGGER", "${USER}/readback.trigger"},
        {"GOW3_TINY_IMAGE_READBACK", "1"}, {"GOW3_PREP_POOL", "1"}, {"GOW3_CPU_TRIMS", "1"},
        {"GOW3_NO_MOTION_BLUR", "1"}, {"GOW3_TOGGLE_FILE", "${USER}/disabled-optimizations.txt"},
        {"GOW3_GPU_CACHE_DIR", "${USER}/cache"},
    };

    const PatchResult patches = MakePatches(boot.elf, options.patches, log);
    if (!patches.file.empty()) {
        WriteFile(out / "patches.bin", patches.file);
        result.files.push_back("patches.bin");
        result.args.insert(result.args.end(), {"--patches", "${STAGE}/patches.bin"});
    }
    if (patches.extra_mib) {
        env["GOW3_DMEM_REPORT_MB"] = std::to_string(4608 + patches.extra_mib);
        env["GOW3_DMEM_MB"] = std::to_string(4608 + patches.extra_mib + 448);
    }
    env["GOW3_GAME_RESOLUTION"] = std::to_string(patches.width) + "x" + std::to_string(patches.height);
    if (patches.aspect_applied) env["GOW3_DISPLAY_ASPECT"] = std::to_string(patches.width) + "x" + std::to_string(patches.height);
    if (log)
        log("Resolution: the game draws at " + std::to_string(patches.width) + "x" + std::to_string(patches.height) +
            (patches.extra_mib ? " (" + std::to_string(patches.extra_mib) + " MiB more for its render targets)" : ""));
    boot.elf.clear();
    boot.elf.shrink_to_fit();

    if (options.red_zone) {
        try {
            const RedZoneResult table = RedZoneTable(linked.file, log);
            WriteFile(out / "red-zone.bin", table.file);
            result.files.push_back("red-zone.bin");
            result.args.insert(result.args.end(), {"--red-zone", "${STAGE}/red-zone.bin"});
            if (log) log(table.summary);
        } catch (const Error& e) {
            if (log) log(std::string("Red zone: protection unavailable (") + e.what() + ")");
        }
    }
    std::sort(result.files.begin(), result.files.end());
    result.env.assign(env.begin(), env.end());

    // boot.json (format 1), as probe_tlou.stage_bundle writes it.
    std::error_code ec;
    const fs::path version_folder = result.has_update ? update : game;
    try {
        result.game_version = SfoString(ParseSfo(ReadFile(version_folder / "sce_sys/param.sfo")), "APP_VER");
    } catch (const Error&) {
    }
    std::string j = "{\n  \"format\": 1,\n  \"title\": \"The Last of Us Remastered\",\n  \"serial\": \"CUSA00552\",\n";
    j += "  \"game_version\": " + (result.game_version.empty() ? std::string("null") : JsonString(result.game_version)) + ",\n";
    j += std::string("  \"has_update\": ") + (result.has_update ? "true" : "false") + ",\n";
    j += "  \"made\": " + JsonString(options.made) + ",\n";
    j += "  \"prepared_by\": \"tlou-prep (C++)\",\n";
    j += "  \"args\": [\n";
    for (size_t i = 0; i < result.args.size(); i++) j += "    " + JsonString(result.args[i]) + (i + 1 < result.args.size() ? ",\n" : "\n");
    j += "  ],\n  \"env\": {\n";
    for (size_t i = 0; i < result.env.size(); i++)
        j += "    " + JsonString(result.env[i].first) + ": " + JsonString(result.env[i].second) + (i + 1 < result.env.size() ? ",\n" : "\n");
    j += "  },\n  \"files\": [\n";
    for (size_t i = 0; i < result.files.size(); i++) j += "    " + JsonString(result.files[i]) + (i + 1 < result.files.size() ? ",\n" : "\n");
    j += "  ]\n}";
    WriteFile(out / "boot.json", Bytes(j.begin(), j.end()));
    if (log) log("Staged: " + out.u8string() + " (" + std::to_string(result.files.size()) + " files)");
    return result;
}

} // namespace tlouprep
