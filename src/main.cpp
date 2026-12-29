// Director Mode: Editor - separate from Director Mode: Recorder. Reads .dmz recordings, plays the recorded camera back in game.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <cctype>
#include <string>
#include <thread>
#include <vector>

#include <zlib.h>

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"
#include "SKSEMenuFramework.h"

namespace {
    namespace fs = std::filesystem;
    constexpr double SCC[7] = { 10, 10, 10, 1e4, 1e4, 1e4, 1e4 };
    constexpr double SCV[7] = { 100, 100, 100, 1e4, 1e4, 1e4, 1e3 };
    constexpr double SCB[8] = { 1e3, 1e3, 1e3, 1e3, 10, 10, 10, 1e3 };
    constexpr double SCF = 1e3;
    constexpr const char* NAMES[23] = { "seq", "text", "hdr", "cam", "id", "flg", "meta", "x", "y", "z", "ax", "ay", "az", "sc",
                                        "b0", "b1", "b2", "b3", "b4", "b5", "b6", "b7", "f" };

    struct CamKey { std::int64_t t; float c[7]; };  // t in ms; c = x y z qx qy qz qw (world)
    std::vector<CamKey> g_cam;
    std::mutex g_mx;
    std::string g_status = "No recording loaded.";
    struct Rec { std::string folder, name; };       // folder = path below DirectorModeRecordings ("" = top level)
    std::vector<Rec> g_recs;
    std::vector<std::string> g_folders;             // newest first
    int g_folderSel = 0;
    std::vector<int> g_shown;                       // indexes into g_recs for the selected folder
    int g_sel = 0;
    std::atomic<bool> g_loading{ false };
    std::atomic<long> g_ticks{ 0 };
    double g_lastDiag = 0;

    // playback state
    std::atomic<bool> g_play{ false };   // camera takeover on
    std::atomic<bool> g_paused{ false };
    std::atomic<double> g_pos{ 0 };      // seconds
    float g_speed = 1.0f;
    double g_lastTick = 0;

    fs::path RecDir() {
        auto logDir = SKSE::log::log_directory();
        if (!logDir) return {};
        return logDir->parent_path().parent_path() / "Skyrim Special Edition" / "SKSE" / "DirectorModeRecordings";
    }
    fs::path EdDir() {
        auto d = RecDir().parent_path() / "DirectorMode_Editor";
        std::error_code ec; fs::create_directories(d, ec);
        return d;
    }
    void Log(const std::string& s) {
        SKSE::log::info("{}", s);
        std::ofstream f(EdDir() / "DirectorMode_Editor.log", std::ios::app);
        f << s << "\n";
    }

    // ---- .dmz reader (port of the viewer's dmz.js). Keeps only the camera; everything else is decoded and skipped for now.
    struct Stream { const std::uint8_t* p; const std::uint8_t* e; };
    std::uint64_t Rd(Stream& s) {
        std::uint64_t v = 0, m = 1;
        for (;;) {
            if (s.p >= s.e) return 0;
            std::uint8_t b = *s.p++;
            v += (std::uint64_t)(b & 127) * m; m *= 128;
            if (!(b & 128)) break;
        }
        return v;
    }
    std::int64_t Rz(Stream& s) { std::uint64_t v = Rd(s); return (v & 1) ? -(std::int64_t)((v + 1) / 2) : (std::int64_t)(v / 2); }

    bool Inflate(const std::uint8_t* in, std::uint32_t inLen, std::vector<std::uint8_t>& out, std::uint32_t rawLen) {
        out.resize(rawLen);
        z_stream z{}; if (inflateInit2(&z, -15) != Z_OK) return false;
        z.next_in = const_cast<Bytef*>(in); z.avail_in = inLen; z.next_out = out.data(); z.avail_out = rawLen;
        int r = inflate(&z, Z_FINISH); inflateEnd(&z);
        return (r == Z_STREAM_END) && z.total_out == rawLen;
    }

    // The recorded player: position/angle per sample, plus bones when that sample carried them.
    struct ActKey { std::int64_t t = 0; float v[7] = {}; bool hasB = false; std::vector<std::array<float, 8>> b; bool hasF = false; std::vector<float> f[4]; };
    std::vector<ActKey> g_track;                 // guarded by g_mx
    std::vector<std::string> g_trackBones;       // bone names for the recorded player (guarded by g_mx)
    std::vector<ActKey> g_loadTrackBuf;          // filled while a file is read
    std::vector<std::string> g_loadBones;
    std::map<std::uint32_t, std::vector<std::string>> g_loadSkel;   // every skeleton line, by actor id (it can come before the actor line)
    std::uint32_t g_loadPlayerId = 0;
    std::vector<ActKey>* g_loadTrack = nullptr;
    // Every other recorded actor close to the camera: position keys (and bones for the nearest) so stand-ins can be played back.
    struct ActorInfo { std::uint32_t id = 0; std::string bq, name, race; bool pc = false, dead = false; int sex = -1; std::vector<std::string> worn; std::int64_t lastBoneT = -100000; struct Look { std::int64_t t = 0; std::vector<std::string> worn; std::vector<std::string> att; }; std::vector<Look> looks; std::vector<ActKey> keys; };
    std::map<std::uint32_t, ActorInfo> g_actors;       // guarded by g_mx
    std::map<std::uint32_t, ActorInfo> g_loadActors;   // filled while a file is read
    // Scene props (objects that are not actors: tentacles, toys, furniture) written by the Recorder as "propdef" and "prop" lines.
    struct PropKey { std::int64_t t = 0; float p[3] = {}, q[4] = { 0, 0, 0, 1 }, s = 1; bool hasB = false; std::vector<std::array<float, 8>> b; };
    struct PropInfo { std::uint32_t id = 0; std::string bq, name; int ft = 0; bool dyn = false; std::vector<std::string> names; std::vector<PropKey> keys; };
    std::map<std::uint32_t, PropInfo> g_props, g_loadProps;   // g_props guarded by g_mx
    std::map<std::uint32_t, std::vector<std::string>> g_actorBones;   // bone names by actor id (guarded by g_mx)
    long g_boneBudget = 0; std::map<long, int> g_winCount;   // bone keys kept per 10-second window while loading
                                  // how many more bone keys may be kept in memory while loading
    struct ActState { std::int64_t v[7] = {}; std::vector<std::array<std::int64_t, 8>> b; std::vector<std::int64_t> f[4]; };

    // Where the recording happened (from the Recorder's first "place" line).
    struct Place { bool valid = false, interior = false; std::string cellEd, wsEd, cellName, wsName, cellQ; double x = 0, y = 0, z = 0; };
    Place g_place;
    struct PlaceEv { double t = 0, rel = 0; Place p; std::string key; };
    std::vector<PlaceEv> g_places;      // zone changes in the recording (guarded by g_mx), one per real change
    std::vector<PlaceEv> g_loadEv;      // filled while a file is read
    std::string JsonStr(const std::string& l, const char* key) {
        auto k = std::string("\"") + key + "\":\"";
        auto p = l.find(k);
        if (p == std::string::npos) return {};
        p += k.size(); std::string out;
        while (p < l.size() && l[p] != '"') { if (l[p] == '\\' && p + 1 < l.size()) p++; out += l[p++]; }
        return out;
    }
    double JsonNum(const std::string& l, const char* key) {
        auto k = std::string("\"") + key + "\":";
        auto p = l.find(k);
        return p == std::string::npos ? 0.0 : std::strtod(l.c_str() + p + k.size(), nullptr);
    }
    void NotePlace(const char* line, std::size_t n, Place& out) {
        static const char kTag[] = "{\"ev\":\"place\"";
        if (n < 20 || std::strncmp(line, kTag, sizeof(kTag) - 1) != 0) return;
        std::string l(line, n);
        PlaceEv ev; Place& p = ev.p;
        p.cellEd = JsonStr(l, "ce"); p.wsEd = JsonStr(l, "we"); p.cellName = JsonStr(l, "cn"); p.wsName = JsonStr(l, "wn"); p.cellQ = JsonStr(l, "cq");
        p.interior = JsonNum(l, "int") != 0; p.x = JsonNum(l, "x"); p.y = JsonNum(l, "y"); p.z = JsonNum(l, "z");
        p.valid = true; ev.t = JsonNum(l, "t");
        ev.key = p.interior ? "I:" + p.cellEd : "W:" + p.wsEd;
        g_loadEv.push_back(ev);
        if (!out.valid) out = p;
    }
    // Sort the zone changes, drop repeats (walking between exterior cells), and give each a time in playback seconds.
    void FinishPlaces(const std::vector<CamKey>& cams) {
        std::sort(g_loadEv.begin(), g_loadEv.end(), [](const PlaceEv& a, const PlaceEv& b) { return a.t < b.t; });
        std::vector<PlaceEv> out;
        const double t0 = cams.empty() ? 0.0 : (double)cams.front().t;
        for (auto& e : g_loadEv) {
            if (!out.empty() && out.back().key == e.key) continue;
            if (e.key.size() <= 2) continue;   // no editor id: cannot travel there
            e.rel = std::max(0.0, (e.t - t0) / 1000.0);
            // The recording has no camera samples while the game loads. If this change falls inside such a gap,
            // start the travel right where the gap begins (the camera is held there), not at the end of it.
            {
                auto it = std::upper_bound(cams.begin(), cams.end(), (std::int64_t)e.t, [](std::int64_t v, const CamKey& k) { return v < k.t; });
                if (it != cams.begin() && it != cams.end()) {
                    const CamKey& a = *(it - 1); const CamKey& b = *it;
                    if (b.t - a.t > 1500) e.rel = (a.t - t0) / 1000.0 + 0.1;
                }
            }
            out.push_back(e);
        }
        std::lock_guard<std::mutex> lk(g_mx); g_places = std::move(out);
    }
    Place* g_loadPlace = nullptr;   // filled while a file is read

    // The player's actor event gives her id; her skeleton line gives the bone names (in the order of the "b" rows).
    std::vector<double> JsonNums(const std::string& l, const char* key) {   // every number inside the array after "key":[ (nested arrays are flattened)
        std::vector<double> v; auto p = l.find(std::string("\"") + key + "\":["); if (p == std::string::npos) return v;
        p = l.find('[', p); int depth = 0;
        for (const char* c = l.c_str() + p; *c; ) {
            if (*c == '[') { depth++; c++; } else if (*c == ']') { if (--depth == 0) break; c++; }
            else if (*c == ',' || *c == ' ') c++;
            else { char* e = nullptr; double d = std::strtod(c, &e); if (e == c) break; v.push_back(d); c = e; }
        }
        return v;
    }
    void NoteProp(const char* line, std::size_t n) {
        std::string l(line, n);
        const auto id = (std::uint32_t)JsonNum(l, "id");
        auto& pi = g_loadProps[id]; pi.id = id;
        if (std::strncmp(line, "{\"ev\":\"propdef\"", 17) == 0) {
            pi.bq = JsonStr(l, "bq"); pi.name = JsonStr(l, "n"); pi.ft = (int)JsonNum(l, "ft"); pi.dyn = JsonNum(l, "dyn") != 0;
            auto p = l.find("\"names\":["); pi.names.clear();
            if (p != std::string::npos) {
                p += 9;
                while (p < l.size() && l[p] != ']') {
                    if (l[p] == '"') { ++p; std::string nm; while (p < l.size() && l[p] != '"') { if (l[p] == '\\' && p + 1 < l.size()) ++p; nm += l[p++]; } pi.names.push_back(nm); }
                    ++p;
                }
            }
            return;
        }
        PropKey k; k.t = (std::int64_t)JsonNum(l, "t"); k.s = (float)JsonNum(l, "s");
        auto pv = JsonNums(l, "p"); auto qv = JsonNums(l, "q");
        if (pv.size() < 3 || qv.size() < 4) return;
        for (int i = 0; i < 3; i++) k.p[i] = (float)pv[i];
        for (int i = 0; i < 4; i++) k.q[i] = (float)qv[i];
        auto bv = JsonNums(l, "b");
        if (!bv.empty() && bv.size() % 8 == 0) { k.hasB = true; k.b.resize(bv.size() / 8); for (std::size_t i = 0; i < k.b.size(); i++) for (int q = 0; q < 8; q++) k.b[i][q] = (float)bv[i * 8 + q]; }
        if (pi.keys.size() < 20000) pi.keys.push_back(std::move(k));
    }
    void NoteActor(const char* line, std::size_t n) {
        if (n < 20 || line[0] != '{') return;
        if (std::strncmp(line, "{\"ev\":\"prop", 13) == 0) { NoteProp(line, n); return; }
        if (std::strncmp(line, "{\"ev\":\"actor\"", 13) == 0) {
            std::string l(line, n);
            if (JsonNum(l, "pc") != 0 && !g_loadPlayerId) g_loadPlayerId = (std::uint32_t)JsonNum(l, "id");
            auto& ai = g_loadActors[(std::uint32_t)JsonNum(l, "id")];
            ai.id = (std::uint32_t)JsonNum(l, "id"); ai.bq = JsonStr(l, "bq"); ai.name = JsonStr(l, "n"); ai.race = JsonStr(l, "race");
            ai.pc = JsonNum(l, "pc") != 0; ai.dead = JsonNum(l, "dead") != 0;
            return;
        }
        static const char kLook[] = "{\"ev\":\"look\"";
        if (std::strncmp(line, kLook, sizeof(kLook) - 1) == 0) {
            std::string l(line, n);
            auto& ai = g_loadActors[(std::uint32_t)JsonNum(l, "id")];
            if (ai.sex < 0) ai.sex = (int)JsonNum(l, "sex");
            ai.id = (std::uint32_t)JsonNum(l, "id");
            auto p = l.find("\"worn\":["); if (p == std::string::npos) return;
            p += 8;
            ActorInfo::Look lk; lk.t = (std::int64_t)JsonNum(l, "t");
            while (p < l.size() && l[p] != ']') {
                if (l[p] == '"') {
                    ++p; std::string q;
                    while (p < l.size() && l[p] != '"') { if (l[p] == '\\' && p + 1 < l.size()) ++p; q += l[p++]; }
                    lk.worn.push_back(q);
                }
                ++p;
            }
            {   // attached parts: "name|hidden|scale" strings
                auto pa = l.find("\"att\":["); if (pa != std::string::npos) {
                    pa += 7;
                    while (pa < l.size() && l[pa] != ']') {
                        if (l[pa] == '"') {
                            ++pa; std::string q;
                            while (pa < l.size() && l[pa] != '"') { if (l[pa] == '\\' && pa + 1 < l.size()) ++pa; q += l[pa++]; }
                            lk.att.push_back(q);
                        }
                        ++pa;
                    }
                }
            }
            if (ai.looks.empty()) ai.worn = lk.worn;   // the first look line is the starting outfit
            if (ai.looks.size() < 400) ai.looks.push_back(std::move(lk));
            return;
        }
        if (std::strncmp(line, "{\"skeleton\":", 12) == 0) {
            std::string l(line, n);
            const std::uint32_t sid = (std::uint32_t)JsonNum(l, "id");
            auto p = l.find("\"bones\":["); if (p == std::string::npos) return;
            p += 9; std::vector<std::string> names;
            while (p < l.size() && l[p] != ']') {
                if (l[p] == '"') {
                    ++p; std::string nm;
                    while (p < l.size() && l[p] != '"') { if (l[p] == '\\' && p + 1 < l.size()) ++p; nm += l[p++]; }
                    names.push_back(nm);
                }
                ++p;
            }
            if (!names.empty()) g_loadSkel[sid] = names;
        }
    }
    void StartTrack() { g_loadProps.clear(); g_loadActors.clear(); g_winCount.clear(); g_boneBudget = 40000; g_loadTrackBuf.clear(); g_loadBones.clear(); g_loadSkel.clear(); g_loadPlayerId = 0; g_loadTrack = &g_loadTrackBuf; }
    void FinishTrack() {
        g_loadTrack = nullptr;
        if (auto it = g_loadSkel.find(g_loadPlayerId ? g_loadPlayerId : 0x14u); it != g_loadSkel.end()) g_loadBones = it->second;
        std::lock_guard<std::mutex> lk(g_mx);
        g_track = std::move(g_loadTrackBuf); g_loadTrackBuf.clear(); g_trackBones = g_loadBones;
        g_props.clear();
        for (auto& kv : g_loadProps) if (!kv.second.keys.empty() && kv.second.bq.size() > 2) g_props[kv.first] = std::move(kv.second);
        g_loadProps.clear();
        g_actors.clear();
        for (auto& kv : g_loadActors) if (kv.second.pc || kv.second.keys.size() >= 2) g_actors[kv.first] = std::move(kv.second);
        g_loadActors.clear(); g_actorBones = g_loadSkel;
    }

    // A sample line: {"t":N,[extra keys,]"cam":[x,y,z,qx,qy,qz,qw],...}
    bool ParseCamLine(const char* line, std::size_t n, std::vector<CamKey>& cams) {
        NoteActor(line, n);
        if (g_loadPlace) NotePlace(line, n, *g_loadPlace);
        if (n < 12 || std::strncmp(line, "{\"t\":", 5) != 0) return false;
        std::string tmp(line, std::min<std::size_t>(n, 400));   // the camera is always near the start of the line
        char* e = nullptr;
        const long long t = std::strtoll(tmp.c_str() + 5, &e, 10);
        if (!e) return false;
        const char* camAt = std::strstr(e, "\"cam\":[");
        if (!camAt || camAt - e > 40) return false;
        const char* q = camAt + 7; CamKey ck; ck.t = t;
        for (int i = 0; i < 7; i++) {
            char* nx = nullptr; ck.c[i] = (float)std::strtod(q, &nx);
            if (nx == q) return false;
            q = (*nx == ',') ? nx + 1 : nx;
        }
        cams.push_back(ck);
        return true;
    }

    bool ReadBlock(const std::uint8_t* d, std::size_t size, std::size_t& pos, int nStreams, std::vector<CamKey>& cams) {
        if (pos + 8 > size) return false;
        std::uint32_t pl, rl; std::memcpy(&pl, d + pos, 4); std::memcpy(&rl, d + pos + 4, 4);
        if (pos + 8 + pl > size) return false;
        std::vector<std::uint8_t> raw;
        if (!Inflate(d + pos + 8, pl, raw, rl)) return false;
        pos += 8 + pl;
        Stream hd{ raw.data(), raw.data() + raw.size() };
        std::uint64_t len[24] = {}; for (int i = 0; i < nStreams; i++) len[i] = Rd(hd);   // DMZ2 has one more column (extra keys such as pz/fp), not needed for the camera
        Stream sv[24]; const std::uint8_t* p = hd.p;
        for (int i = 0; i < nStreams; i++) { sv[i] = { p, p + len[i] }; p += len[i]; }
        enum { SEQ, TEXT, HDR, CAM, ID, FLG, META, X, Y, Z, AX, AY, AZ, SC, B0, F = 22 };
        std::int64_t t = 0, cam[7] = {};
        std::vector<std::pair<std::uint32_t, ActState>> acts;  // small (<=8 actors); linear lookup
        auto get = [&](std::uint32_t id) -> ActState& {
            for (auto& a : acts) if (a.first == id) return a.second;
            acts.emplace_back(id, ActState{}); return acts.back().second;
        };
        // note: actor delta state restarts every block (blocks are independent in the writer)
        while (sv[SEQ].p < sv[SEQ].e) {
            std::uint8_t k = *sv[SEQ].p++;
            if (k == 1) { auto l = Rd(sv[TEXT]); ParseCamLine((const char*)sv[TEXT].p, (std::size_t)l, cams); sv[TEXT].p += l; continue; }
            t += Rz(sv[HDR]);
            auto na = Rd(sv[HDR]);
            for (int i = 0; i < 7; i++) cam[i] += Rz(sv[CAM]);
            CamKey ck; ck.t = t; for (int i = 0; i < 7; i++) ck.c[i] = (float)(cam[i] / SCC[i]);
            cams.push_back(ck);
            for (std::uint64_t j = 0; j < na; j++) {
                auto id = (std::uint32_t)Rd(sv[ID]);
                ActState& s = get(id);
                std::uint8_t fl = *sv[FLG].p++;
                if (fl & 4) { auto l = Rd(sv[META]); sv[META].p += l; }
                for (int i = 0; i < 7; i++) s.v[i] += Rz(sv[X + i]);
                if (fl & 1) {
                    auto nb = Rd(sv[B0]); s.b.resize(nb);
                    for (std::uint64_t i = 0; i < nb; i++) for (int q = 0; q < 8; q++) s.b[i][q] += Rz(sv[B0 + q]);
                }
                if (fl & 2) for (int g = 0; g < 4; g++) {
                    auto n = Rd(sv[F]); s.f[g].resize(n);
                    for (std::uint64_t i = 0; i < n; i++) s.f[g][i] += Rz(sv[F]);
                }
                if (g_loadTrack && g_loadPlayerId && id == g_loadPlayerId) {
                    ActKey k; k.t = t;
                    for (int i = 0; i < 7; i++) k.v[i] = (float)(s.v[i] / SCV[i]);
                    k.hasB = (fl & 1) != 0;
                    if (fl & 2) { k.hasF = true; for (int g = 0; g < 4; g++) { k.f[g].resize(s.f[g].size()); for (std::size_t i = 0; i < s.f[g].size(); i++) k.f[g][i] = (float)(s.f[g][i] / 1000.0); } }
                    if (k.hasB) {
                        k.b.resize(s.b.size());
                        for (std::size_t i = 0; i < s.b.size(); i++) for (int q = 0; q < 8; q++) k.b[i][q] = (float)(s.b[i][q] / SCB[q]);
                    }
                    g_loadTrack->push_back(std::move(k));
                } else if (g_loadTrack && id != g_loadPlayerId) {
                    const double dx = s.v[0] / SCV[0] - cam[0] / SCC[0], dy = s.v[1] / SCV[1] - cam[1] / SCC[1], dz = s.v[2] / SCV[2] - cam[2] / SCC[2];
                    const double d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < 4000.0 * 4000.0) {
                        ActKey k; k.t = t;
                        for (int i = 0; i < 7; i++) k.v[i] = (float)(s.v[i] / SCV[i]);
                        if ((fl & 2) && d2 < 900.0 * 900.0) { k.hasF = true; for (int g = 0; g < 4; g++) { k.f[g].resize(s.f[g].size()); for (std::size_t i = 0; i < s.f[g].size(); i++) k.f[g][i] = (float)(s.f[g][i] / 1000.0); } }
                        auto& ai2 = g_loadActors[id];
                        const long win = (long)(t / 10000);
                        if ((fl & 1) && d2 < 1800.0 * 1800.0 && g_boneBudget > 0 && g_winCount[win] < 1300 && t - ai2.lastBoneT >= 240) {
                            ai2.lastBoneT = t;
                            k.hasB = true; g_boneBudget--; g_winCount[win]++;
                            k.b.resize(s.b.size());
                            for (std::size_t i = 0; i < s.b.size(); i++) for (int q = 0; q < 8; q++) k.b[i][q] = (float)(s.b[i][q] / SCB[q]);
                        }
                        g_loadActors[id].keys.push_back(std::move(k));
                    }
                }
            }
        }
        return true;
    }

    void LoadFile(fs::path path) {
        g_loading = true;
        Place pl; g_loadPlace = &pl; g_loadEv.clear(); StartTrack();
        std::vector<CamKey> cams;
        std::string msg;
        if (path.extension() == ".jsonl") {   // plain recording: stream it, keep only the camera
            std::ifstream jf(path, std::ios::binary);
            std::string line; std::size_t lines = 0;
            while (std::getline(jf, line)) {
                if (ParseCamLine(line.c_str(), line.size(), cams)) lines++;
            }
            msg = std::format("{}: {} camera samples, {:.1f} s", path.filename().string(), cams.size(),
                              cams.empty() ? 0.0 : (cams.back().t - cams.front().t) / 1000.0);
            g_loadPlace = nullptr; FinishPlaces(cams); FinishTrack();
            { std::lock_guard<std::mutex> lk(g_mx); g_cam = std::move(cams); g_status = msg; g_place = pl; }
            g_pos = 0; Log(msg); g_loading = false; return;
        }
        std::ifstream f(path, std::ios::binary);
        std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (data.size() < 4 || (std::memcmp(data.data(), "DMZ1", 4) != 0 && std::memcmp(data.data(), "DMZ2", 4) != 0)) {
            msg = "Not a .dmz file: " + path.filename().string();
        } else {
            std::size_t pos = 4; int blocks = 0;
            while (pos < data.size()) {
                if (!ReadBlock(data.data(), data.size(), pos, std::memcmp(data.data(), "DMZ2", 4) == 0 ? 24 : 23, cams)) { msg = "Stopped at a damaged block (kept what was read). "; break; }
                blocks++;
            }
            msg += std::format("{}: {} blocks, {} camera samples, {:.1f} s", path.filename().string(), blocks, cams.size(),
                               cams.empty() ? 0.0 : (cams.back().t - cams.front().t) / 1000.0);
        }
        g_loadPlace = nullptr; FinishPlaces(cams); FinishTrack();
        {
            std::lock_guard<std::mutex> lk(g_mx);
            g_cam = std::move(cams); g_status = msg; g_place = pl;
        }
        g_pos = 0;
        Log(msg);
        g_loading = false;
    }

    bool NaturalLess(const std::string& a, const std::string& b) {   // part2 before part10
        std::size_t i = 0, j = 0;
        while (i < a.size() && j < b.size()) {
            if (std::isdigit((unsigned char)a[i]) && std::isdigit((unsigned char)b[j])) {
                std::size_t i2 = i, j2 = j;
                while (i2 < a.size() && std::isdigit((unsigned char)a[i2])) i2++;
                while (j2 < b.size() && std::isdigit((unsigned char)b[j2])) j2++;
                auto na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
                while (na.size() > 1 && na[0] == '0') na.erase(0, 1);
                while (nb.size() > 1 && nb[0] == '0') nb.erase(0, 1);
                if (na.size() != nb.size()) return na.size() < nb.size();
                if (na != nb) return na < nb;
                i = i2; j = j2;
            } else {
                if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[j])) return std::tolower((unsigned char)a[i]) < std::tolower((unsigned char)b[j]);
                i++; j++;
            }
        }
        return a.size() - i < b.size() - j;
    }

    void ShowFolder() {
        g_shown.clear();
        if (g_folderSel < 0 || g_folderSel >= (int)g_folders.size()) return;
        for (int i = 0; i < (int)g_recs.size(); i++) if (g_recs[i].folder == g_folders[g_folderSel]) g_shown.push_back(i);
        std::sort(g_shown.begin(), g_shown.end(), [](int a, int b) { return NaturalLess(g_recs[a].name, g_recs[b].name); });
        g_sel = 0;
    }

    void Rescan() {
        g_recs.clear(); g_folders.clear();
        std::map<std::string, fs::file_time_type> newest;
        std::error_code ec;
        const auto root = RecDir();
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code ec2;
            if (!it->is_regular_file(ec2)) continue;
            auto ext = it->path().extension();
            if (ext != ".dmz" && ext != ".jsonl") continue;
            auto rel = fs::relative(it->path().parent_path(), root, ec2);
            std::string folder = (rel.empty() || rel == ".") ? std::string{} : rel.generic_string();
            g_recs.push_back({ folder, it->path().filename().string() });
            auto tm = it->last_write_time(ec2);
            auto f = newest.find(folder);
            if (f == newest.end() || f->second < tm) newest[folder] = tm;
        }
        for (auto& kv : newest) g_folders.push_back(kv.first);
        std::sort(g_folders.begin(), g_folders.end(), [&](const std::string& a, const std::string& b) { return newest[a] > newest[b]; });
        if (g_folderSel >= (int)g_folders.size()) g_folderSel = 0;
        ShowFolder();
    }

    // ---- camera playback
    RE::NiMatrix3 FromQuat(float x, float y, float z, float w) {
        const float n = std::sqrt(x * x + y * y + z * z + w * w);
        if (n > 0) { x /= n; y /= n; z /= n; w /= n; }
        RE::NiMatrix3 m;
        m.entry[0][0] = 1 - 2 * (y * y + z * z); m.entry[0][1] = 2 * (x * y - z * w);     m.entry[0][2] = 2 * (x * z + y * w);
        m.entry[1][0] = 2 * (x * y + z * w);     m.entry[1][1] = 1 - 2 * (x * x + z * z); m.entry[1][2] = 2 * (y * z - x * w);
        m.entry[2][0] = 2 * (x * z - y * w);     m.entry[2][1] = 2 * (y * z + x * w);     m.entry[2][2] = 1 - 2 * (x * x + y * y);
        return m;
    }

    bool Sample(double sec, float out[7]) {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_cam.size() < 2) return false;
        const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
        auto it = std::upper_bound(g_cam.begin(), g_cam.end(), t, [](std::int64_t v, const CamKey& k) { return v < k.t; });
        if (it == g_cam.begin()) { std::memcpy(out, g_cam.front().c, 28); return true; }
        if (it == g_cam.end()) { std::memcpy(out, g_cam.back().c, 28); return false; }
        const CamKey& b = *it; const CamKey& a = *(it - 1);
        if (b.t - a.t > 1500) { std::memcpy(out, a.c, 28); return true; }   // a load gap: hold the last view instead of flying across the world
        const float u = b.t > a.t ? float(t - a.t) / float(b.t - a.t) : 0.f;
        for (int i = 0; i < 3; i++) out[i] = a.c[i] + (b.c[i] - a.c[i]) * u;
        float dot = 0; for (int i = 3; i < 7; i++) dot += a.c[i] * b.c[i];
        const float sg = dot < 0 ? -1.f : 1.f;
        for (int i = 3; i < 7; i++) out[i] = a.c[i] + (b.c[i] * sg - a.c[i]) * u;
        return true;
    }

    // The game's free camera moves the view itself every frame (WASD), which fought with our writes.
    // While playback is on we replace that state's Update so ours is the only thing moving the camera.
    void Tick();
    void TimelineShow(bool on);
    MENU_WINDOW g_newTimeWin = nullptr;
    RE::ObjectRefHandle g_lightRef;   // the light that follows the camera
    std::atomic<bool> g_camLight{ true };
    std::atomic<int> g_lightPick{ 0 };
    void NewTimelineShow(bool on);
    bool g_tlWasOpen = false; double g_tlReopenAt = 0;
    using UpdateFn = void (*)(RE::TESCameraState*, RE::BSTSmartPointer<RE::TESCameraState>&);
    UpdateFn g_origUpdate = nullptr;
    bool g_hooked = false;
    void HookedUpdate(RE::TESCameraState* self, RE::BSTSmartPointer<RE::TESCameraState>& next) {
        if (g_play.load()) { Tick(); return; }
        if (g_origUpdate) g_origUpdate(self, next);
    }
    void InstallHook(RE::TESCameraState* st) {
        if (g_hooked || !st) return;
        auto vtbl = *reinterpret_cast<std::uintptr_t**>(st);
        g_origUpdate = reinterpret_cast<UpdateFn>(vtbl[3]);   // slot 3 = Update (0 dtor, 1 Begin, 2 End, 3 Update)
        REL::safe_write(reinterpret_cast<std::uintptr_t>(&vtbl[3]), reinterpret_cast<std::uintptr_t>(&HookedUpdate));
        g_hooked = true;
        Log("Free camera hook installed");
    }

    // ---- auto travel: go to the recorded place before playback, come back to where you were afterwards
    struct Origin { bool valid = false, interior = false; std::string cellEd, wsEd, cellQ; double x = 0, y = 0, z = 0; };
    Origin g_origin;
    std::atomic<bool> g_busy{ false }, g_cancel{ false }, g_traveled{ false };
    std::atomic<bool> g_auto{ true };
    std::atomic<bool> g_travelBusy{ false };   // a zone change during playback is in progress: the recording waits
    std::atomic<int> g_curPlaceIdx{ -1 };
    std::string g_note;   // short status line for the UI (game thread + worker, guarded by g_mx)
    void Note(const std::string& s) { std::lock_guard<std::mutex> lk(g_mx); g_note = s; Log(s); }

    // Run a function on the game thread and wait for its result (called from the worker thread only).
    template <class F> auto OnGame(F f, double timeoutSec = 60.0) -> decltype(f()) {
        auto pr = std::make_shared<std::promise<decltype(f())>>();
        auto fu = pr->get_future();
        SKSE::GetTaskInterface()->AddTask([pr, f]() mutable { pr->set_value(f()); });
        if (fu.wait_for(std::chrono::duration<double>(timeoutSec)) != std::future_status::ready) return decltype(f()){};
        return fu.get();
    }
    // "Plugin.esp|LOCALID" for a form, same text the Recorder writes (cq / bq).
    std::string QualifiedId(const RE::TESForm* f) {
        if (!f) return {};
        auto id = f->GetFormID();
        const RE::TESFile* file = f->GetFile(0);
        if (!file) return {};
        const std::uint32_t local = (id >> 24) == 0xFE ? (id & 0xFFF) : (id & 0xFFFFFF);
        return std::format("{}|{:X}", file->GetFilename(), local);
    }
    RE::TESObjectCELL* FindCell(const std::string& q, const std::string& editorId) {
        if (auto bar = q.find('|'); bar != std::string::npos && bar > 0) {
            char* end = nullptr;
            const auto local = (RE::FormID)std::strtoul(q.c_str() + bar + 1, &end, 16);
            if (auto dh = RE::TESDataHandler::GetSingleton())
                if (auto c = dh->LookupForm<RE::TESObjectCELL>(local, std::string_view(q.data(), bar))) return c;
        }
        if (!editorId.empty()) return RE::TESForm::LookupByEditorID<RE::TESObjectCELL>(editorId);
        return nullptr;
    }
    Origin CaptureHere() {
        Origin o;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return o;
        auto cell = pc->GetParentCell(); if (!cell) return o;
        o.interior = cell->IsInteriorCell();
        if (auto e = cell->GetFormEditorID()) o.cellEd = e;
        o.cellQ = QualifiedId(cell);
        if (auto ws = pc->GetWorldspace()) if (auto e = ws->GetFormEditorID()) o.wsEd = e;
        auto p = pc->GetPosition(); o.x = p.x; o.y = p.y; o.z = p.z;
        o.valid = o.interior ? !o.cellEd.empty() : !o.wsEd.empty();
        return o;
    }
    // The starting place is also kept in a small file, so a crash or quit mid-playback cannot lose it.
    Origin g_saved;
    fs::path StartFile() { return EdDir() / "start.txt"; }
    void SaveStart(const Origin& o) {
        std::ofstream f(StartFile(), std::ios::trunc);
        f << "interior=" << (o.interior ? 1 : 0) << "\ncellEd=" << o.cellEd << "\nwsEd=" << o.wsEd << "\ncellQ=" << o.cellQ
          << "\nx=" << o.x << "\ny=" << o.y << "\nz=" << o.z << "\n";
    }
    void ClearStart() { std::error_code ec; fs::remove(StartFile(), ec); g_saved = Origin{}; }
    void LoadStart() {
        g_saved = Origin{};
        std::ifstream f(StartFile()); if (!f) return;
        Origin o; std::string ln;
        while (std::getline(f, ln)) {
            auto eq = ln.find('='); if (eq == std::string::npos) continue;
            const std::string k = ln.substr(0, eq), v = ln.substr(eq + 1);
            if (k == "interior") o.interior = v == "1"; else if (k == "cellEd") o.cellEd = v; else if (k == "wsEd") o.wsEd = v;
            else if (k == "cellQ") o.cellQ = v; else if (k == "x") o.x = std::atof(v.c_str()); else if (k == "y") o.y = std::atof(v.c_str()); else if (k == "z") o.z = std::atof(v.c_str());
        }
        o.valid = o.interior ? !o.cellEd.empty() : !o.wsEd.empty();
        g_saved = o;
        if (o.valid) Log("A saved starting place was found: " + (o.interior ? o.cellEd : o.wsEd));
    }
    bool IsLoading() {
        auto ui = RE::UI::GetSingleton();
        return ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
    }
    // True once the player stands in the wanted cell/worldspace and no loading screen is up.
    bool ArrivedAt(bool interior, const std::string& cellEd, const std::string& wsEd) {
        if (IsLoading()) return false;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc || !pc->Is3DLoaded()) return false;
        auto here = CaptureHere();
        if (!here.valid) return false;
        if (interior) return here.interior && here.cellEd == cellEd;
        return !here.interior && here.wsEd == wsEd;
    }
    // Travels (coc / cow), waits for the load, then puts the player at x,y,z. Worker thread only.
    bool TravelTo(bool interior, const std::string& cellEd, const std::string& wsEd, const std::string& cellQ, double x, double y, double z) {
        // The engine's own "center on cell" (what coc uses), no console script. Runs on the game thread.
        const bool started = OnGame([=] {
            auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return false;
            auto cell = FindCell(cellQ, interior ? cellEd : std::string());
            if (!cell) { Log("Travel: could not find the recorded cell (" + cellQ + " / " + cellEd + ")"); return false; }
            Log("Travel: moving the player to the recorded cell");
            return pc->CenterOnCell(cell);
        });
        if (!started) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // let the load screen start
        for (int i = 0; i < 240 && !g_cancel.load(); i++) {              // up to 60 s
            if (OnGame([=] { return ArrivedAt(interior, cellEd, wsEd); })) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2000));   // let the world settle
                OnGame([=] { if (auto pc = RE::PlayerCharacter::GetSingleton()) pc->SetPosition(RE::NiPoint3{ (float)x, (float)y, (float)z + 5.f }, true); return true; });
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                for (int k = 0; k < 24 && !g_cancel.load() && OnGame([] { return IsLoading(); }); k++) std::this_thread::sleep_for(std::chrono::milliseconds(250));
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));   // let the surroundings stream in
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        return false;
    }

    // ---- stand-in actor: a copy of the player's character that follows the recorded player path
    std::atomic<bool> g_useStandIn{ true }, g_poseBones{ true }, g_fullBones{ false };   // g_fullBones: also copy bone positions and scale (can stretch bodies that differ from the recorded one)
    // 2 = genital / mouth / soft-body bones: position and scale are copied too (penetration and BJ physics live there)
    inline bool IsFullBone(const char* c) {
        if (!c) return false;
        static const char* k[] = { "Genital", "Penis", "Scrot", "Vagina", "Pussy", "Clitor", "Anus", "Anal", "Labia", "Breast", "Butt", "Belly", "Jaw", "Tongue", "Lip", "Mouth", "Teeth", "Cheek", "Nose", "Throat" };
        for (auto* w : k) if (std::strstr(c, w)) return true;
        return false;
    }
    std::atomic<bool> g_physBones{ true };
    inline bool KeepTranslate(const RE::BSFixedString& n);
    inline void ApplyBoneT(RE::NiAVObject* nd, const RE::BSFixedString& name, const std::array<float, 8>& b) {
        nd->local.rotate = FromQuat(b[0], b[1], b[2], b[3]);
        const bool full = g_fullBones.load() || (g_physBones.load() && IsFullBone(name.c_str()));
        if (full || KeepTranslate(name)) nd->local.translate = { b[4], b[5], b[6] };
        if (full && b[7] > 0.01f && b[7] < 20.f) nd->local.scale = b[7];
    }
    inline bool KeepTranslate(const RE::BSFixedString& n) { const char* c = n.c_str(); return c && (std::strstr(c, "COM") || std::strstr(c, "Pelvis") || std::strstr(c, "Root")); }
    RE::ObjectRefHandle g_standIn;
    std::vector<RE::BSFixedString> g_boneKeys;   // game thread only
    bool g_boneLogged = false;
    std::atomic<double> g_spawnAt{ 0 };
    std::atomic<bool> g_standBusy{ false };
    double NowSec() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    // Other recorded actors brought back as stand-ins (game thread only).
    struct OutfitState { int idx = -2; std::set<std::string> eq, added; };
    struct Crowd { RE::ObjectRefHandle h, real; std::uint32_t id = 0; std::vector<RE::BSFixedString> keys; double born = 0; OutfitState out; };
    struct Dying { RE::ObjectRefHandle h; double at = 0; };
    std::vector<Dying> g_dying;
    std::map<std::uint32_t, double> g_retired;   // id -> when its stand-in was retired (no instant respawn)
    OutfitState g_plOut;
    double g_lastMaint = 0;
    double g_lastPosSeen = -1, g_seekAt = -100;   // a jump in the playback time (scrubbing) is a "seek": the crowd is re-synchronised
    std::vector<Crowd> g_crowd;
    std::vector<RE::ObjectRefHandle> g_hidden;   // the real actors hidden while their stand-in plays
    std::atomic<bool> g_useCrowd{ true }, g_dress{ true };
    std::atomic<int> g_crowdMax{ 0 };   // 0 = no limit
    bool g_playerDressed = false;
    void SetHidden(RE::TESObjectREFR* r, bool hide) {
        if (!r) return;
        if (auto* n3 = r->Get3D()) { if (hide) n3->GetFlags().set(RE::NiAVObject::Flag::kHidden); else n3->GetFlags().reset(RE::NiAVObject::Flag::kHidden); }
    }
    void UnhideReal() {
        for (auto& h : g_hidden) if (auto r = h.get()) SetHidden(r.get(), false);
        if (!g_hidden.empty()) Log(std::format("Real actors shown again: {}", g_hidden.size()));
        g_hidden.clear();
    }
    // Removing a copy that has only just been created crashed the game (its movement controller did not exist yet).
    // So: forget the handles now, wait until the copies are at least 4 s old with their 3D loaded, disable them, then mark them for delete 2 s later.
    void RegisterSpawn(RE::TESObjectREFR* r);
    void ClearRegistryIfIdle();
    int CleanupLeftovers(const char* why);
    int CleanupNpcCopies(const char* why, bool wide);
    struct PropRun { RE::ObjectRefHandle h; std::vector<RE::BSFixedString> keys; double born = 0; };
    std::map<std::uint32_t, PropRun> g_propRun;   // game thread only
    std::set<std::uint32_t> g_propBad;
    void RemoveStandIn() {
        std::vector<RE::ObjectRefHandle> hs;
        if (g_standIn.get()) hs.push_back(g_standIn);
        g_standIn.reset();
        if (g_lightRef.get()) hs.push_back(g_lightRef);
        g_lightRef.reset();
        for (auto& c : g_crowd) if (c.h.get()) hs.push_back(c.h);
        g_crowd.clear();
        for (auto& kv : g_propRun) if (kv.second.h.get()) hs.push_back(kv.second.h);
        g_propRun.clear(); g_propBad.clear();
        for (auto& d : g_dying) if (d.h.get()) hs.push_back(d.h);
        g_dying.clear(); g_retired.clear();
        UnhideReal();
        if (hs.empty()) return;
        const double born = g_spawnAt.load();
        g_standBusy = true;
        std::thread([hs, born] {
            while (NowSec() - born < 4.0) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            for (int i = 0; i < 40; i++) {
                if (OnGame([hs] { for (auto& h : hs) { auto r = h.get(); if (!r) continue; auto a = r->As<RE::Actor>(); if (a && !a->Is3DLoaded()) return false; } return true; })) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
            OnGame([hs] { for (auto& h : hs) if (auto r = h.get()) r->Disable(); return true; });
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            OnGame([hs] { for (auto& h : hs) if (auto r = h.get()) r->SetDelete(true); Log(std::format("Stand-ins removed: {}", hs.size())); ClearRegistryIfIdle(); return true; });
            g_standBusy = false;
        }).detach();
    }
    void SpawnPlayerClone() {    // game thread
        if (!g_useStandIn.load()) return;
        { std::lock_guard<std::mutex> lk(g_mx); if (g_track.empty()) { Log("No player track in this recording: no stand-in"); return; } }
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        auto base = pc->GetActorBase(); if (!base) return;
        auto ref = pc->PlaceObjectAtMe(base, false);
        if (!ref) { Log("Stand-in: the game would not create the copy"); return; }
        RegisterSpawn(ref.get());
        g_standIn = ref->GetHandle(); g_spawnAt = NowSec();
        if (auto a = ref->As<RE::Actor>()) a->EnableAI(false);   // stops it walking off or reacting; it is not hidden
        g_boneKeys.clear(); g_boneLogged = false; g_plOut = OutfitState{};
        { std::lock_guard<std::mutex> lk(g_mx); for (auto& nm : g_trackBones) g_boneKeys.emplace_back(nm.c_str()); }
        Log("Stand-in spawned");
    }
    void SpawnCrowd(bool initial);
    void SpawnStandIn() {    // game thread: Trixy's copy plus the other recorded actors
        RemoveStandIn();
        SpawnPlayerClone();
        SpawnCrowd(true);
        g_lastMaint = NowSec();
        g_spawnAt = NowSec();
    }
    // The caller holds g_mx.
    bool SampleKeys(const std::vector<ActKey>& tr, double sec, float v[7], std::vector<std::array<float, 8>>& bones) {
        if (tr.empty() || g_cam.empty()) return false;
        const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
        auto it = std::upper_bound(tr.begin(), tr.end(), t, [](std::int64_t x, const ActKey& k) { return x < k.t; });
        const std::size_t ia = it == tr.begin() ? 0 : (std::size_t)(it - tr.begin()) - 1;
        const ActKey& a = tr[ia];
        if (it != tr.end() && it != tr.begin() && it->t - a.t <= 1500 && it->t > a.t) {
            const ActKey& b = *it; const float u = float(t - a.t) / float(b.t - a.t);
            for (int i = 0; i < 3; i++) v[i] = a.v[i] + (b.v[i] - a.v[i]) * u;
            v[3] = a.v[3]; v[4] = a.v[4]; v[6] = a.v[6];
            float d = b.v[5] - a.v[5];
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            v[5] = a.v[5] + d * u;
        } else for (int i = 0; i < 7; i++) v[i] = a.v[i];
        bones.clear();
        std::size_t pj = (std::size_t)-1, nj = (std::size_t)-1;
        for (std::size_t j = ia + 1, n = 0; j > 0 && n < 30; --j, ++n) if (tr[j - 1].hasB) { pj = j - 1; break; }
        if (pj == (std::size_t)-1) return true;
        bones = tr[pj].b;
        for (std::size_t j = pj + 1; j < tr.size() && j < pj + 30; ++j) if (tr[j].hasB) { nj = j; break; }
        if (nj != (std::size_t)-1) {
            const ActKey& A = tr[pj]; const ActKey& B = tr[nj];
            if (B.t - A.t <= 1500 && B.t > A.t && t >= A.t && A.b.size() == B.b.size()) {
                const float u = std::min(1.f, float(t - A.t) / float(B.t - A.t));
                for (std::size_t i = 0; i < bones.size(); i++) {
                    auto& o = bones[i]; const auto& a = A.b[i]; const auto& b = B.b[i];
                    const float dot = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
                    const float sg = dot < 0 ? -1.f : 1.f;
                    float q[4]; float len = 0;
                    for (int k = 0; k < 4; k++) { q[k] = a[k] + (sg * b[k] - a[k]) * u; len += q[k] * q[k]; }
                    len = std::sqrt(len); if (len < 1e-6f) len = 1.f;
                    for (int k = 0; k < 4; k++) o[k] = q[k] / len;
                    for (int k = 4; k < 8; k++) o[k] = a[k] + (b[k] - a[k]) * u;
                }
            }
        }
        return true;
    }
    bool SampleTrack(double sec, float v[7], std::vector<std::array<float, 8>>& bones) {
        std::lock_guard<std::mutex> lk(g_mx);
        return SampleKeys(g_track, sec, v, bones);
    }
    // Face and lips: the recorded expression / modifier / phoneme / custom values, written onto the copy's face data.
    // The caller holds g_mx.
    bool SampleFace(const std::vector<ActKey>& tr, double sec, std::vector<float> out[4]) {
        if (tr.empty() || g_cam.empty()) return false;
        const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
        auto it = std::upper_bound(tr.begin(), tr.end(), t, [](std::int64_t x, const ActKey& k) { return x < k.t; });
        std::size_t ia = it == tr.begin() ? 0 : (std::size_t)(it - tr.begin()) - 1;
        std::size_t pj = (std::size_t)-1, nj = (std::size_t)-1;
        for (std::size_t j = ia + 1, n = 0; j > 0 && n < 40; --j, ++n) if (tr[j - 1].hasF) { pj = j - 1; break; }
        if (pj == (std::size_t)-1) return false;
        if (t - tr[pj].t > 1500) return false;
        for (std::size_t j = pj + 1; j < tr.size() && j < pj + 40; ++j) if (tr[j].hasF) { nj = j; break; }
        for (int g = 0; g < 4; g++) out[g] = tr[pj].f[g];
        if (nj != (std::size_t)-1 && tr[nj].t > tr[pj].t && tr[nj].t - tr[pj].t <= 1500 && t >= tr[pj].t) {
            const float u = std::min(1.f, float(t - tr[pj].t) / float(tr[nj].t - tr[pj].t));
            for (int g = 0; g < 4; g++) if (tr[nj].f[g].size() == out[g].size()) for (std::size_t i = 0; i < out[g].size(); i++) out[g][i] += (tr[nj].f[g][i] - out[g][i]) * u;
        }
        return true;
    }
    std::atomic<bool> g_playFace{ true }, g_faceG[4] = { true, true, true, true };
    std::map<std::uint32_t, std::array<double, 4>> g_faceSum;
    int g_faceLog = 0;
    void ApplyFace(RE::Actor* a, const std::vector<float> f[4]) {   // game thread
        if (!g_playFace.load()) return;
        auto* fg = a->GetFaceGenAnimationData(); if (!fg) return;
        RE::BSFaceGenKeyframeMultiple* kf[4] = { &fg->expressionKeyFrame, &fg->modifierKeyFrame, &fg->phenomeKeyFrame, &fg->customKeyFrame };
        int wrote = 0;
        auto& last = g_faceSum[a->GetFormID()];
        for (int g = 0; g < 4; g++) {   // did the engine change what we wrote last frame?
            if (!kf[g]->values || last[g] == 0.0) continue;
            double now = 0; for (std::uint32_t i = 0; i < kf[g]->count && i < 64; i++) now += kf[g]->values[i];
            if (std::fabs(now - last[g]) > 0.05 && g_faceLog < 12) { g_faceLog++; Log(std::format("Face: the game changed group {} of {:X} after we wrote it (sum {:.2f} -> {:.2f})", g, a->GetFormID(), last[g], now)); }
        }
        for (int g = 0; g < 4; g++) {
            last[g] = 0.0;
            if (!g_faceG[g].load() || f[g].empty() || !kf[g]->values) continue;
            const std::size_t n = std::min<std::size_t>(kf[g]->count, f[g].size());
            for (std::size_t i = 0; i < n; i++) kf[g]->values[i] = f[g][i];
            wrote += (int)n;
            double sm = 0; for (std::uint32_t i = 0; i < kf[g]->count && i < 64; i++) sm += kf[g]->values[i]; last[g] = sm == 0.0 ? 1e-9 : sm;
        }
        fg->exprOverride = true;
        if (g_faceLog < 6) { g_faceLog++; Log(std::format("Face: wrote {} values (e{} m{} p{} c{} recorded; copy has e{} m{} p{} c{})", wrote, f[0].size(), f[1].size(), f[2].size(), f[3].size(), kf[0]->count, kf[1]->count, kf[2]->count, kf[3]->count)); }
    }
    std::atomic<double> g_lastSec{ 0 };
    std::atomic<float> g_zOffPl{ 0.f }, g_zOffOth{ 0.f };   // height correction for the copies (heels / scene height), in game units
    // Automatic corrections per stand-in (key 0 = your character): x, y, z in game units, added to the recorded position.
    std::map<std::uint32_t, std::array<float, 3>> g_adj;   // game thread only
    std::atomic<bool> g_contactOn{ true }, g_canalOn{ true };
    std::atomic<float> g_canalMax{ 0.f };   // 0: the canal measurement is only logged. Moving partners made things worse in 0.29.0 (SexLab already placed them)
    inline std::array<float, 3> AdjOf(std::uint32_t id) { auto it = g_adj.find(id); return it == g_adj.end() ? std::array<float, 3>{ 0, 0, 0 } : it->second; }
    // Size: SexLab resizes actors so the animation fits; the recording has each actor's scale per sample. The copy's 3D root is scaled to match.
    std::map<std::uint32_t, float> g_scale0;   // the root scale each copy had before we touched it (game thread only)
    int g_scaleLog = 0;
    void ApplyScale(RE::Actor* a, std::uint32_t id, float recorded) {
        if (recorded < 0.2f || recorded > 5.f) return;
        auto* root = a->Get3D(); if (!root) return;
        const float own = a->GetScale(); if (own < 0.05f) return;
        auto it = g_scale0.find(id);
        if (it == g_scale0.end()) it = g_scale0.emplace(id, root->local.scale).first;
        const float target = std::clamp(it->second * (recorded / own), 0.3f, 3.f);
        if (std::fabs(root->local.scale - target) > 0.0005f) {
            root->local.scale = target;
            if (g_scaleLog < 40) { g_scaleLog++; Log(std::format("Scale: at {:.1f}s actor {:X} recorded {:.3f}, own {:.3f}, root scale {:.3f} -> {:.3f}", g_lastSec.load(), id, recorded, own, it->second, target)); }
        }
    }
    void ApplyOutfit(RE::Actor* a, double sec, std::uint32_t id, OutfitState& st);
    void ApplyAtt(RE::Actor* a, double sec, std::uint32_t id);
    void UpdateStandIn(double sec) {   // game thread, inside Tick
        auto ref = g_standIn.get(); if (!ref) return;
        auto a = ref->As<RE::Actor>(); if (!a || !a->Is3DLoaded()) return;
        float v[7]; std::vector<std::array<float, 8>> bones; g_lastSec = sec;
        if (!SampleTrack(sec, v, bones)) return;
        { const auto ad = AdjOf(0); a->SetPosition(RE::NiPoint3{ v[0] + ad[0], v[1] + ad[1], v[2] + g_zOffPl.load() + ad[2] }, true); }
        a->SetRotationZ(v[5]);
        ApplyScale(a, 0, v[6]);
        { std::vector<float> fc[4]; bool okf; { std::lock_guard<std::mutex> lk(g_mx); okf = SampleFace(g_track, sec, fc); } if (okf) ApplyFace(a, fc); }
        if (g_dress.load() && NowSec() - g_spawnAt.load() > 1.5) { ApplyOutfit(a, sec, 0, g_plOut); ApplyAtt(a, sec, 0); }
        if (g_poseBones.load() && !bones.empty()) {
            if (auto* root = a->Get3D()) {
                std::size_t found = 0;
                const std::size_t n = std::min(bones.size(), g_boneKeys.size());
                for (std::size_t i = 0; i < n; i++) {
                    if (auto* nd = root->GetObjectByName(g_boneKeys[i])) {
                        const auto& b = bones[i];
                        ApplyBoneT(nd, g_boneKeys[i], b);
                        found++;
                    }
                }
                RE::NiUpdateData ud{}; root->Update(ud);
                if (!g_boneLogged) { g_boneLogged = true; Log(std::format("Stand-in bones: {} of {} found on the copy", found, n)); }
            }
        }
    }

    void StandInDiag() {   // every 3 s while playing: is the copy there, loaded, visible, where?
        std::string o;
        if (auto r = g_standIn.get()) {
            auto* a = r->As<RE::Actor>(); auto* n3 = a ? a->Get3D() : nullptr;
            { float dv[7]; std::vector<std::array<float, 8>> db; if (SampleTrack(g_lastSec.load(), dv, db)) o += std::format("recordedZ {:.1f} offset {:.1f}; ", dv[2], g_zOffPl.load()); }
            o += std::format("clone: 3D={} hiddenFlag={} disabled={} pos {:.0f},{:.0f},{:.0f}", n3 != nullptr, n3 && n3->GetFlags().all(RE::NiAVObject::Flag::kHidden), r->IsDisabled(), r->GetPositionX(), r->GetPositionY(), r->GetPositionZ());
        } else o += "clone: none";
        int loaded = 0, hid = 0;
        for (auto& c : g_crowd) if (auto r = c.h.get()) if (auto* n3 = r->Get3D()) { loaded++; if (n3->GetFlags().all(RE::NiAVObject::Flag::kHidden)) hid++; }
        o += std::format("; crowd {} (3D loaded {}, hiddenFlag {})", g_crowd.size(), loaded, hid);
        if (auto pc = RE::PlayerCharacter::GetSingleton()) { auto* n3 = pc->Get3D(); o += std::format("; player 3D={} hiddenFlag={} pos {:.0f},{:.0f},{:.0f}", n3 != nullptr, n3 && n3->GetFlags().all(RE::NiAVObject::Flag::kHidden), pc->GetPositionX(), pc->GetPositionY(), pc->GetPositionZ()); }
        Log("Diag: " + o);
    }

    RE::TESForm* FormFromQ(const std::string& q) {
        const auto bar = q.find('|'); if (bar == std::string::npos || bar == 0) return nullptr;
        const auto local = (RE::FormID)std::strtoul(q.c_str() + bar + 1, nullptr, 16);
        auto dh = RE::TESDataHandler::GetSingleton(); if (!dh) return nullptr;
        return dh->LookupForm(local, std::string_view(q.data(), bar));
    }
    // Follows the recorded gear over time: dresses on the first call, then undresses or changes clothes whenever the recording says so
    // (a SexLab scene taking the shoes off, a corpse being looted).
    // Attached parts (ovipositors, tentacles, tails, worn meshes): show, hide and scale the same named nodes as in the recording (Recorder build 36+).
    std::set<std::uint32_t> g_attLogged; int g_attLogN = 0;
    void ApplyAtt(RE::Actor* a, double sec, std::uint32_t id) {
        if (!a) return;
        auto* root = a->Get3D(); if (!root) return;
        std::vector<std::string> att;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_cam.empty()) return;
            const ActorInfo* ai = nullptr;
            if (id == 0) { for (auto& kv : g_actors) if (kv.second.pc) { ai = &kv.second; break; } }
            else if (auto it = g_actors.find(id); it != g_actors.end()) ai = &it->second;
            if (!ai || ai->looks.empty()) return;
            const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
            int best = 0;
            for (int i = 0; i < (int)ai->looks.size(); i++) if (ai->looks[i].t <= t) best = i;
            att = ai->looks[best].att;
        }
        if (att.empty()) return;
        int found = 0, missing = 0; std::string miss;
        for (auto& e : att) {
            const auto p1 = e.rfind('|'); if (p1 == std::string::npos || p1 == 0) continue;
            const auto p0 = e.rfind('|', p1 - 1); if (p0 == std::string::npos) continue;
            const std::string nm = e.substr(0, p0);
            const int hid = std::atoi(e.c_str() + p0 + 1); const float sc = (float)std::atof(e.c_str() + p1 + 1);
            auto* nd = root->GetObjectByName(nm.c_str());
            if (!nd) { missing++; if (miss.size() < 300) { miss += nm; miss += "; "; } continue; }
            found++;
            if (hid) nd->GetFlags().set(RE::NiAVObject::Flag::kHidden); else nd->GetFlags().reset(RE::NiAVObject::Flag::kHidden);
            if (sc > 0.0001f && sc < 20.f) nd->local.scale = sc;
        }
        if (g_attLogN < 24 && g_attLogged.insert(id).second) { g_attLogN++; Log(std::format("Attach: actor {:X}: {} recorded part(s), {} found on the stand-in, {} missing{}{}", id, (int)att.size(), found, missing, missing ? ": " : "", miss)); }
    }
    void ApplyOutfit(RE::Actor* a, double sec, std::uint32_t id, OutfitState& st) {
        auto em = RE::ActorEquipManager::GetSingleton(); if (!em || !a) return;
        std::vector<std::string> worn; int idx = 0;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_cam.empty()) return;
            const ActorInfo* ai = nullptr;
            if (id == 0) { for (auto& kv : g_actors) if (kv.second.pc) { ai = &kv.second; break; } }
            else if (auto it = g_actors.find(id); it != g_actors.end()) ai = &it->second;
            if (!ai) return;
            if (ai->looks.empty()) worn = ai->worn;
            else {
                const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
                int best = 0;
                for (int i = 0; i < (int)ai->looks.size(); i++) if (ai->looks[i].t <= t) best = i;
                idx = best; worn = ai->looks[best].worn;
            }
        }
        if (idx == st.idx) return;
        int ch = 0;
        if (st.idx == -2) {   // first time: take off whatever the copy was given by the game
            auto inv = a->GetInventory([](RE::TESBoundObject& o) { return o.IsArmor(); });
            for (auto& kv : inv) {
                if (!kv.first || !kv.second.second || !kv.second.second->IsWorn()) continue;
                em->UnequipObject(a, kv.first, nullptr, 1, nullptr, false, true, false, true); ch++;
            }
        }
        std::set<std::string> now(worn.begin(), worn.end());
        for (auto& q : st.eq) if (!now.count(q)) {
            auto* f = FormFromQ(q); auto* bo = f ? f->As<RE::TESBoundObject>() : nullptr;
            if (bo) { em->UnequipObject(a, bo, nullptr, 1, nullptr, false, true, false, true); ch++; }
        }
        for (int pass = 0; pass < 2; pass++)   // footwear last: the heel fix only works when the shoes are equipped after everything else
        for (auto& q : now) if (!st.eq.count(q)) {
            auto* f = FormFromQ(q); auto* bo = f ? f->As<RE::TESBoundObject>() : nullptr;
            if (!bo) continue;
            auto* ar = bo->As<RE::TESObjectARMO>();
            const bool shoe = ar && ar->HasPartOf(RE::BGSBipedObjectForm::BipedObjectSlot::kFeet);
            if ((pass == 1) != shoe) continue;
            if (!st.added.count(q)) { a->AddObjectToContainer(bo, nullptr, 1, nullptr); st.added.insert(q); }
            em->EquipObject(a, bo, nullptr, 1, nullptr, false, true, false, true); ch++;
        }
        st.eq = std::move(now); st.idx = idx;
        Log(std::format("Outfit: actor {:X} now wears {} recorded items (look #{}, {} changes)", id ? id : a->GetFormID(), st.eq.size(), idx, ch));
    }
    // ---- stand-in registry: every copy we create is written to standins.txt so that a crash, a quit or a save loaded mid-playback cannot leave copies behind
    fs::path StandFile() { return EdDir() / "standins.txt"; }
    std::mutex g_regMx;
    void RegisterSpawn(RE::TESObjectREFR* r) {
        if (!r) return;
        auto a = r->As<RE::Actor>(); auto* b = a ? a->GetActorBase() : nullptr;
        std::lock_guard<std::mutex> lk(g_regMx);
        std::ofstream f(StandFile(), std::ios::app);
        f << std::hex << r->GetFormID() << " " << (b ? b->GetFormID() : 0u) << "\n";
    }
    void ClearRegistryIfIdle() {   // game thread
        if (g_standIn.get() || !g_crowd.empty()) return;
        std::lock_guard<std::mutex> lk(g_regMx);
        std::error_code ec; fs::remove(StandFile(), ec);
    }
    // Delete copies that an earlier run left behind (game thread). Only touches actors whose id, base and "AI off" state all match.
    int CleanupLeftovers(const char* why) {
        int n = 0; auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return 0;
        std::vector<std::pair<RE::FormID, RE::FormID>> ids;
        {
            std::lock_guard<std::mutex> lk(g_regMx);
            std::ifstream f(StandFile());
            std::string ln;
            while (std::getline(f, ln)) {
                char* e = nullptr; const auto id = (RE::FormID)std::strtoul(ln.c_str(), &e, 16);
                const auto base = (RE::FormID)std::strtoul(e ? e : "", nullptr, 16);
                if (id) ids.emplace_back(id, base);
            }
        }
        for (auto& pr : ids) {
            if ((pr.first >> 24) != 0xFF) continue;
            if (pr.second == 0) { if (auto* pr3 = RE::TESForm::LookupByID<RE::TESObjectREFR>(pr.first)) if (!pr3->As<RE::Actor>() && pr3 != pc) { pr3->Disable(); pr3->SetDelete(true); n++; } continue; }   // a leftover prop
            auto* a = RE::TESForm::LookupByID<RE::Actor>(pr.first);
            if (!a || a == pc || a->IsPlayerRef()) continue;
            auto* b = a->GetActorBase(); if (!b || b->GetFormID() != pr.second) continue;
            if (a->IsAIEnabled()) continue;
            a->Disable(); a->SetDelete(true); n++;
        }
        // Trixy's own copies: any other actor that uses the player's base form (found through every actor list)
        if (auto pl = RE::ProcessLists::GetSingleton()) {
            auto* pb = pc->GetActorBase();
            std::vector<RE::ActorHandle> hs;
            for (auto* arr : { &pl->highActorHandles, &pl->middleHighActorHandles, &pl->middleLowActorHandles, &pl->lowActorHandles })
                hs.insert(hs.end(), arr->begin(), arr->end());
            for (auto& h : hs) {
                auto a = h.get(); if (!a || a.get() == pc || !pb) continue;
                if (g_standIn.get().get() == a.get()) continue;
                if (a->GetActorBase() == pb) { a->Disable(); a->SetDelete(true); n++; }
            }
        }
        n += CleanupNpcCopies(why, false);
        if (!ids.empty() || n) Log(std::format("Cleanup ({}): {} leftover stand-ins removed", why, n));
        std::lock_guard<std::mutex> lk(g_regMx);
        std::error_code ec; if (!g_standIn.get() && g_crowd.empty()) fs::remove(StandFile(), ec);
        return n;
    }
    // A recorded actor whose own base form does not exist in this save (temporary "FF" forms): borrow a plain NPC of the same race and sex.
    RE::TESNPC* FallbackNpc(const std::string& raceName, int sex) {
        static std::map<std::string, RE::TESNPC*> cache;
        const std::string key = raceName + "/" + std::to_string(sex);
        if (auto it = cache.find(key); it != cache.end()) return it->second;
        RE::TESNPC* best = nullptr; int bestScore = -1;
        auto dh = RE::TESDataHandler::GetSingleton();
        if (dh && !raceName.empty()) {
            for (auto* n : dh->GetFormArray<RE::TESNPC>()) {
                if (!n || n->IsPlayerRef()) continue;
                auto* r = n->GetRace(); if (!r || !r->GetName() || raceName != r->GetName()) continue;
                int sc = 1;
                if (sex >= 0 && (n->GetSex() == RE::SEX::kFemale ? 1 : 0) == sex) sc += 4;
                if (!n->IsUnique()) sc += 2;
                if (!n->IsEssential()) sc += 1;
                if (sc > bestScore) { bestScore = sc; best = n; }
            }
        }
        cache[key] = best;
        return best;
    }
    bool g_crowdFirst = true;
    // Spawns stand-ins for recorded actors near the camera that do not have one yet. initial = first call of a zone: no limit per call.
    void SpawnCrowd(bool initial = true) {   // game thread
        if (initial) g_crowd.clear();
        if (!g_useCrowd.load()) return;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        const double sec = g_pos.load();
        float cc[7]; if (!Sample(sec, cc)) return;
        struct Cand { std::uint32_t id; double d; };
        std::vector<Cand> cands;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_cam.empty()) return;
            const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
            for (auto& kv : g_actors) {
                const ActorInfo& ai = kv.second;
                if (ai.pc || ai.dead || ai.bq.size() < 3 || ai.keys.size() < 2) continue;
                bool have = false; for (auto& c : g_crowd) if (c.id == kv.first) { have = true; break; }
                if (have) continue;
                if (auto rt = g_retired.find(kv.first); rt != g_retired.end() && NowSec() - rt->second < 8.0) continue;
                auto it = std::lower_bound(ai.keys.begin(), ai.keys.end(), t, [](const ActKey& k, std::int64_t x) { return k.t < x; });
                const bool nearT = (it != ai.keys.end() && it->t - t < 3000) || (it != ai.keys.begin() && t - (it - 1)->t < 3000);
                if (!nearT) continue;
                const ActKey& k = (it == ai.keys.end()) ? ai.keys.back() : *it;
                const double dx = k.v[0] - cc[0], dy = k.v[1] - cc[1], dz = k.v[2] - cc[2];
                const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d < 3500.0) cands.push_back({ kv.first, d });
            }
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d < b.d; });
        int room = g_crowdMax.load() > 0 ? g_crowdMax.load() - (int)g_crowd.size() : 100000;
        if (!initial && room > 3 && NowSec() - g_seekAt > 4.0) room = 3;   // arrivals trickle in, a few per second
        if ((int)cands.size() > room) cands.resize(room > 0 ? room : 0);
        int made = 0, hid = 0;
        for (auto& c : cands) {
            std::string bq, race; int sex = -1; std::vector<std::string> bones;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                auto& ai = g_actors[c.id]; bq = ai.bq; race = ai.race; sex = ai.sex;
                if (auto it = g_actorBones.find(c.id); it != g_actorBones.end()) bones = it->second;
            }
            auto* f = FormFromQ(bq); auto* npc = f ? f->As<RE::TESNPC>() : nullptr;
            if (!npc) {
                npc = FallbackNpc(race, sex);
                if (!npc) { Log("Crowd: base form not found for " + bq + " and no " + race + " NPC to borrow"); g_retired[c.id] = NowSec() + 1e6; continue; }
                Log(std::format("Crowd: {} is not in this save, using a stand-in {} ({:X})", bq, race, npc->GetFormID()));
            }
            auto ref = pc->PlaceObjectAtMe(npc, false);
            if (!ref) continue;
            RegisterSpawn(ref.get());
            if (auto a = ref->As<RE::Actor>()) a->EnableAI(false);
            Crowd cr; cr.h = ref->GetHandle(); cr.id = c.id; cr.born = NowSec();
            for (auto& nm : bones) cr.keys.emplace_back(nm.c_str());
            if (auto* real = RE::TESForm::LookupByID<RE::Actor>(c.id)) if (real != pc) { SetHidden(real, true); cr.real = real->GetHandle(); g_hidden.push_back(real->GetHandle()); hid++; }
            g_crowd.push_back(std::move(cr)); made++;
        }
        if (initial || made) Log(std::format("Crowd: {} new stand-ins ({} now), {} real actors hidden, {} candidates in range", made, g_crowd.size(), hid, cands.size()));
    }
    // Once a second while playing: bring in actors that have arrived, send away stand-ins whose actor is gone.
    void MaintainCrowd(double sec) {   // game thread
        const double now = NowSec();
        for (std::size_t i = 0; i < g_dying.size();) {   // second step of a retirement: delete
            if (now >= g_dying[i].at) { if (auto r = g_dying[i].h.get()) r->SetDelete(true); g_dying.erase(g_dying.begin() + i); }
            else i++;
        }
        if (now - g_lastMaint < 1.0) return;
        g_lastMaint = now;
        float cc[7]; if (!Sample(sec, cc)) return;
        {   // retire
            std::vector<std::size_t> gone;
            std::lock_guard<std::mutex> lk(g_mx);
            if (!g_cam.empty() && now - g_seekAt > 1.5) {
                const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
                for (std::size_t i = 0; i < g_crowd.size(); i++) {
                    auto& c = g_crowd[i]; if (now - c.born < 6.0) continue;
                    auto it = g_actors.find(c.id); bool gone1 = true;
                    if (it != g_actors.end() && !it->second.keys.empty()) {
                        const auto& ks = it->second.keys;
                        auto kt = std::lower_bound(ks.begin(), ks.end(), t, [](const ActKey& k, std::int64_t x) { return k.t < x; });
                        const bool nearT = (kt != ks.end() && kt->t - t < 6000) || (kt != ks.begin() && t - (kt - 1)->t < 6000);
                        if (nearT) {
                            const ActKey& k = (kt == ks.end()) ? ks.back() : *kt;
                            const double dx = k.v[0] - cc[0], dy = k.v[1] - cc[1], dz = k.v[2] - cc[2];
                            gone1 = std::sqrt(dx * dx + dy * dy + dz * dz) > 6500.0;
                        }
                    }
                    if (gone1) gone.push_back(i);
                }
            }
            for (auto i = gone.rbegin(); i != gone.rend(); ++i) {
                Crowd c = std::move(g_crowd[*i]); g_crowd.erase(g_crowd.begin() + *i);
                if (auto r = c.h.get()) { r->Disable(); g_dying.push_back({ c.h, now + 2.0 }); }
                if (auto rr = c.real.get()) SetHidden(rr.get(), false);
                g_hidden.erase(std::remove_if(g_hidden.begin(), g_hidden.end(), [&](const RE::ObjectRefHandle& h) { return h == c.real; }), g_hidden.end());
                g_retired[c.id] = now;
            }
            if (!gone.empty()) Log(std::format("Crowd: {} stand-ins retired, {} left", gone.size(), g_crowd.size()));
        }
        SpawnCrowd(false);
    }
    void PoseBones(RE::Actor* a, const std::vector<RE::BSFixedString>& keys, const std::vector<std::array<float, 8>>& bones) {
        auto* root = a->Get3D(); if (!root || bones.empty()) return;
        const std::size_t n = std::min(bones.size(), keys.size());
        for (std::size_t i = 0; i < n; i++) {
            if (auto* nd = root->GetObjectByName(keys[i])) {
                const auto& b = bones[i];
                ApplyBoneT(nd, keys[i], b);
            }
        }
        RE::NiUpdateData ud{}; root->Update(ud);
    }
    long g_crowdTick = 0;
    void UpdateCrowd(double sec) {   // game thread, inside Tick
        if (!g_useCrowd.load()) return;
        MaintainCrowd(sec);
        if (g_crowd.empty()) return;
        ++g_crowdTick;
        if (g_crowdTick % 90 == 0) for (auto& h : g_hidden) if (auto r = h.get()) SetHidden(r.get(), true);
        for (auto& c : g_crowd) {
            auto ref = c.h.get(); if (!ref) continue;
            auto a = ref->As<RE::Actor>(); if (!a || !a->Is3DLoaded()) continue;
            if (g_dress.load() && NowSec() - c.born > 1.5) { ApplyOutfit(a, sec, c.id, c.out); ApplyAtt(a, sec, c.id); }
            float v[7]; std::vector<std::array<float, 8>> bones; bool ok;
            { std::lock_guard<std::mutex> lk(g_mx); auto it = g_actors.find(c.id); ok = it != g_actors.end() && SampleKeys(it->second.keys, sec, v, bones); }
            if (!ok) continue;
            { const auto ad = AdjOf(c.id); a->SetPosition(RE::NiPoint3{ v[0] + ad[0], v[1] + ad[1], v[2] + g_zOffOth.load() + ad[2] }, true); }
            a->SetRotationZ(v[5]);
            ApplyScale(a, c.id, v[6]);
            { std::vector<float> fc[4]; bool okf; { std::lock_guard<std::mutex> lk(g_mx); auto it = g_actors.find(c.id); okf = it != g_actors.end() && SampleFace(it->second.keys, sec, fc); } if (okf) ApplyFace(a, fc); }
            if (g_poseBones.load()) PoseBones(a, c.keys, bones);
        }
    }

    // ================= Scene solver: stay on the surface, and line the canals up =================
    // 1) Contact: every stand-in is nudged (up or down, gently) until its lowest body part rests on the surface under it (floor, bed, cliff).
    //    Nothing pokes through, nothing floats, whatever SexLab or the heel fix did to the height.
    // 2) Canals: the orifice paths from the PPA override configs (mouth, vagina, anus) are rebuilt on the live skeleton; the partner is nudged so that
    //    the tip of his penis lies on the path (sideways; height comes from the contact step; depth along the path is left to the recorded thrusting).
    // The first surface below `from` that is not an actor (character capsules would count as floor otherwise). A ray that starts inside something is ignored.
    bool DownRay(RE::TESObjectCELL* cell, const RE::NiPoint3& from, float down, float& hitZ) {
        auto* w = cell ? cell->GetbhkWorld() : nullptr; if (!w) return false;
        auto* flt = RE::bhkCollisionFilter::GetSingleton(); if (!flt) return false;
        const float sc = RE::bhkWorld::GetWorldScale();
        RE::NiPoint3 start = from; float left = down;
        for (int it = 0; it < 5 && left > 1.f; it++) {
            RE::bhkPickData pd;
            pd.rayInput.from = RE::hkVector4(start * sc);
            pd.rayInput.to = RE::hkVector4((start + RE::NiPoint3{ 0.f, 0.f, -left }) * sc);
            pd.rayInput.filterInfo = (flt->GetNewSystemGroup() << 16) | static_cast<std::uint32_t>(RE::COL_LAYER::kLOS);
            if (!w->PickObject(pd) || !pd.rayOutput.HasHit()) return false;
            const float frac = pd.rayOutput.hitFraction;
            const float z = start.z - left * frac;
            RE::TESObjectREFR* ref = pd.rayOutput.rootCollidable ? RE::TESHavokUtilities::FindCollidableRef(*pd.rayOutput.rootCollidable) : nullptr;
            if (ref && ref->As<RE::Actor>()) { const float step = left * frac + 1.f; start.z -= step; left -= step; continue; }   // an actor: look below it
            if (frac < 0.02f && it == 0) return false;   // started inside geometry: not a surface we can trust
            hitZ = z; return true;
        }
        return false;
    }
    struct ContactNode { const char* name; float r; };
    const ContactNode kContact[] = {
        { "NPC L Foot [Lft ]", 6.f }, { "NPC R Foot [Rft ]", 6.f }, { "NPC L Toe0 [LToe]", 2.5f }, { "NPC R Toe0 [RToe]", 2.5f },
        { "NPC L Calf [LClf]", 7.f }, { "NPC R Calf [RClf]", 7.f }, { "NPC L Thigh [LThg]", 9.f }, { "NPC R Thigh [RThg]", 9.f },
        { "NPC Pelvis [Pelv]", 11.f }, { "NPC Spine [Spn0]", 10.f }, { "NPC Spine1 [Spn1]", 10.f }, { "NPC Spine2 [Spn2]", 10.f },
        { "NPC Head [Head]", 9.f }, { "NPC L Hand [LHnd]", 3.f }, { "NPC R Hand [RHnd]", 3.f },
        { "NPC L Forearm [LLar]", 4.f }, { "NPC R Forearm [RLar]", 4.f } };
    std::atomic<float> g_contactMargin{ 0.f };
    int g_solveLog = 0;
    // How far the actor is below (+) or above (-) the surface under its lowest body part. 999 = unknown.
    float MeasureContact(RE::Actor* a, RE::TESObjectCELL* cell) {
        auto* root = a->Get3D(); if (!root) return 999.f;
        float maxDepth = -999.f, minGap = 999.f; int used = 0;
        for (auto& cn : kContact) {
            auto* nd = root->GetObjectByName(cn.name); if (!nd) continue;
            const RE::NiPoint3 p = nd->world.translate;
            float hz;
            if (!DownRay(cell, RE::NiPoint3{ p.x, p.y, p.z + 30.f }, 30.f + 120.f, hz)) continue;
            const float bottom = p.z - cn.r - g_contactMargin.load();
            maxDepth = std::max(maxDepth, hz - bottom);
            minGap = std::min(minGap, bottom - hz);
            used++;
        }
        if (!used) return 999.f;
        if (maxDepth > 0.f) return maxDepth;   // poking through
        return -minGap;                        // floating by this much (negative)
    }
    struct CanalWp { float off[3] = {}; std::string anchor; };
    struct Canal { std::string name, anchor; float off[3] = {}; std::vector<CanalWp> wps; };
    struct CanalCfg { std::string key; std::vector<Canal> canals; };
    std::vector<CanalCfg> g_cfgs; bool g_cfgsLoaded = false;
    std::string NormBq(const std::string& q) {   // "Skyrim.esm|0x000007" or "Skyrim.esm|7" -> "skyrim.esm|7"
        const auto bar = q.find('|'); if (bar == std::string::npos) return {};
        std::string pl = q.substr(0, bar), id = q.substr(bar + 1);
        for (auto& c : pl) c = (char)std::tolower((unsigned char)c);
        if (id.size() > 2 && id[0] == '0' && (id[1] == 'x' || id[1] == 'X')) id = id.substr(2);
        while (id.size() > 1 && id[0] == '0') id.erase(0, 1);
        for (auto& c : id) c = (char)std::toupper((unsigned char)c);
        return pl + "|" + id;
    }
    bool ParseVec3(const std::string& v, float o[3]) {
        const auto a = v.find('['); const auto b = v.find(']'); if (a == std::string::npos || b == std::string::npos) return false;
        return std::sscanf(v.c_str() + a + 1, "%f , %f , %f", &o[0], &o[1], &o[2]) == 3;
    }
    std::string TomlStr(const std::string& v) { const auto a = v.find('"'); const auto b = v.rfind('"'); return (a == std::string::npos || b <= a) ? std::string() : v.substr(a + 1, b - a - 1); }
    void LoadCanalConfigs() {
        g_cfgsLoaded = true; g_cfgs.clear();
        std::error_code ec; fs::path dir = fs::path("Data") / "SKSE" / "Plugins" / "ppa-override-configs";
        if (!fs::exists(dir, ec)) { Log("Canals: no ppa-override-configs folder found (Data\\SKSE\\Plugins\\ppa-override-configs)"); return; }
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (e.path().extension() != ".toml") continue;
            std::ifstream f(e.path()); std::string ln; CanalCfg cfg; int curIdx = -1, wpIdx = -1; bool inPos = false;
            while (std::getline(f, ln)) {
                while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
                std::size_t i = 0; while (i < ln.size() && (ln[i] == ' ' || ln[i] == '\t')) i++; ln = ln.substr(i);
                if (ln.empty() || ln[0] == '#') continue;
                if (ln[0] == '[') {
                    const bool dbl = ln.size() > 1 && ln[1] == '[';
                    std::string h = ln.substr(dbl ? 2 : 1); h = h.substr(0, h.find(']'));
                    const auto dot = h.find('.'); const std::string head = h.substr(0, dot);
                    wpIdx = -1; inPos = false;
                    if (head == "Vagina" || head == "Mouth" || head == "Anus") {
                        if (dot == std::string::npos) { cfg.canals.push_back(Canal{}); curIdx = (int)cfg.canals.size() - 1; cfg.canals[curIdx].name = head; }
                        else if (curIdx >= 0) {
                            if (dbl && h.find("DepthWaypoints") != std::string::npos) { cfg.canals[curIdx].wps.push_back(CanalWp{}); wpIdx = (int)cfg.canals[curIdx].wps.size() - 1; }
                            else if (h.find("Position") != std::string::npos) inPos = true;
                        }
                    } else curIdx = -1;
                    continue;
                }
                const auto eq = ln.find('='); if (eq == std::string::npos) continue;
                std::string k = ln.substr(0, eq), v = ln.substr(eq + 1);
                while (!k.empty() && k.back() == ' ') k.pop_back();
                while (!v.empty() && v[0] == ' ') v.erase(0, 1);
                if (curIdx < 0 && k == "BaseID") { cfg.key = NormBq(TomlStr(v)); continue; }
                if (curIdx < 0) continue;
                Canal& cn = cfg.canals[curIdx];
                if (wpIdx >= 0) { CanalWp& w = cn.wps[wpIdx]; if (k == "Offset") ParseVec3(v, w.off); else if (k == "Anchor") w.anchor = TomlStr(v); }
                else if (inPos) { if (k == "Offset") ParseVec3(v, cn.off); else if (k == "Anchor") cn.anchor = TomlStr(v); }
            }
            for (auto& c : cfg.canals) if (c.anchor.empty()) c.anchor = c.name == "Mouth" ? "NPC Head [Head]" : "NPC Pelvis [Pelv]";
            if (!cfg.key.empty() && !cfg.canals.empty()) g_cfgs.push_back(std::move(cfg));
        }
        std::string o; for (auto& c : g_cfgs) { o += c.key + "("; for (auto& cn : c.canals) o += cn.name + ":" + std::to_string(cn.wps.size()) + " "; o += ") "; }
        Log(std::format("Canals: {} configs loaded: {}", g_cfgs.size(), o));
    }
    const CanalCfg* CfgFor(const std::string& bq) { const auto k = NormBq(bq); if (k.empty()) return nullptr; for (auto& c : g_cfgs) if (c.key == k) return &c; return nullptr; }
    bool BuildPath(RE::NiAVObject* root, const Canal& c, std::vector<RE::NiPoint3>& pts) {
        pts.clear();
        auto* an = root->GetObjectByName(c.anchor.c_str()); if (!an) return false;
        RE::NiPoint3 p = an->world * RE::NiPoint3{ c.off[0], c.off[1], c.off[2] };
        pts.push_back(p);
        RE::NiAVObject* frame = an;
        for (auto& w : c.wps) {
            const RE::NiPoint3 o{ w.off[0], w.off[1], w.off[2] };
            if (!w.anchor.empty()) {
                auto* nd = root->GetObjectByName(w.anchor.c_str()); if (!nd) continue;
                frame = nd; p = nd->world * o;
            } else {
                const RE::NiPoint3 d = frame->world.rotate * o;
                p = p + d * frame->world.scale;
            }
            pts.push_back(p);
        }
        return pts.size() >= 2;
    }
    void CollectGenital(RE::NiAVObject* n, std::vector<RE::NiAVObject*>& out, int depth = 0) {
        if (!n || depth > 40) return;
        const char* nm = n->name.c_str();
        if (nm && (std::strstr(nm, "Genital") || std::strstr(nm, "Penis") || std::strstr(nm, "Schlong") || std::strstr(nm, "SOS"))) out.push_back(n);
        if (auto* nn = n->AsNode()) for (auto& ch : nn->GetChildren()) if (ch) CollectGenital(ch.get(), out, depth + 1);
    }
    std::set<std::uint32_t> g_tipLogged;
    // The tip of the penis: of all genital-named nodes, the one farthest from the pelvis.
    RE::NiAVObject* TipNode(RE::NiAVObject* root, std::uint32_t id) {
        std::vector<RE::NiAVObject*> g; CollectGenital(root, g);
        if (g.empty()) { if (g_tipLogged.insert(id).second) Log(std::format("Canal: actor {:X} has no genital-named nodes", id)); return nullptr; }
        auto* pel = root->GetObjectByName("NPC Pelvis [Pelv]");
        RE::NiAVObject* best = g[0]; float bd = -1.f;
        for (auto* n : g) { const RE::NiPoint3 d = n->world.translate - (pel ? pel->world.translate : RE::NiPoint3{}); const float dd = d.x * d.x + d.y * d.y + d.z * d.z; if (dd > bd) { bd = dd; best = n; } }
        if (g_tipLogged.insert(id).second) { std::string o; for (auto* n : g) { o += n->name.c_str(); o += "; "; if (o.size() > 400) break; } Log(std::format("Canal: actor {:X} genital nodes ({}): {} -> tip {}", id, g.size(), o, best->name.c_str())); }
        return best;
    }
    bool ClosestOnPath(const std::vector<RE::NiPoint3>& pts, const RE::NiPoint3& t, RE::NiPoint3& out, float& dist) {
        bool found = false; dist = 1e9f;
        for (std::size_t i = 0; i + 1 < pts.size(); i++) {
            const RE::NiPoint3 a = pts[i], b = pts[i + 1], ab = b - a;
            const float len2 = ab.x * ab.x + ab.y * ab.y + ab.z * ab.z; if (len2 < 1e-6f) continue;
            const RE::NiPoint3 at = t - a;
            float u = (at.x * ab.x + at.y * ab.y + at.z * ab.z) / len2;
            if (u < 0.f && i > 0) u = 0.f;
            if (u > 1.f && i + 2 < pts.size()) u = 1.f;
            if (u < 0.f || u > 1.f) continue;
            const RE::NiPoint3 c = a + ab * u; const RE::NiPoint3 d = t - c;
            const float dd = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            if (dd < dist) { dist = dd; out = c; found = true; }
        }
        return found;
    }
    void SolveScene(double sec) {   // game thread, inside Tick, after the stand-ins were posed
        (void)sec;
        static long tick = 0; if (++tick % 3) return;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        auto* cell = pc->GetParentCell(); if (!cell) return;
        struct Ent { std::uint32_t id; RE::Actor* a; std::string bq; };
        std::vector<Ent> ents;
        if (auto r = g_standIn.get()) if (auto* a = r->As<RE::Actor>(); a && a->Is3DLoaded()) ents.push_back({ 0u, a, std::string("Skyrim.esm|7") });
        for (auto& c : g_crowd) if (auto r = c.h.get()) if (auto* a = r->As<RE::Actor>(); a && a->Is3DLoaded()) {
            std::string bq; { std::lock_guard<std::mutex> lk(g_mx); auto it = g_actors.find(c.id); if (it != g_actors.end()) bq = it->second.bq; }
            ents.push_back({ c.id, a, bq });
        }
        if (g_contactOn.load()) {
            // Everyone's height is compared with everyone else's. If all of them are off by about the same amount the measurement (not the actors) is wrong,
            // so that common amount is removed. Actors standing in a scene (another copy within 130 units) may be corrected a little, the others hardly at all.
            struct M { Ent* e; float m; bool scene; bool hum; };
            std::vector<M> ms;
            for (auto& e : ents) {
                const float m = MeasureContact(e.a, cell); if (m == 999.f) continue;
                bool scene = false;
                for (auto& o : ents) if (o.id != e.id) { const auto d = o.a->GetPosition() - e.a->GetPosition(); if (d.x * d.x + d.y * d.y < 130.f * 130.f) { scene = true; break; } }
                auto* er = e.a->Get3D(); const bool hum = er && er->GetObjectByName("NPC Pelvis [Pelv]") != nullptr;   // creatures measure badly and are left out of the comparison
                ms.push_back({ &e, m, scene, hum });
            }
            std::vector<float> v; for (auto& x : ms) if (x.hum) v.push_back(x.m);
            float S = 0.f; bool ok = false;
            if (v.size() >= 3) { std::sort(v.begin(), v.end()); S = v[v.size() / 2]; ok = std::fabs(S) <= 6.f; }   // 3+ people agreeing on a small common offset: remove it
            for (auto& x : ms) {
                if (!x.hum) continue;
                const bool pl = x.e->id == 0;   // your character is always brought onto the surface under her, whatever the others say
                if (!ok && !pl) continue;
                auto& ad = g_adj[x.e->id];
                const float err = ok ? x.m - S : x.m;
                if (std::fabs(err) > 40.f) continue;
                if (x.scene || pl) { if (std::fabs(err) > 0.5f) ad[2] = std::clamp(ad[2] + err * 0.25f, pl ? -20.f : -12.f, pl ? 20.f : 12.f); }
                else if (std::fabs(x.m) < 6.f) { if (std::fabs(err) > 0.5f) ad[2] = std::clamp(ad[2] + err * 0.25f, -6.f, 6.f); }
                else ad[2] *= 0.9f;
                if (g_solveLog < 14 && std::fabs(err) > 0.5f) { g_solveLog++; Log(std::format("Contact: actor {:X} {} off by {:.1f} (common {:.1f}{}) -> correction {:.1f}", x.e->id, pl ? "player" : (x.scene ? "scene" : "other"), x.m, S, ok ? "" : ", not used", ad[2])); }
            }
        }
        if (g_canalOn.load()) {
            if (!g_cfgsLoaded) LoadCanalConfigs();
            if (g_cfgs.empty()) return;
            const float mx = g_canalMax.load();
            for (auto& ins : ents) {
                auto* iroot = ins.a->Get3D(); if (!iroot) continue;
                auto* tipNode = TipNode(iroot, ins.id); if (!tipNode) continue;
                const RE::NiPoint3 tip = tipNode->world.translate;
                RE::NiPoint3 best{}; float bestD = 1e9f; bool have = false;
                for (auto& rcv : ents) {
                    if (rcv.id == ins.id) continue;
                    const CanalCfg* cfg = CfgFor(rcv.bq); if (!cfg) continue;
                    auto* rroot = rcv.a->Get3D(); if (!rroot) continue;
                    for (auto& cn : cfg->canals) {
                        std::vector<RE::NiPoint3> pts; if (!BuildPath(rroot, cn, pts)) continue;
                        RE::NiPoint3 cp; float d;
                        if (ClosestOnPath(pts, tip, cp, d) && d < bestD) { bestD = d; best = cp; have = true; }
                    }
                }
                { static double lastD = 0; static int nD = 0; if (NowSec() - lastD > 3.0 && nD < 14 && have) { lastD = NowSec(); nD++; Log(std::format("Canal: inserter {:X} tip is {:.1f} units from the nearest canal path", ins.id, bestD)); } }
                auto& ad = g_adj[ins.id];
                if (have && bestD < 30.f) {
                    const RE::NiPoint3 r = best - tip;
                    ad[0] = std::clamp(ad[0] + r.x * 0.25f, -mx, mx);
                    ad[1] = std::clamp(ad[1] + r.y * 0.25f, -mx, mx);
                    if (!g_contactOn.load()) ad[2] = std::clamp(ad[2] + r.z * 0.25f, -mx, mx);
                    static int lg = 0; if (lg < 10 && bestD > 0.5f) { lg++; Log(std::format("Canal: inserter {:X} tip is {:.1f} from the path, correction now {:.1f},{:.1f},{:.1f}", ins.id, bestD, ad[0], ad[1], ad[2])); }
                } else { ad[0] *= 0.92f; ad[1] *= 0.92f; }
            }
        }
    }

    // Scene props: objects that were spawned (tentacles, toys...) come back as copies of the same base form, moved and posed like the recording.
    void UpdateProps(double sec) {   // game thread, inside Tick
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        struct Work { std::uint32_t id; std::string bq; bool dyn; std::vector<std::string> names; PropKey k; bool active = false; bool haveB = false; std::vector<std::array<float, 8>> b; };
        std::vector<Work> work;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_props.empty() || g_cam.empty()) return;
            const std::int64_t t = g_cam.front().t + (std::int64_t)(sec * 1000.0);
            for (auto& kv : g_props) {
                const PropInfo& pi = kv.second;
                auto it = std::lower_bound(pi.keys.begin(), pi.keys.end(), t, [](const PropKey& k, std::int64_t x) { return k.t < x; });
                Work w; w.id = kv.first; w.bq = pi.bq; w.dyn = pi.dyn;
                const bool hasPrev = it != pi.keys.begin(), hasNext = it != pi.keys.end();
                w.active = (hasNext && it->t - t < 1500) && (hasPrev || it->t - t < 1500);
                if (hasPrev && t - (it - 1)->t > 1500 && !(hasNext && it->t - t < 300)) w.active = false;
                if (!w.active && !g_propRun.count(kv.first)) continue;
                if (hasPrev && hasNext) {
                    const PropKey& a = *(it - 1); const PropKey& b = *it;
                    const float u = b.t > a.t ? std::clamp(float(t - a.t) / float(b.t - a.t), 0.f, 1.f) : 0.f;
                    w.k = a; for (int i = 0; i < 3; i++) w.k.p[i] = a.p[i] + (b.p[i] - a.p[i]) * u;
                    float dot = 0; for (int i = 0; i < 4; i++) dot += a.q[i] * b.q[i];
                    const float sg = dot < 0 ? -1.f : 1.f;
                    for (int i = 0; i < 4; i++) w.k.q[i] = a.q[i] + (b.q[i] * sg - a.q[i]) * u;
                } else w.k = hasPrev ? *(it - 1) : *it;
                // newest bone pose at or before now (bones are written less often than positions)
                for (auto r = it; r != pi.keys.begin() && (t - (r - 1)->t) < 1200; --r) if ((r - 1)->hasB) { w.haveB = true; w.b = (r - 1)->b; break; }
                w.names = pi.names;
                work.push_back(std::move(w));
            }
        }
        static double lastSpawn = 0;
        for (auto& w : work) {
            auto run = g_propRun.find(w.id);
            if (!w.active) {
                if (run != g_propRun.end()) { if (auto r = run->second.h.get()) { r->Disable(); r->SetDelete(true); } g_propRun.erase(run); Log(std::format("Prop {:X} removed", w.id)); }
                continue;
            }
            if (!w.dyn) continue;   // real objects of the world are already there
            if (run == g_propRun.end()) {
                if (g_propBad.count(w.id) || NowSec() - lastSpawn < 0.25) continue;
                lastSpawn = NowSec();
                auto* f = FormFromQ(w.bq); auto* bo = f ? f->As<RE::TESBoundObject>() : nullptr;
                if (!bo) { Log("Prop: base form not found: " + w.bq); g_propBad.insert(w.id); continue; }
                auto ref = pc->PlaceObjectAtMe(bo, false);
                if (!ref) { Log("Prop: the game would not create " + w.bq); g_propBad.insert(w.id); continue; }
                RegisterSpawn(ref.get());
                PropRun pr; pr.h = ref->GetHandle(); pr.born = NowSec();
                for (auto& nm : w.names) pr.keys.emplace_back(nm.c_str());
                run = g_propRun.emplace(w.id, std::move(pr)).first;
                Log(std::format("Prop {:X} spawned from {}", w.id, w.bq));
            }
            auto ref = run->second.h.get(); if (!ref) continue;
            auto* o = ref->Get3D(); if (!o) continue;
            if (w.haveB) {
                const std::size_t n = std::min(w.b.size(), run->second.keys.size());
                for (std::size_t i = 0; i < n; i++) if (auto* nd = o->GetObjectByName(run->second.keys[i])) {
                    const auto& b = w.b[i];
                    nd->local.rotate = FromQuat(b[0], b[1], b[2], b[3]); nd->local.translate = { b[4], b[5], b[6] }; nd->local.scale = b[7];
                }
            }
            o->local.translate = { w.k.p[0], w.k.p[1], w.k.p[2] };
            o->local.rotate = FromQuat(w.k.q[0], w.k.q[1], w.k.q[2], w.k.q[3]);
            o->local.scale = w.k.s;
            ref->data.location = { w.k.p[0], w.k.p[1], w.k.p[2] };
            RE::NiUpdateData ud{}; o->Update(ud);
        }
    }

    // ---- freeze the NPCs around you during playback: index, disable, and enable them again afterwards
    std::atomic<bool> g_freezeNpcs{ true };
    std::vector<RE::ActorHandle> g_frozen;   // game thread only
    fs::path FrozenFile() { return EdDir() / "frozen.txt"; }
    void SaveFrozen() {
        std::ofstream f(FrozenFile(), std::ios::trunc);
        for (auto& h : g_frozen) if (auto a = h.get()) f << std::hex << a->GetFormID() << "\n";
    }
    void RestoreNpcs() {   // game thread
        int n = 0;
        for (auto& h : g_frozen) if (auto a = h.get()) { a->EnableAI(true); n++; }
        const bool had = !g_frozen.empty();
        g_frozen.clear();
        std::error_code ec; fs::remove(FrozenFile(), ec);
        if (had) Log(std::format("NPCs restored: {}", n));
    }
    void RestoreNpcsFromFile() {   // after a crash or quit: enable everything listed in frozen.txt
        std::ifstream f(FrozenFile()); if (!f) return;
        std::string ln; int n = 0;
        while (std::getline(f, ln)) {
            const auto id = (RE::FormID)std::strtoul(ln.c_str(), nullptr, 16);
            if (auto a = RE::TESForm::LookupByID<RE::Actor>(id)) { if (!a->IsAIEnabled()) { a->EnableAI(true); n++; } }
        }
        std::error_code ec; fs::remove(FrozenFile(), ec);
        Log(std::format("NPCs restored from frozen.txt: {}", n));
    }
    bool IsCrowd(RE::TESObjectREFR* r) { for (auto& c : g_crowd) if (c.h.get().get() == r) return true; return false; }
    void FreezeNpcs() {    // game thread
        if (!g_freezeNpcs.load()) return;
        auto pl = RE::ProcessLists::GetSingleton(); auto pc = RE::PlayerCharacter::GetSingleton();
        if (!pl || !pc) return;
        RE::Actor* standIn = nullptr;
        if (auto r = g_standIn.get()) standIn = r->As<RE::Actor>();
        std::vector<RE::ActorHandle> all;
        for (auto* arr : { &pl->highActorHandles })
            for (auto& h : *arr) all.push_back(h);
        int n = 0;
        for (auto& h : all) {
            auto a = h.get(); if (!a) continue;
            if (a.get() == pc || a.get() == standIn || IsCrowd(a.get()) || a->IsDead() || !a->IsAIEnabled()) continue;
            a->StopCombat();
            a->EnableAI(false);
            g_frozen.push_back(h); n++;
        }
        SaveFrozen();
        Log(std::format("NPCs frozen (AI switched off until playback ends): {}", n));
    }
    // After playback the camera could only turn a limited amount: bring the camera angles back into range.
    float g_zoomT = -1, g_zoomC = -1;
    void FixCameraAngles(const char* when) {
        auto pc = RE::PlayerCamera::GetSingleton(); if (!pc) return;
        const float two = 6.2831853f;
        auto wrap = [&](float v) { return std::remainder(v, two); };
        const bool after = std::string(when) == "after";
        float tt = 0, tc = 0, fx = 0, fy = 0;
        if (auto* tps = skyrim_cast<RE::ThirdPersonState*>(pc->cameraStates[RE::CameraState::kThirdPerson].get())) {
            tt = tps->targetYaw; tc = tps->currentYaw; fx = tps->freeRotation.x; fy = tps->freeRotation.y;
            Log(std::format("Camera zoom {}: target {:.3f} current {:.3f} saved {:.3f} pitchZoom {:.3f}", when, tps->targetZoomOffset, tps->currentZoomOffset, tps->savedZoomOffset, tps->pitchZoomOffset));
            if (!after) { g_zoomT = tps->targetZoomOffset; g_zoomC = tps->currentZoomOffset; }
            if (after) { tps->targetYaw = wrap(tt); tps->currentYaw = wrap(tc); if (g_zoomT >= 0) { tps->targetZoomOffset = g_zoomT; tps->currentZoomOffset = g_zoomC; } }
        }
        Log(std::format("Camera angles {}: player camera yaw {:.2f}, third person target {:.2f} current {:.2f} free {:.2f},{:.2f}", when, pc->yaw, tt, tc, fx, fy));
        if (after) pc->yaw = wrap(pc->yaw);
    }

    // The free camera may leave an input context pushed, which could explain hotkeys that stop working after playback.
    std::vector<int> g_ctxBefore;
    void CheckInputContexts(bool before) {   // game thread
        auto cm = RE::ControlMap::GetSingleton(); if (!cm) return;
        std::vector<int> now;
        for (auto c : cm->contextPriorityStack) now.push_back((int)c);
        std::string txt; for (int c : now) txt += std::to_string(c) + " ";
        if (before) { g_ctxBefore = now; Log("Input contexts before playback: " + txt); return; }
        Log("Input contexts after playback: " + txt);
        for (int c : now) {
            if (std::find(g_ctxBefore.begin(), g_ctxBefore.end(), c) == g_ctxBefore.end())
                Log(std::format("Input: context {} was added during playback and is still active", c));
        }
    }

    // ---- the real player is parked out of the way while a recording plays (her stand-in plays her part)
    bool EvIsSet(const char* name);
    void EvSet(const char* name, bool on);
    void HidePlayerModel(bool hide) {   // third person, first person and the current model: the engine shows her again by itself, so this runs every tick
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        for (auto* n3 : { pc->Get3D(), pc->Get3D(false), pc->Get3D(true) })
            if (n3) { if (hide) n3->GetFlags().set(RE::NiAVObject::Flag::kHidden); else n3->GetFlags().reset(RE::NiAVObject::Flag::kHidden); }
    }
    std::atomic<bool> g_parkPlayer{ true };
    struct Parked { bool on = false; RE::NiPoint3 home{}; RE::FormID cell = 0; float grav = 0.f; } g_parked;
    fs::path ParkFile() { return EdDir() / "parked.txt"; }
    void ParkPlayer() {   // game thread: she stays where she is (the world is loaded around her) but her model is hidden
        if (!g_parkPlayer.load() || g_parked.on) return;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        g_parked.home = pc->GetPosition();
        HidePlayerModel(true);
        g_parked.on = true;
        Log("Your character's model is hidden until playback ends (she stays where she is)");
    }
    void UnparkPlayer() {   // game thread
        if (!g_parked.on) return;
        g_parked.on = false;
        HidePlayerModel(false);
        Log("Your character's model is shown again");
    }
    void RecoverParked() {   // after a crash, quit or load: if a save was made while she was parked, bring her home
        std::ifstream f(ParkFile()); if (!f) return;
        std::string ln; std::getline(f, ln); f.close();
        std::error_code ec; fs::remove(ParkFile(), ec);
        char* e = nullptr; const auto cell = (RE::FormID)std::strtoul(ln.c_str(), &e, 16);
        float x = 0, y = 0, z = 0; if (std::sscanf(e ? e : "", "%f %f %f", &x, &y, &z) != 3) return;
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc || !pc->GetParentCell()) return;
        if (pc->GetParentCell()->GetFormID() == cell && pc->GetPositionZ() > z + 1500.f) {
            pc->SetPosition(RE::NiPoint3{ x, y, z }, true); SetHidden(pc, false);
            Log("Your character was found parked after a load: moved back");
        } else SetHidden(pc, false);
    }
    // Copies of NPCs that an earlier playback left in the world: runtime-made actors whose original is loaded too.
    // Normal (wide = false): only copies whose AI is switched off, as our stand-ins are. Wide: any runtime copy of a loaded NPC.
    int CleanupNpcCopies(const char* why, bool wide) {   // game thread
        auto pl = RE::ProcessLists::GetSingleton(); auto pc = RE::PlayerCharacter::GetSingleton(); if (!pl || !pc) return 0;
        std::vector<RE::ActorHandle> hs;
        for (auto* arr : { &pl->highActorHandles, &pl->middleHighActorHandles, &pl->middleLowActorHandles, &pl->lowActorHandles })
            hs.insert(hs.end(), arr->begin(), arr->end());
        std::set<RE::FormID> orig;
        for (auto& h : hs) { auto a = h.get(); if (!a || a.get() == pc || a->IsDynamicForm()) continue; if (auto* b = a->GetActorBase()) orig.insert(b->GetFormID()); }
        int n = 0;
        for (auto& h : hs) {
            auto a = h.get(); if (!a || a.get() == pc || !a->IsDynamicForm() || a->IsDisabled()) continue;
            if (g_standIn.get().get() == a.get() || IsCrowd(a.get())) continue;
            bool dying = false; for (auto& d : g_dying) if (d.h.get().get() == a.get()) dying = true;
            if (dying) continue;
            if (a->IsPlayerTeammate() || a->IsSummoned() || a->IsCommandedActor()) continue;
            auto* b = a->GetActorBase(); if (!b) continue;
            const bool uniq = b->IsUnique();   // a named NPC never has a second copy of itself in the world
            if (!orig.count(b->GetFormID()) && !uniq) continue;
            if (!wide && !uniq && a->IsAIEnabled()) continue;
            const char* nm = a->GetDisplayFullName();
            Log(std::format("NPC copy removed ({}): {} {:X}", why, nm ? nm : "?", a->GetFormID()));
            a->Disable(); a->SetDelete(true); n++;
        }
        if (n) Log(std::format("NPC copies removed ({}): {}", why, n));
        return n;
    }
    void BeginCamera() {
        if (g_cam.size() < 2) return;
        auto pc = RE::PlayerCamera::GetSingleton(); if (!pc) return;
        FixCameraAngles("before");
        InstallHook(pc->cameraStates[RE::CameraState::kFree].get());
        pc->SetState(pc->cameraStates[RE::CameraState::kFree].get());   // engine free camera; we overwrite its pose every frame
        g_lastTick = 0; g_lastDiag = 0; g_ticks = 0; g_travelBusy = false; g_play = true;
        if (!g_standBusy.load()) CleanupLeftovers("playback start");
        g_lastPosSeen = -1;
        SpawnStandIn();
        FreezeNpcs();
        ParkPlayer();
        EvSet("DirectorMode_PlaybackActive", true);
        Log("Camera takeover started");
        g_adj.clear(); g_solveLog = 0; g_cfgsLoaded = false; g_scale0.clear(); g_scaleLog = 0; g_tipLogged.clear(); g_attLogged.clear(); g_attLogN = 0;
        NewTimelineShow(true);
        if (g_tlWasOpen) g_tlReopenAt = NowSec() + 6.0;   // the scene needs a few seconds without the window to initialise
    }
    void ReturnHome() {
        if (!g_traveled.load()) { if (g_saved.valid) ClearStart(); return; }
        Origin o = g_origin;
        if (!o.valid) { Note("Playback finished. Could not return: the starting place had no editor id."); g_traveled = false; return; }
        g_busy = true;
        std::thread([o] {
            for (int i = 0; i < 400 && g_travelBusy.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            for (int i = 0; i < 100 && g_standBusy.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            g_cancel = false;
            Note("Returning to where you started...");
            bool ok = TravelTo(o.interior, o.cellEd, o.wsEd, o.cellQ, o.x, o.y, o.z);
            Note(ok ? "Back at the starting place." : "Could not confirm the return; check where you are (the saved start is kept).");
            if (ok) ClearStart();
            g_traveled = false; g_busy = false;
        }).detach();
    }
    void Stop() {
        g_play = false;
        if (g_travelBusy.load()) g_cancel = true;
        if (auto pc = RE::PlayerCamera::GetSingleton()) pc->ForceThirdPerson();
        Log("Camera released");
        NewTimelineShow(false);
        EvSet("DirectorMode_PlaybackActive", false);
        SKSE::GetTaskInterface()->AddTask([] { UnparkPlayer(); RemoveStandIn(); RestoreNpcs(); FixCameraAngles("after"); });
        if (g_auto.load()) ReturnHome();
    }
    // Recorder and Editor are separate plugins: they share these named events so only one of them works at a time.
    HANDLE SharedEv(const char* name) {   // kept open for the life of the game: a named event vanishes when its last handle closes
        static std::mutex mx; static std::map<std::string, HANDLE> hs;
        std::lock_guard<std::mutex> lk(mx);
        auto it = hs.find(name); if (it != hs.end()) return it->second;
        HANDLE h = CreateEventA(nullptr, TRUE, FALSE, name); hs[name] = h; return h;
    }
    bool EvIsSet(const char* name) { HANDLE h = SharedEv(name); return h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0; }
    void EvSet(const char* name, bool on) { HANDLE h = SharedEv(name); if (!h) return; if (on) SetEvent(h); else ResetEvent(h); }
    void Start();
    void Start() {
        if (g_cam.size() < 2 || g_busy.load()) return;
        TimelineShow(false);   // the timeline window stops scenes from initialising while it is open: it is closed for the start and reopened after
        if (EvIsSet("DirectorMode_RecordingActive")) {   // a recording is running: ask the Recorder to stop it first, then carry on
            Note("A recording is running: stopping it first...");
            EvSet("DirectorMode_StopRecordingReq", true);
            g_busy = true;
            std::thread([] {
                for (int i = 0; i < 40 && EvIsSet("DirectorMode_RecordingActive"); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                EvSet("DirectorMode_StopRecordingReq", false);
                g_busy = false;
                if (EvIsSet("DirectorMode_RecordingActive")) { Note("The recording did not stop: playback cancelled."); return; }
                SKSE::GetTaskInterface()->AddTask([] { Start(); });
            }).detach();
            return;
        }
        Place p; { std::lock_guard<std::mutex> lk(g_mx); p = g_place;
            int idx = -1; for (int i = 0; i < (int)g_places.size(); i++) if (g_places[i].rel <= g_pos.load() + 0.05) idx = i;
            if (idx < 0 && !g_places.empty()) idx = 0;
            if (idx >= 0) p = g_places[idx].p;
            g_curPlaceIdx = idx; }
        const bool canTravel = g_auto.load() && p.valid && (p.interior ? !p.cellEd.empty() : !p.wsEd.empty());
        if (!canTravel) {
            Note(g_auto.load() ? "No usable place information in this recording: playing from where you stand." : "Auto-travel is off: playing from where you stand.");
            BeginCamera(); return;
        }
        Origin here = CaptureHere();
        const bool closeBy = std::hypot(here.x - p.x, here.y - p.y) < 6000.0;   // same worldspace but far away: the recorded area is not loaded
        const bool already = here.valid && (p.interior ? (here.interior && here.cellEd == p.cellEd) : (!here.interior && here.wsEd == p.wsEd && closeBy));
        if (g_saved.valid && already) { g_origin = g_saved; Note("Keeping your earlier saved starting place as home."); }
        else { g_origin = here; if (here.valid) { g_saved = here; SaveStart(here); Log("Starting place saved to start.txt (replacing any older one)"); } }
        if (already) { Note(g_saved.valid && !(g_saved.x == here.x && g_saved.y == here.y) ? "Already in the recorded place; you will be returned to your saved start." : "Already in the recorded place."); g_traveled = g_origin.valid; BeginCamera(); return; }
        g_busy = true; g_cancel = false;
        std::thread([p] {
            Note("Travelling to the recorded place...");
            bool ok = TravelTo(p.interior, p.cellEd, p.wsEd, p.cellQ, p.x, p.y, p.z);
            if (g_cancel.load()) { g_busy = false; return; }
            g_traveled = true;
            if (!ok) { Note("Arrival not confirmed; starting playback anyway."); }
            else Note("Arrived. Starting playback.");
            OnGame([] { BeginCamera(); return true; });
            g_busy = false;
        }).detach();
    }

    // Called every frame during playback: when the recording crosses into another interior or worldspace,
    // pause the recording, take the player there, then carry on.
    void CheckZoneChange() {
        PlaceEv ev; int idx = -1;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (int i = 0; i < (int)g_places.size(); i++) if (g_places[i].rel <= g_pos.load() + 0.05) idx = i;
            if (idx < 0 || idx == g_curPlaceIdx.load()) return;
            ev = g_places[idx];
        }
        g_curPlaceIdx = idx;
        auto here = CaptureHere(); if (!here.valid) return;
        const std::string hereKey = here.interior ? "I:" + here.cellEd : "W:" + here.wsEd;
        if (hereKey == ev.key) return;
        g_travelBusy = true; g_traveled = true; g_cancel = false;
        std::thread([ev] {
            Note("The recording moves to " + (ev.p.interior ? ev.p.cellName : ev.p.wsName) + ": taking you there...");
            OnGame([] { UnparkPlayer(); RemoveStandIn(); RestoreNpcs(); return true; });
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            for (int i = 0; i < 100 && g_standBusy.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            bool ok = TravelTo(ev.p.interior, ev.p.cellEd, ev.p.wsEd, ev.p.cellQ, ev.p.x, ev.p.y, ev.p.z);
            OnGame([] { SpawnStandIn(); FreezeNpcs(); ParkPlayer(); return true; });
            Note(ok ? "Arrived, playback continues." : "Zone change not confirmed; playback continues.");
            g_travelBusy = false;
        }).detach();
    }


    // =====================================================================================================
    // Camera rigs (step 1 of the in-game editor): the same camera modes as the browser Viewer, driven from the recorded player track
    // =====================================================================================================
    MENU_WINDOW g_radialWin = nullptr;
    MENU_WINDOW g_timeWin = nullptr;
    void TimelineShow(bool on) { if (!g_timeWin) return; if (!on) { if (g_timeWin->IsOpen.load()) g_tlWasOpen = true; g_timeWin->IsOpen = false; } else g_timeWin->IsOpen = true; }
    enum { CM_RECORDED, CM_FREE, CM_FIRST, CM_BEHIND, CM_LAG, CM_SIDEL, CM_SIDER, CM_FACE, CM_COUNT };
    int g_camMode = CM_RECORDED;
    float g_rigDist = 220.f, g_rigFace = 90.f, g_rigHeight = 110.f, g_rigAim = 140.f, g_rigOrbit = 0.f, g_rigLag = 0.45f;
    std::vector<float> g_marks;   // camera bookmarks (seconds)
    // which local axis of the camera node looks forward / up: measured from the recording itself the first time a rig is used
    int g_axF = 1, g_axU = 2; float g_sF = 1.f, g_sU = 1.f; bool g_axisCal = false;
    const char* kCamNames[CM_COUNT] = { "Recorded camera", "Free fly", "First person", "Behind (locked)", "Behind (lag)", "Side left", "Side right", "Face cam" };

    void CalibrateAxes() {
        g_axisCal = true;
        double len = 0; { std::lock_guard<std::mutex> lk(g_mx); if (g_cam.size() >= 2) len = (g_cam.back().t - g_cam.front().t) / 1000.0; }
        double fs[6] = { 0, 0, 0, 0, 0, 0 }, us[6] = { 0, 0, 0, 0, 0, 0 }; int n = 0;
        for (double t = 0; t < len && n < 150; t += 0.7) {
            float c[7], v[7]; std::vector<std::array<float, 8>> b;
            if (!Sample(t, c) || !SampleTrack(t, v, b)) continue;
            const double dx = v[0] - c[0], dy = v[1] - c[1], dz = v[2] + 120.0 - c[2];
            const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d < 60.0 || d > 700.0) continue;
            const RE::NiMatrix3 R = FromQuat(c[3], c[4], c[5], c[6]);
            for (int k = 0; k < 3; k++) {
                const double ax = R.entry[0][k], ay = R.entry[1][k], az = R.entry[2][k];
                const double fd = (ax * dx + ay * dy + az * dz) / d;
                fs[k * 2] += fd; fs[k * 2 + 1] -= fd;
                us[k * 2] += az; us[k * 2 + 1] -= az;
            }
            n++;
        }
        if (n < 5) { Log("Camera axes: too few samples, using the usual ones (forward +Y, up +Z)"); return; }
        int bf = 0; for (int i = 1; i < 6; i++) if (fs[i] > fs[bf]) bf = i;
        g_axF = bf / 2; g_sF = (bf % 2 == 0) ? 1.f : -1.f;
        int bu = -1; for (int i = 0; i < 6; i++) { if (i / 2 == g_axF) continue; if (bu < 0 || us[i] > us[bu]) bu = i; }
        g_axU = bu / 2; g_sU = (bu % 2 == 0) ? 1.f : -1.f;
        Log(std::format("Camera axes measured from {} samples: forward axis {} sign {:+.0f} (score {:.2f}), up axis {} sign {:+.0f} (score {:.2f})", n, g_axF, g_sF, fs[bf] / n, g_axU, g_sU, us[bu] / n));
    }
    RE::NiMatrix3 LookMatrix(const double p[3], const double t[3], bool levelOnly) {
        double f[3] = { t[0] - p[0], t[1] - p[1], t[2] - p[2] };
        if (levelOnly) f[2] = 0;
        double fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]); if (fl < 1e-6) { f[1] = 1; fl = 1; }
        for (auto& x : f) x /= fl;
        double r[3] = { f[1], -f[0], 0 }; double rl = std::sqrt(r[0] * r[0] + r[1] * r[1]);
        if (rl < 1e-6) { r[0] = 1; r[1] = 0; rl = 1; }
        r[0] /= rl; r[1] /= rl;
        const double u[3] = { r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0] };
        double col[3][3];   // columns of the node's rotation
        for (int i = 0; i < 3; i++) { col[g_axF][i] = f[i] * g_sF; col[g_axU][i] = u[i] * g_sU; }
        const int k = 3 - g_axF - g_axU, a = (k + 1) % 3, b = (k + 2) % 3;   // the remaining axis completes a right-handed set
        col[k][0] = col[a][1] * col[b][2] - col[a][2] * col[b][1];
        col[k][1] = col[a][2] * col[b][0] - col[a][0] * col[b][2];
        col[k][2] = col[a][0] * col[b][1] - col[a][1] * col[b][0];
        RE::NiMatrix3 m;
        for (int c = 0; c < 3; c++) for (int r2 = 0; r2 < 3; r2++) m.entry[r2][c] = (float)col[c][r2];
        return m;
    }
    // Camera pose for the chosen rig. The rigs follow the recorded player track; returns false when there is none.
    bool RigPose(double sec, double dt, RE::NiPoint3& outPos, RE::NiMatrix3& outRot) {
        float v[7]; std::vector<std::array<float, 8>> b;
        if (!SampleTrack(sec, v, b)) return false;
        // axes: forward = local +Y, up = local +Z, right = local +X (checked against the real recording; the automatic measuring was unreliable)
        static bool smInit = false; static double sx = 0, sy = 0, sz = 0, syaw = 0;
        double bx = v[0], by = v[1], bz = v[2], yaw = v[5];
        // Aim at the copy's real, posed body (head / chest / hips / feet), not at the recorded standing position: in a scene the
        // animation moves the body away from where the actor "stands".
        if (auto ref = g_standIn.get()) if (auto* r3 = ref->Get3D()) {
            const char* nm = "NPC Root [Root]"; double nomH = 0;
            if (g_rigAim >= 140.f) { nm = "NPC Head [Head]"; nomH = 150; }
            else if (g_rigAim >= 100.f) { nm = "NPC Spine2 [Spn2]"; nomH = 120; }
            else if (g_rigAim >= 50.f) { nm = "NPC Pelvis [Pelv]"; nomH = 95; }
            if (g_camMode == CM_FIRST || g_camMode == CM_FACE) { nm = "NPC Head [Head]"; nomH = 150; }
            if (auto* nd = r3->GetObjectByName(RE::BSFixedString(nm))) {
                const auto wp = nd->world.translate;
                bx = wp.x; by = wp.y; bz = wp.z - nomH;   // "feet" level implied by the live node
            }
        }
        if (g_camMode == CM_LAG) {
            if (!smInit || std::hypot(bx - sx, by - sy) > 1200.0) { sx = bx; sy = by; sz = bz; syaw = yaw; smInit = true; }
            const double a = 1.0 - std::exp(-dt / std::max(0.05, (double)g_rigLag));
            double dy = yaw - syaw; while (dy > 3.14159265) dy -= 6.2831853; while (dy < -3.14159265) dy += 6.2831853;
            sx += (bx - sx) * a; sy += (by - sy) * a; sz += (bz - sz) * a; syaw += dy * a;
            bx = sx; by = sy; bz = sz; yaw = syaw;
        } else smInit = false;
        const double ya = yaw + g_rigOrbit * 3.14159265 / 180.0;
        const double fx = std::sin(ya), fy = std::cos(ya), rx = std::cos(ya), ry = -std::sin(ya);
        double p[3], t[3] = { bx, by, bz + g_rigAim };
        bool level = false;
        switch (g_camMode) {
        case CM_FIRST: p[0] = bx + std::sin(yaw) * 12; p[1] = by + std::cos(yaw) * 12; p[2] = bz + 150.0; t[0] = p[0] + fx * 100; t[1] = p[1] + fy * 100; t[2] = p[2]; level = true; break;
        case CM_SIDEL: p[0] = bx - rx * g_rigDist; p[1] = by - ry * g_rigDist; p[2] = bz + g_rigHeight; break;
        case CM_SIDER: p[0] = bx + rx * g_rigDist; p[1] = by + ry * g_rigDist; p[2] = bz + g_rigHeight; break;
        case CM_FACE: p[0] = bx + fx * g_rigFace; p[1] = by + fy * g_rigFace; p[2] = bz + g_rigAim; break;
        default: p[0] = bx - fx * g_rigDist; p[1] = by - fy * g_rigDist; p[2] = bz + g_rigHeight; break;   // behind, locked or lag
        }
        outPos = RE::NiPoint3{ (float)p[0], (float)p[1], (float)p[2] };
        outRot = LookMatrix(p, t, level);
        return true;
    }

    // Free fly: our own fly camera (mouse look, WASD), so it can start from wherever the camera was and not from a stale engine position.
    bool g_flyInit = false; double g_fpos[3] = { 0, 0, 0 }, g_fyaw = 0, g_fpitch = 0; float g_flySpeed = 500.f;
    std::atomic<int> g_mdx{ 0 }, g_mdy{ 0 }, g_mouseSeen{ 0 };
    double g_lastP[3] = { 0, 0, 0 }, g_lastFwd[3] = { 0, 1, 0 };
    bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
    bool GameFocused() { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }
    bool FlyPose(double dt, RE::NiPoint3& outPos, RE::NiMatrix3& outRot) {
        if (!g_flyInit) {
            for (int i = 0; i < 3; i++) g_fpos[i] = g_lastP[i];
            g_fyaw = std::atan2(g_lastFwd[0], g_lastFwd[1]); g_fpitch = std::asin(std::max(-1.0, std::min(1.0, g_lastFwd[2])));
            g_flyInit = true; g_mdx = 0; g_mdy = 0;
        }
        int dx = g_mdx.exchange(0), dy = g_mdy.exchange(0);
        {   // with the timeline window open the game may not send mouse movement: fall back to how far the mouse pointer moved
            static POINT lp{ 0, 0 }; static bool lv = false;
            if (KeyDown(VK_SHIFT)) { POINT pt; if (GetCursorPos(&pt)) { if (lv && dx == 0 && dy == 0) { dx = pt.x - lp.x; dy = pt.y - lp.y; } lp = pt; lv = true; } } else lv = false;
        }
        const bool uiR = g_radialWin && g_radialWin->IsOpen.load(), uiT = g_timeWin && g_timeWin->IsOpen.load();
        const bool foc = GameFocused();
        static double dbg = 0; if (NowSec() - dbg > 2.0) { dbg = NowSec(); Log(std::format("Fly: pos {:.0f},{:.0f},{:.0f} yaw {:.2f} pitch {:.2f} radialOpen={} timelineOpen={} focused={} W={} mouseSeen={}", g_fpos[0], g_fpos[1], g_fpos[2], g_fyaw, g_fpitch, uiR, uiT, foc, KeyDown('W'), g_mouseSeen.load())); }
        if (foc && !uiR) {
            const bool shiftHeld = KeyDown(VK_SHIFT);   // like Photo Mode: the mouse only steers the camera while Shift is held
            if (shiftHeld) { g_fyaw += dx * 0.0022; g_fpitch -= dy * 0.0022; }
            g_fpitch = std::max(-1.5, std::min(1.5, g_fpitch));
            const double cp = std::cos(g_fpitch), sy = std::sin(g_fyaw), cy = std::cos(g_fyaw);
            const double f[3] = { sy * cp, cy * cp, std::sin(g_fpitch) }, r[3] = { cy, -sy, 0 };
            const double sp = g_flySpeed * 1.0 * dt;
            double mv[3] = { 0, 0, 0 };
            if (KeyDown('W')) for (int i = 0; i < 3; i++) mv[i] += f[i];
            if (KeyDown('S')) for (int i = 0; i < 3; i++) mv[i] -= f[i];
            if (KeyDown('D')) for (int i = 0; i < 3; i++) mv[i] += r[i];
            if (KeyDown('A')) for (int i = 0; i < 3; i++) mv[i] -= r[i];
            if (shiftHeld) { if (KeyDown(VK_LBUTTON)) mv[2] += 1; if (KeyDown(VK_RBUTTON)) mv[2] -= 1; }   // Shift + left / right mouse button = up / down
            for (int i = 0; i < 3; i++) g_fpos[i] += mv[i] * sp;
        }
        const double cp = std::cos(g_fpitch);
        const double p[3] = { g_fpos[0], g_fpos[1], g_fpos[2] };
        const double t[3] = { p[0] + std::sin(g_fyaw) * cp, p[1] + std::cos(g_fyaw) * cp, p[2] + std::sin(g_fpitch) };
        outPos = RE::NiPoint3{ (float)p[0], (float)p[1], (float)p[2] };
        outRot = LookMatrix(p, t, false);
        return true;
    }
    // Runs on the game thread, inside the engine's own camera update (see the hook below), once per frame.
    // ---- light on the camera: a plain white-ish light from the game's own lights that is moved to the camera every tick
    std::vector<RE::TESObjectLIGH*> g_lightCands; bool g_lightScanned = false; int g_lightUsed = -1;
    void ScanLights() {
        g_lightScanned = true; g_lightCands.clear();
        auto* dh = RE::TESDataHandler::GetSingleton(); if (!dh) return;
        using F = RE::TES_LIGHT_FLAGS;
        struct C { RE::TESObjectLIGH* l; int score; };
        std::vector<C> cs;
        for (auto* l : dh->GetFormArray<RE::TESObjectLIGH>()) {
            if (!l) continue;
            if (!l->data.flags.all(F::kDynamic)) continue;
            if (l->data.flags.any(F::kNegative, F::kFlicker, F::kFlickerSlow, F::kPulse, F::kPulseSlow, F::kOffByDefault, F::kSpotlight, F::kSpotShadow, F::kHemiShadow, F::kOmniShadow)) continue;
            const int rad = (int)l->data.radius; if (rad < 300 || rad > 1500) continue;
            const int r = l->data.color.red, g = l->data.color.green, b = l->data.color.blue;
            const int mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b));
            if (mx < 200) continue;
            cs.push_back({ l, (mx - mn) * 4 + std::abs(800 - rad) / 10 });
        }
        std::sort(cs.begin(), cs.end(), [](const C& a, const C& b) { return a.score < b.score; });
        for (std::size_t i = 0; i < cs.size() && i < 40; i++) g_lightCands.push_back(cs[i].l);
        Log(std::format("Camera light: {} candidate lights found", (int)g_lightCands.size()));
    }
    void UpdateCamLight() {   // game thread
        auto drop = [] { if (auto r = g_lightRef.get()) { r->Disable(); r->SetDelete(true); } g_lightRef.reset(); };
        if (!g_camLight.load()) { if (g_lightRef.get()) drop(); return; }
        auto pc = RE::PlayerCharacter::GetSingleton(); if (!pc) return;
        if (!g_lightScanned) ScanLights();
        if (g_lightCands.empty()) return;
        const int pick = g_lightPick.load();
        if (g_lightRef.get() && pick != g_lightUsed) drop();
        if (!g_lightRef.get()) {
            static double last = 0; if (NowSec() - last < 1.0) return; last = NowSec();
            auto* l = g_lightCands[(std::size_t)pick % g_lightCands.size()];
            auto ref = pc->PlaceObjectAtMe(l, false);
            if (!ref) { Log("Camera light: the game would not create the light"); return; }
            g_lightRef = ref->GetHandle(); g_lightUsed = pick;
            Log(std::format("Camera light: using {:08X} '{}' radius {} (choice {} of {})", l->GetFormID(), l->GetName() ? l->GetName() : "", (int)l->data.radius, pick % (int)g_lightCands.size() + 1, (int)g_lightCands.size()));
        }
        if (auto r = g_lightRef.get()) {
            const RE::NiPoint3 p{ (float)(g_lastP[0] + g_lastFwd[0] * 25.0), (float)(g_lastP[1] + g_lastFwd[1] * 25.0), (float)(g_lastP[2] + g_lastFwd[2] * 25.0) };
            r->data.location = p;
            if (auto* o = r->Get3D()) { o->local.translate = p; RE::NiUpdateData ud{}; o->Update(ud); }
        }
    }
    void Tick() {
        { static bool lastPlay = false; const bool pl = g_play.load(); if (pl != lastPlay) { lastPlay = pl; EvSet("DirectorMode_PlaybackActive", pl); }
          if (pl && EvIsSet("DirectorMode_StopPlaybackReq")) { EvSet("DirectorMode_StopPlaybackReq", false); Note("Playback stopped because a recording was started."); SKSE::GetTaskInterface()->AddTask([] { Stop(); }); } }
        if (g_play.load()) {
            auto now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (!g_travelBusy.load() && g_auto.load()) CheckZoneChange();
            if (g_lastTick > 0 && !g_paused.load() && !g_travelBusy.load()) g_pos = g_pos.load() + (now - g_lastTick) * g_speed;
            const double dtTick = g_lastTick > 0 ? std::min(0.25, now - g_lastTick) : 0.016;
            g_lastTick = now;
            float c[7];
            const bool more = Sample(g_pos.load(), c);
            if (g_lastPosSeen >= 0 && std::fabs(g_pos.load() - g_lastPosSeen) > 0.6 + dtTick * g_speed * 2.0) {
                g_seekAt = NowSec(); g_retired.clear(); g_lastMaint = 0;
                Log(std::format("Seek: {:.1f}s -> {:.1f}s", g_lastPosSeen, g_pos.load()));
            }
            g_lastPosSeen = g_pos.load();
            { static double dg = 0; if (NowSec() - dg > 3.0) { dg = NowSec(); StandInDiag(); } }
            if (auto pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot) {
                auto* root = pc->cameraRoot.get();
                RE::NiPoint3 rp; RE::NiMatrix3 rr; bool rig = false;
                if (g_camMode == CM_FREE) rig = FlyPose(dtTick, rp, rr);
                else { g_flyInit = false; if (g_camMode != CM_RECORDED && !g_travelBusy.load()) rig = RigPose(g_pos.load(), dtTick, rp, rr); }
                if (rig) { root->local.translate = rp; root->local.rotate = rr; }
                else { root->local.translate = { c[0], c[1], c[2] }; root->local.rotate = FromQuat(c[3], c[4], c[5], c[6]); }
                g_lastP[0] = root->local.translate.x; g_lastP[1] = root->local.translate.y; g_lastP[2] = root->local.translate.z;
                g_lastFwd[0] = root->local.rotate.entry[0][1]; g_lastFwd[1] = root->local.rotate.entry[1][1]; g_lastFwd[2] = root->local.rotate.entry[2][1];
                RE::NiUpdateData ud{}; root->Update(ud);
            }
            if (g_parked.on) HidePlayerModel(true);
            if (!g_travelBusy.load()) { UpdateStandIn(g_pos.load()); UpdateCrowd(g_pos.load()); UpdateProps(g_pos.load()); SolveScene(g_pos.load()); UpdateCamLight(); }
            if (g_tlReopenAt > 0 && NowSec() > g_tlReopenAt) { g_tlReopenAt = 0; g_tlWasOpen = false; TimelineShow(true); }
            ++g_ticks;
            if (now - g_lastDiag > 2.0) {
                g_lastDiag = now;
                float rd[3] = { 0, 0, 0 };
                if (auto pc = RE::PlayerCamera::GetSingleton(); pc && pc->cameraRoot) { auto& w = pc->cameraRoot->world.translate; rd[0] = w.x; rd[1] = w.y; rd[2] = w.z; }
                Log(std::format("tick {} pos {:.1f}s want ({:.0f},{:.0f},{:.0f}) camera root now ({:.0f},{:.0f},{:.0f})", g_ticks.load(), g_pos.load(), c[0], c[1], c[2], rd[0], rd[1], rd[2]));
            }
            if (!more) { g_play = false; SKSE::GetTaskInterface()->AddTask([] { Stop(); }); }
        }
    }

    // =====================================================================================================
    // Radial menu (Shift+R) and timeline overlay
    // =====================================================================================================
    int g_radCat = -1;
    struct RItem { const char* label; int id; };
    struct RCat { const char* label; std::vector<RItem> items; };
    const std::vector<RCat>& RadialCats() {
        static const std::vector<RCat> cats = {
            { "Recording", { { "Start / stop", 1 }, { "Marker", 2 }, { "Clear markers", 3 }, { "Skin dump", 4 } } },
            { "Playback", { { "Play / stop", 10 }, { "Pause", 11 }, { "Slower", 12 }, { "Faster", 13 }, { "Timeline", 14 } } },
            { "Camera", { { "Recorded", 20 }, { "Free fly", 21 }, { "First person", 22 }, { "Behind", 23 }, { "Behind lag", 24 }, { "Side left", 25 }, { "Side right", 26 }, { "Face cam", 27 } } },
            { "Tools", { { "Clean up copies", 30 }, { "Clean up NPC copies", 33 }, { "NPC copies (wide)", 34 }, { "Restore NPCs", 31 }, { "Settings panel", 32 } } },
        };
        return cats;
    }
    double Duration() { std::lock_guard<std::mutex> lk(g_mx); return g_cam.size() >= 2 ? (g_cam.back().t - g_cam.front().t) / 1000.0 : 0.0; }
    void DoRadial(int id) {   // game thread
        switch (id) {
        case 1: EvSet("DirectorMode_Cmd_Record", true); break;
        case 2: EvSet("DirectorMode_Cmd_Marker", true); break;
        case 3: EvSet("DirectorMode_Cmd_ClearMarkers", true); break;
        case 4: EvSet("DirectorMode_Cmd_Skin", true); break;
        case 10: if (g_play.load()) Stop(); else Start(); break;
        case 11: g_paused = !g_paused.load(); break;
        case 12: g_speed = std::max(0.125f, g_speed * 0.5f); break;
        case 13: g_speed = std::min(8.f, g_speed * 2.f); break;
        case 14: if (g_timeWin) g_timeWin->IsOpen = true; break;
        case 30: { const int n = CleanupLeftovers("radial menu"); RE::DebugNotification(std::format("Director Editor: removed {} copies", n).c_str()); break; }
        case 33: { const int n = CleanupNpcCopies("radial menu", false); RE::DebugNotification(std::format("Director Editor: removed {} NPC copies", n).c_str()); break; }
        case 34: { const int n = CleanupNpcCopies("radial menu, wide", true); RE::DebugNotification(std::format("Director Editor: removed {} NPC copies (wide)", n).c_str()); break; }
        case 31: RestoreNpcs(); RestoreNpcsFromFile(); break;
        case 32: SKSEMenuFramework::OpenMainMenu(); break;
        default: if (id >= 20 && id < 20 + CM_COUNT) g_camMode = id - 20; break;
        }
    }
    void __stdcall RenderRadial() {
        using namespace ImGuiMCP;
        auto io = GetIO(); auto draw = GetForegroundDrawList(); if (!io || !draw || !g_radialWin) return;
        const ImVec2 sz = io->DisplaySize; const ImVec2 c{ sz.x * 0.5f, sz.y * 0.5f };
        const ImVec2 mp = GetMousePos();
        const float dx = mp.x - c.x, dy = mp.y - c.y, rad = std::sqrt(dx * dx + dy * dy);
        float ang = std::atan2(dx, -dy); if (ang < 0) ang += 6.2831853f;   // 0 = straight up, clockwise
        const auto& cats = RadialCats();
        const float r0 = 60.f, r1 = 140.f, r2 = 150.f, r3 = 270.f;
        auto sector = [&](float ra, float rb, float a0, float a1, ImU32 col) {
            const int steps = 10;
            for (int i = 0; i < steps; i++) {
                const float u0 = a0 + (a1 - a0) * i / steps, u1 = a0 + (a1 - a0) * (i + 1) / steps;
                const ImVec2 p1{ c.x + std::sin(u0) * ra, c.y - std::cos(u0) * ra }, p2{ c.x + std::sin(u0) * rb, c.y - std::cos(u0) * rb };
                const ImVec2 p3{ c.x + std::sin(u1) * rb, c.y - std::cos(u1) * rb }, p4{ c.x + std::sin(u1) * ra, c.y - std::cos(u1) * ra };
                ImDrawListManager::AddQuadFilled(draw, p1, p2, p3, p4, col);
            }
        };
        auto label = [&](const char* t, float r, float a, ImU32 col) {
            const ImVec2 ts = CalcTextSize(t);
            ImDrawListManager::AddText(draw, ImVec2(c.x + std::sin(a) * r - ts.x * 0.5f, c.y - std::cos(a) * r - ts.y * 0.5f), col, t);
        };
        ImDrawListManager::AddCircleFilled(draw, c, r0 - 6.f, IM_COL32(15, 15, 20, 190), 32);
        label("Close", 0.f, 0.f, IM_COL32(230, 230, 230, 255));
        int hoverCat = -1, hoverItem = -1;
        const int nc = (int)cats.size(); const float gap = 0.03f;
        for (int i = 0; i < nc; i++) {
            const float a0 = 6.2831853f * i / nc + gap, a1 = 6.2831853f * (i + 1) / nc - gap;
            const bool hov = rad > r0 && rad < r1 && ang > a0 && ang < a1;
            if (hov) hoverCat = i;
            sector(r0, r1, a0, a1, i == g_radCat ? IM_COL32(60, 120, 200, 230) : hov ? IM_COL32(70, 70, 90, 230) : IM_COL32(30, 30, 40, 215));
            label(cats[i].label, (r0 + r1) * 0.5f, (a0 + a1) * 0.5f, IM_COL32(240, 240, 240, 255));
        }
        if (g_radCat >= 0 && g_radCat < nc) {
            const auto& items = cats[g_radCat].items; const int ni = (int)items.size();
            const float base = 6.2831853f * (g_radCat + 0.5f) / nc;   // the items fan out around their category
            const float span = std::min(6.2831853f * 0.9f, 0.55f * ni + 0.3f);
            for (int i = 0; i < ni; i++) {
                const float a0 = base - span * 0.5f + span * i / ni + gap * 0.5f, a1 = base - span * 0.5f + span * (i + 1) / ni - gap * 0.5f;
                float aa = ang; while (aa < a0 - 3.1415f) aa += 6.2831853f; while (aa > a0 + 3.1415f + span) aa -= 6.2831853f;
                const bool hov = rad > r2 && rad < r3 && aa > a0 && aa < a1;
                if (hov) hoverItem = items[i].id;
                bool on = false;
                if (items[i].id >= 20 && items[i].id < 20 + CM_COUNT) on = (g_camMode == items[i].id - 20);
                sector(r2, r3, a0, a1, on ? IM_COL32(40, 130, 90, 230) : hov ? IM_COL32(80, 80, 110, 240) : IM_COL32(35, 35, 48, 225));
                label(items[i].label, (r2 + r3) * 0.5f, (a0 + a1) * 0.5f, IM_COL32(245, 245, 245, 255));
            }
        }
        if (IsMouseClicked(0)) {
            if (rad < r0) g_radialWin->IsOpen = false;
            else if (hoverItem >= 0) { const int id = hoverItem; g_radialWin->IsOpen = false; g_radCat = -1; SKSE::GetTaskInterface()->AddTask([id] { DoRadial(id); }); }
            else if (hoverCat >= 0) g_radCat = (g_radCat == hoverCat) ? -1 : hoverCat;
        }
        if (IsKeyPressed(ImGuiKey_Escape, false)) g_radialWin->IsOpen = false;
    }
    void RescanKeep() {   // rescan, keeping the folder and recording that are picked
        const std::string f = (!g_folders.empty() && g_folderSel < (int)g_folders.size()) ? g_folders[g_folderSel] : std::string();
        const std::string n = (!g_shown.empty() && g_sel < (int)g_shown.size()) ? g_recs[g_shown[g_sel]].name : std::string();
        Rescan();
        for (int i = 0; i < (int)g_folders.size(); i++) if (g_folders[i] == f) { g_folderSel = i; ShowFolder(); break; }
        for (int k = 0; k < (int)g_shown.size(); k++) if (g_recs[g_shown[k]].name == n) { g_sel = k; break; }
    }
    bool DeleteRecFolder(const std::string& folder) {
        if (folder.empty() || folder.find("..") != std::string::npos) return false;
        std::error_code ec;
        const auto root = fs::weakly_canonical(RecDir(), ec); const auto tgt = fs::weakly_canonical(RecDir() / folder, ec);
        if (ec || tgt == root || tgt.string().rfind(root.string(), 0) != 0 || !fs::is_directory(tgt, ec)) return false;
        const auto n = fs::remove_all(tgt, ec);
        Log(std::format("Recording folder deleted: {} ({} files/folders)", folder, (unsigned long long)n));
        return !ec;
    }
    void __stdcall RenderTimeline() {
        using namespace ImGuiMCP;
        if (!g_timeWin) return;
        {   // mouse cursor on while the timeline is open; only while Shift is held in free fly does the mouse go to the camera
            static double lastPause = 0; static bool pauseOk = false;
            const bool steer = g_play.load() && g_camMode == CM_FREE && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
            g_timeWin->BlockUserInput = !steer;
            if (NowSec() - lastPause > 1.0) { lastPause = NowSec(); pauseOk = SKSEMenuFramework::SetWindowsPauseGame(false);
                static int n = 0; if (n++ < 3) Log(std::format("Timeline: SetWindowsPauseGame(false) available={}", pauseOk)); }
        }
        auto io = GetIO();
        if (io) { SetNextWindowPos(ImVec2(20.f, io->DisplaySize.y - 330.f), ImGuiCond_FirstUseEver); SetNextWindowSize(ImVec2(760.f, 400.f), ImGuiCond_FirstUseEver); }
        bool open = true;
        if (!Begin("Director Mode: Editor timeline", &open)) { End(); if (!open) g_timeWin->IsOpen = false; return; }
        {
            static double lastScan = 0;
            if (!g_play.load() && !g_loading.load() && NowSec() - lastScan > 5.0) { lastScan = NowSec(); RescanKeep(); }
            if (Button("Refresh list")) { lastScan = NowSec(); RescanKeep(); }
            SameLine(); Text("(the lists also refresh by themselves every few seconds)");
        }
        if (!g_recs.empty() && !g_folders.empty()) {
            auto label = [](const std::string& f) { return f.empty() ? std::string("(top level)") : f; };
            SetNextItemWidth(220.f);
            if (BeginCombo("##tfolder", label(g_folders[g_folderSel]).c_str())) {
                for (int i = 0; i < (int)g_folders.size(); i++) if (Selectable(label(g_folders[i]).c_str(), g_folderSel == i)) { g_folderSel = i; ShowFolder(); }
                EndCombo();
            }
            SameLine(); SetNextItemWidth(330.f);
            const std::string cur = g_shown.empty() ? std::string("(no recordings)") : g_recs[g_shown[g_sel]].name;
            if (BeginCombo("##trec", cur.c_str())) {
                for (int k = 0; k < (int)g_shown.size(); k++) if (Selectable(g_recs[g_shown[k]].name.c_str(), g_sel == k)) g_sel = k;
                EndCombo();
            }
            SameLine();
            if (!g_shown.empty() && !g_loading.load() && !g_play.load() && Button("Load")) {
                auto& r = g_recs[g_shown[g_sel]]; auto pth = RecDir() / r.folder / r.name;
                std::thread([pth] { LoadFile(pth); }).detach();
            }
            static std::string delArm;
            if (!g_folders[g_folderSel].empty() && !g_play.load() && !g_loading.load()) {
                const std::string fol = g_folders[g_folderSel];
                if (delArm != fol) { if (Button("Delete this recording folder...")) delArm = fol; }
                else {
                    Text("Really delete the folder '%s' and everything in it?", fol.c_str());
                    if (Button("Yes, delete it")) { DeleteRecFolder(fol); delArm.clear(); g_folderSel = 0; Rescan(); }
                    SameLine(); if (Button("Cancel")) delArm.clear();
                }
            }
        }
        const double len = Duration();
        Text("%s   time %.1f / %.1f s   speed %.2fx   %s", g_play.load() ? (g_paused.load() ? "PAUSED" : "PLAYING") : "stopped", g_pos.load(), len, g_speed, g_busy.load() ? "(travelling)" : "");
        if (len > 0) {
            float p = (float)g_pos.load();
            SetNextItemWidth(720.f);
            if (SliderFloat("##scrub", &p, 0.f, (float)len, "%.1f s")) g_pos = p;
            if (!g_play.load()) { if (Button("Play from camera")) SKSE::GetTaskInterface()->AddTask([] { Start(); }); }
            else {
                if (Button(g_paused.load() ? "Resume" : "Pause")) g_paused = !g_paused.load();
                SameLine(); if (Button("Stop")) SKSE::GetTaskInterface()->AddTask([] { Stop(); });
            }
            SameLine(); if (Button("-5 s")) g_pos = std::max(0.0, g_pos.load() - 5.0);
            SameLine(); if (Button("+5 s")) g_pos = std::min(len, g_pos.load() + 5.0);
            SameLine(); if (Button("0.25x")) g_speed = 0.25f;
            SameLine(); if (Button("0.5x")) g_speed = 0.5f;
            SameLine(); if (Button("1x")) g_speed = 1.f;
            SameLine(); if (Button("2x")) g_speed = 2.f;
            SameLine(); if (Button("4x")) g_speed = 4.f;
        } else Text("Load a recording in the Playback panel first.");
        Text(" ");
        Combo("Camera", &g_camMode, "Recorded camera\0Free fly (engine free camera)\0First person\0Behind (locked)\0Behind (lag)\0Side left\0Side right\0Face cam\0");
        if (g_camMode >= CM_FIRST) {
            if (g_camMode == CM_FACE) SliderFloat("Distance from face", &g_rigFace, 30.f, 300.f, "%.0f");
            else if (g_camMode != CM_FIRST) SliderFloat("Distance", &g_rigDist, 40.f, 800.f, "%.0f");
            if (g_camMode != CM_FIRST && g_camMode != CM_FACE) SliderFloat("Camera height", &g_rigHeight, -50.f, 350.f, "%.0f");
            SliderFloat("Aim height (face 150, chest 125, hips 95, feet 10)", &g_rigAim, 0.f, 200.f, "%.0f");
            SliderFloat("Orbit around her (degrees)", &g_rigOrbit, -180.f, 180.f, "%.0f");
            if (g_camMode == CM_LAG) SliderFloat("Lag time (s)", &g_rigLag, 0.05f, 2.f, "%.2f");
            if (Button("Face")) g_rigAim = 150.f; SameLine(); if (Button("Chest")) g_rigAim = 125.f; SameLine(); if (Button("Hips")) g_rigAim = 95.f; SameLine(); if (Button("Feet")) g_rigAim = 10.f;
        }
        if (g_camMode == CM_FREE) { SliderFloat("Fly speed", &g_flySpeed, 20.f, 8000.f, "%.0f"); Text("Free fly: hold Shift and move the mouse to look (the mouse stays a normal mouse otherwise); Shift + left mouse button = up, Shift + right mouse button = down; Shift + wheel up / down = faster / slower; W A S D move. No other keys are used."); }
        Text(" ");
        if (Button("Add bookmark here")) g_marks.push_back((float)g_pos.load());
        for (std::size_t i = 0; i < g_marks.size(); i++) {
            SameLine(); char lb[32]; std::snprintf(lb, sizeof lb, "%.1fs##m%d", g_marks[i], (int)i);
            if (Button(lb)) g_pos = g_marks[i];
        }
        if (!g_marks.empty()) { SameLine(); if (Button("Clear bookmarks")) g_marks.clear(); }
        if (Button("Close timeline")) g_timeWin->IsOpen = false;
        End();
        if (!open) g_timeWin->IsOpen = false;
    }

    // ---- New timeline: a bar drawn over the game that never pauses anything. It has its own mouse pointer, driven by the
    // mouse movement events, so it needs no keys and no cursor from the menu system.
    void NewTimelineShow(bool on) { if (g_newTimeWin) g_newTimeWin->IsOpen = on; }
    std::atomic<float> g_nlX{ 960.f }, g_nlY{ 1000.f }, g_nlW{ 1920.f }, g_nlH{ 1080.f };
    std::atomic<bool> g_nlPress{ false }, g_nlHeld{ false };
    bool g_nlDrag = false;
    bool NlInBand(float y) { return y >= g_nlH.load() - 100.f; }
    void __stdcall RenderNewTimeline() {
        using namespace ImGuiMCP;
        if (!g_newTimeWin) return;
        g_newTimeWin->BlockUserInput = false;
        auto io = GetIO(); if (!io || !g_play.load()) return;
        auto dl = GetForegroundDrawList(); if (!dl) return;
        const float W = io->DisplaySize.x, H = io->DisplaySize.y; g_nlW = W; g_nlH = H;
        float cx = std::clamp(g_nlX.load(), 0.f, W), cy = std::clamp(g_nlY.load(), 0.f, H);
        const double len = Duration(); const double pos = g_pos.load();
        const float bx0 = W * 0.06f, bx1 = W * 0.94f, ty = H - 82.f, th = 12.f;
        const float frac = len > 0 ? (float)std::clamp(pos / len, 0.0, 1.0) : 0.f;
        ImDrawListManager::AddRectFilled(dl, ImVec2(0.f, H - 100.f), ImVec2(W, H), IM_COL32(8, 8, 12, 175), 0.f, 0);
        ImDrawListManager::AddRectFilled(dl, ImVec2(bx0, ty), ImVec2(bx1, ty + th), IM_COL32(70, 72, 84, 255), 5.f, 0);
        ImDrawListManager::AddRectFilled(dl, ImVec2(bx0, ty), ImVec2(bx0 + (bx1 - bx0) * frac, ty + th), IM_COL32(90, 170, 235, 255), 5.f, 0);
        ImDrawListManager::AddCircleFilled(dl, ImVec2(bx0 + (bx1 - bx0) * frac, ty + th * 0.5f), 9.f, IM_COL32(240, 240, 245, 255), 16);
        for (float m : g_marks) if (len > 0) { const float mx = bx0 + (bx1 - bx0) * (float)std::clamp(m / len, 0.0, 1.0); ImDrawListManager::AddRectFilled(dl, ImVec2(mx - 1.f, ty - 5.f), ImVec2(mx + 1.f, ty + th + 5.f), IM_COL32(240, 190, 60, 255), 0.f, 0); }
        char tb[96]; std::snprintf(tb, sizeof tb, "%s   %.1f / %.1f s   %.2fx", g_paused.load() ? "PAUSED" : "PLAYING", pos, len, g_speed);
        ImDrawListManager::AddText(dl, ImVec2(bx0, ty - 24.f), IM_COL32(235, 235, 240, 255), tb);
        struct Btn { const char* t; int act; };
        const Btn btns[] = { { g_paused.load() ? "Resume" : "Pause", 0 }, { "-5 s", 1 }, { "+5 s", 2 }, { "0.5x", 3 }, { "1x", 4 }, { "2x", 5 }, { "Stop", 6 } };
        const float bw = 70.f, bh = 28.f, by = H - 50.f; float bx = bx0;
        const bool press = g_nlPress.exchange(false);
        const bool held = g_nlHeld.load();
        if (press && cy >= ty - 10.f && cy <= ty + th + 10.f && cx >= bx0 - 10.f && cx <= bx1 + 10.f) g_nlDrag = true;
        if (!held) g_nlDrag = false;
        if (g_nlDrag && len > 0) g_pos = (double)std::clamp((cx - bx0) / (bx1 - bx0), 0.f, 1.f) * len;
        for (const auto& b : btns) {
            const bool over = cx >= bx && cx <= bx + bw && cy >= by && cy <= by + bh;
            ImDrawListManager::AddRectFilled(dl, ImVec2(bx, by), ImVec2(bx + bw, by + bh), over ? IM_COL32(95, 120, 160, 255) : IM_COL32(52, 56, 70, 255), 5.f, 0);
            const ImVec2 ts = CalcTextSize(b.t);
            ImDrawListManager::AddText(dl, ImVec2(bx + (bw - ts.x) * 0.5f, by + (bh - ts.y) * 0.5f), IM_COL32(240, 240, 245, 255), b.t);
            if (press && over) {
                switch (b.act) {
                case 0: g_paused = !g_paused.load(); break;
                case 1: g_pos = std::max(0.0, g_pos.load() - 5.0); break;
                case 2: g_pos = std::min(len, g_pos.load() + 5.0); break;
                case 3: g_speed = 0.5f; break;
                case 4: g_speed = 1.f; break;
                case 5: g_speed = 2.f; break;
                case 6: SKSE::GetTaskInterface()->AddTask([] { Stop(); }); break;
                }
            }
            bx += bw + 8.f;
        }
        ImDrawListManager::AddText(dl, ImVec2(bx + 12.f, by + 6.f), IM_COL32(170, 175, 190, 255), "Move the mouse onto this bar to use it. Hold Shift to steer the free camera.");
        ImDrawListManager::AddTriangleFilled(dl, ImVec2(cx, cy), ImVec2(cx + 13.f, cy + 9.f), ImVec2(cx + 4.f, cy + 14.f), IM_COL32(255, 255, 255, 255));
    }
    bool __stdcall OnRadialKey(RE::InputEvent* ev) {
        for (auto e = ev; e; e = e->next) {
            if (e->eventType == RE::INPUT_EVENT_TYPE::kMouseMove) {
                auto m = static_cast<RE::MouseMoveEvent*>(e);
                if (g_play.load() && g_camMode == CM_FREE) { g_mdx += m->mouseInputX; g_mdy += m->mouseInputY; g_mouseSeen++; }
                if (g_newTimeWin && g_newTimeWin->IsOpen.load() && g_play.load() && !(GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
                    g_nlX = std::clamp(g_nlX.load() + (float)m->mouseInputX, 0.f, g_nlW.load()); g_nlY = std::clamp(g_nlY.load() + (float)m->mouseInputY, 0.f, g_nlH.load());
                }
                continue;
            }
            if (e->eventType != RE::INPUT_EVENT_TYPE::kButton) continue;
            auto b = e->AsButtonEvent();
            if (b && b->GetDevice() == RE::INPUT_DEVICE::kMouse && b->GetIDCode() == 0 && g_newTimeWin && g_newTimeWin->IsOpen.load() && g_play.load() && !(GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
                if (b->IsDown() && NlInBand(g_nlY.load())) { g_nlPress = true; g_nlHeld = true; return true; }
                if (b->IsUp() && g_nlHeld.exchange(false)) return true;
            }
            if (b && b->GetDevice() == RE::INPUT_DEVICE::kMouse && b->IsDown() && g_play.load() && g_camMode == CM_FREE && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {   // Shift + wheel = fly speed
                const auto id = b->GetIDCode();
                if (id == 8) g_flySpeed = std::min(8000.f, g_flySpeed * 1.25f);
                else if (id == 9) g_flySpeed = std::max(20.f, g_flySpeed / 1.25f);
                continue;
            }
            if (!b || b->GetDevice() != RE::INPUT_DEVICE::kKeyboard || !b->IsDown()) continue;
            if (b->GetIDCode() == 19 && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {   // Shift+R
                if (g_radialWin) { g_radCat = -1; g_radialWin->IsOpen = !g_radialWin->IsOpen.load(); }
                return true;
            }
        }
        return false;
    }

    // ---- menu (split into pages so nothing is cut off)
    void Tip(const char* t) { using namespace ImGuiMCP; if (IsItemHovered()) SetTooltip("%s", t); }
    void __stdcall RenderPagePlayback() {
        using namespace ImGuiMCP;
        Text("Director Mode: Editor 0.30.0");
        TextWrapped("Recordings folder: %s", RecDir().string().c_str());
        if (Button("Rescan")) Rescan();
        if (g_recs.empty()) TextWrapped("No .dmz or .jsonl recordings found yet.");
        else {
            auto label = [](const std::string& f) { return f.empty() ? std::string("(top level)") : f; };
            Text("Folder:"); SameLine();
            if (BeginCombo("##folder", label(g_folders[g_folderSel]).c_str())) {
                for (int i = 0; i < (int)g_folders.size(); i++)
                    if (Selectable(label(g_folders[i]).c_str(), g_folderSel == i)) { g_folderSel = i; ShowFolder(); }
                EndCombo();
            }
            Text("%d recording file(s) in this folder", (int)g_shown.size());
            for (int k = 0; k < (int)g_shown.size(); k++)
                if (RadioButton(g_recs[g_shown[k]].name.c_str(), g_sel == k)) g_sel = k;
            if (!g_shown.empty() && !g_loading && Button("Load selected")) {
                auto& r = g_recs[g_shown[g_sel]]; auto p = RecDir() / r.folder / r.name;
                std::thread([p] { LoadFile(p); }).detach();
            }
        }
        if (g_loading) Text("Loading...");
        { std::lock_guard<std::mutex> lk(g_mx); TextWrapped("%s", g_status.c_str()); }
        Separator();
        double len = 0; { std::lock_guard<std::mutex> lk(g_mx); if (g_cam.size() > 1) len = (g_cam.back().t - g_cam.front().t) / 1000.0; }
        Place p; { std::lock_guard<std::mutex> lk(g_mx); p = g_place; }
        if (p.valid) TextWrapped("Recorded in: %s%s%s", p.interior ? p.cellName.c_str() : p.wsName.c_str(), p.interior ? "" : " / ", p.interior ? "" : p.cellName.c_str());
        else if (len > 0) TextWrapped("WARNING: this recording has no place information, so Play cannot travel anywhere. Record again with Recorder build 20 or newer.");
        { std::lock_guard<std::mutex> lk(g_mx); if (g_places.size() > 1) TextWrapped("Zone changes in this recording: %d (the Editor takes you through them during playback)", (int)g_places.size() - 1); }
        bool a = g_auto.load(); if (Checkbox("Auto-travel", &a)) g_auto = a; Tip("Go to the recorded place on Play and return to where you started when done.");
        if (len > 0) {
            if (g_busy.load()) Text("Working...");
            else if (!g_play) { if (Button("Play from camera")) Start(); }
            else {
                if (Button(g_paused ? "Resume" : "Pause")) g_paused = !g_paused.load();
                SameLine(); if (Button("Stop / release camera")) Stop();
            }
            float t = (float)g_pos.load(); if (SliderFloat("Time (s)", &t, 0.f, (float)len)) g_pos = t;
            SliderFloat("Speed", &g_speed, 0.1f, 4.0f);
            bool cl = g_camLight.load(); if (Checkbox("Light on the camera", &cl)) g_camLight = cl;
            Tip("A plain light that follows the camera so dark scenes can be filmed. It is removed when playback ends.");
            SameLine(); if (Button("Next light")) g_lightPick = g_lightPick.load() + 1;
            Tip("Try the next candidate light if this one is too weak, too strong or the wrong colour. The log shows which one is used.");
            if (Button("New timeline on / off")) NewTimelineShow(!(g_newTimeWin && g_newTimeWin->IsOpen.load()));
            Tip("The new timeline is a bar at the bottom of the screen. It opens by itself when playback starts and never pauses the game.");
            SameLine(); if (Button("Old timeline window")) { if (g_timeWin) g_timeWin->IsOpen = true; }
            Tip("The earlier timeline window. It pauses the world while open, so it is kept only for comparison.");
        }
        std::string n; { std::lock_guard<std::mutex> lk(g_mx); n = g_note; }
        if (!n.empty()) TextWrapped("%s", n.c_str());
        if (g_busy.load() && Button("Cancel travel")) g_cancel = true;
    }
    void __stdcall RenderPageActors() {
        using namespace ImGuiMCP;
        bool su = g_useStandIn.load(); if (Checkbox("Stand-in for your character", &su)) g_useStandIn = su; Tip("Show a copy of your character that follows the recorded path.");
        bool pk = g_parkPlayer.load(); if (Checkbox("Park real character", &pk)) g_parkPlayer = pk; Tip("Move your real character out of sight during playback and put her back afterwards.");
        bool fz = g_freezeNpcs.load(); if (Checkbox("Freeze NPCs nearby", &fz)) g_freezeNpcs = fz; Tip("Switch the AI of NPCs around you off during playback and back on afterwards.");
        bool uc = g_useCrowd.load(); if (Checkbox("Other actors as stand-ins", &uc)) g_useCrowd = uc; Tip("Bring back stand-ins for the recorded NPCs near the action. The real ones are hidden meanwhile.");
        bool dr = g_dress.load(); if (Checkbox("Dress stand-ins from recording", &dr)) g_dress = dr; Tip("Equip the gear that was recorded. Footwear is equipped last so heel fixes work.");
        int cm = g_crowdMax.load(); if (SliderInt("Most stand-ins (0 = all)", &cm, 0, 200)) g_crowdMax = cm;
        { std::lock_guard<std::mutex> lk(g_mx); int na = 0; for (auto& kv : g_actors) if (!kv.second.pc) na++; Text("Other recorded actors: %d", na); }
        Separator();
        if (fs::exists(FrozenFile()) && !g_play.load() && !g_busy.load()) {
            TextWrapped("Some NPCs may still be frozen from an earlier run.");
            if (Button("Restore NPCs")) { SKSE::GetTaskInterface()->AddTask([] { RestoreNpcs(); RestoreNpcsFromFile(); }); }
        }
        if (!g_play.load() && !g_busy.load()) {
            if (Button("Clean up NPC copies")) SKSE::GetTaskInterface()->AddTask([] { const int n = CleanupNpcCopies("button", false); RE::DebugNotification(std::format("Director Editor: removed {} NPC copies", n).c_str()); });
            Tip("Remove leftover duplicates of NPCs (AI off).");
            if (Button("Clean up NPC copies (wide)")) SKSE::GetTaskInterface()->AddTask([] { const int n = CleanupNpcCopies("button, wide", true); RE::DebugNotification(std::format("Director Editor: removed {} NPC copies (wide)", n).c_str()); });
            Tip("Remove any runtime copy of a loaded NPC.");
            if (Button("Clean up copies of my character")) SKSE::GetTaskInterface()->AddTask([] { const int n = CleanupLeftovers("button"); RE::DebugNotification(std::format("Director Editor: removed {} copies", n).c_str()); });
            Tip("Remove duplicate copies of your character around here.");
        }
        if (g_saved.valid) {
            Separator();
            TextWrapped("Saved starting place: %s (%.0f, %.0f, %.0f)", (g_saved.interior ? g_saved.cellEd : g_saved.wsEd).c_str(), g_saved.x, g_saved.y, g_saved.z);
            if (!g_play.load() && !g_busy.load()) {
                if (Button("Return to saved start")) { g_origin = g_saved; g_traveled = true; ReturnHome(); }
                SameLine(); if (Button("Forget saved start")) ClearStart();
            }
        }
    }
    void __stdcall RenderPageAlign() {
        using namespace ImGuiMCP;
        bool on = g_contactOn.load();
        if (Checkbox("Auto-align everyone", &on)) g_contactOn = on;
        Tip("One switch. Applies the recorded scale and puts every actor on the surface under them. Partners are no longer moved sideways (SexLab placed them already); the distance from penis tip to mouth / vagina / anus path is only written to the log.");
        TextWrapped("How it works: the recorded size of each actor is applied, then every actor is checked against the surface under them (floor, bed, ground). Your character is always brought onto the surface. If three or more people share the same small offset, that is treated as a measurement offset and removed; only differences are corrected, in small steps. Creatures are not measured.");
        TextWrapped("The log (Editor log, lines starting 'Contact:' and 'Canal:') shows what was measured and moved.");
    }
    void __stdcall RenderPageFaces() {
        using namespace ImGuiMCP;
        bool pf = g_playFace.load(); if (Checkbox("Play faces and lips", &pf)) g_playFace = pf; Tip("Play back the recorded face from the recording.");
        bool fg0 = g_faceG[0].load(), fg1 = g_faceG[1].load(), fg2 = g_faceG[2].load(), fg3 = g_faceG[3].load();
        if (Checkbox("Expressions", &fg0)) g_faceG[0] = fg0;
        if (Checkbox("Modifiers (eyes, brows)", &fg1)) g_faceG[1] = fg1;
        if (Checkbox("Phonemes (lip shapes)", &fg2)) g_faceG[2] = fg2;
        if (Checkbox("Custom (other mods)", &fg3)) g_faceG[3] = fg3;
        Separator();
        bool pb = g_poseBones.load(); if (Checkbox("Move bones from recording", &pb)) g_poseBones = pb; Tip("Experimental. Poses the stand-in's skeleton from the recorded bone rotations.");
        bool ph = g_physBones.load(); if (Checkbox("Copy genital / mouth / soft bones", &ph)) g_physBones = ph; Tip("Copies position and scale of genital, mouth and soft-body bones so recorded penetration and BJ physics shapes show.");
        bool fb = g_fullBones.load(); if (Checkbox("Copy all bone positions and scale", &fb)) g_fullBones = fb; Tip("Can stretch bodies. Off means rotations only (plus the bones above).");
    }
    void __stdcall RenderPageDebug() {
        using namespace ImGuiMCP;
        { std::lock_guard<std::mutex> lk(g_mx); Text("Player track: %d samples, %d bones", (int)g_track.size(), (int)g_trackBones.size()); }
        TextWrapped("Logs are in Documents\\My Games\\Skyrim Special Edition\\SKSE\\DirectorMode_Editor\\DirectorMode_Editor.log");
        TextWrapped("Camera playback is the first test: it shows whether the game accepts the recorded camera path.");
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    Log("Director Mode: Editor 0.30.0 loaded");
    {
        std::error_code oec;
        if (fs::exists("Data\\SKSE\\Plugins\\DirectorEditor.dll", oec))
            Log("WARNING: the old DirectorEditor.dll is still installed next to DirectorMode_Editor.dll: delete DirectorEditor.dll");
    }
    SKSE::GetMessagingInterface()->RegisterListener([](SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kPostLoadGame || msg->type == SKSE::MessagingInterface::kNewGame) {
            std::thread([] {   // wait for the world to settle, then remove copies a save may have kept
                std::this_thread::sleep_for(std::chrono::seconds(4));
                OnGame([] { RecoverParked(); CleanupLeftovers("save loaded"); return true; });
            }).detach();
        }
        if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
            EvSet("DirectorMode_PlaybackActive", false);
            { std::error_code ec; fs::create_directories(EdDir(), ec); std::ofstream vf(EdDir() / "version.txt", std::ios::trunc); vf << "0.30.0\n"; }
            Rescan();
            LoadStart();
            if (SKSEMenuFramework::IsInstalled()) {
                SKSEMenuFramework::SetSection("Director Mode: Editor");
                SKSEMenuFramework::AddSectionItem("Playback", RenderPagePlayback);
                SKSEMenuFramework::AddSectionItem("Actors and gear", RenderPageActors);
                SKSEMenuFramework::AddSectionItem("Alignment", RenderPageAlign);
                SKSEMenuFramework::AddSectionItem("Faces and bones", RenderPageFaces);
                SKSEMenuFramework::AddSectionItem("Debug", RenderPageDebug);
                g_radialWin = SKSEMenuFramework::AddWindow(RenderRadial, true);
                g_newTimeWin = SKSEMenuFramework::AddWindow(RenderNewTimeline, false);
                g_timeWin = SKSEMenuFramework::AddWindow(RenderTimeline, true);   // blocking window = the mouse cursor is shown; game pausing is switched off separately (see RenderTimeline)
                SKSEMenuFramework::AddInputEvent(OnRadialKey);
                EvSet("DirectorMode_RadialOwner", true);
                Log("Radial menu (Shift+R) and timeline window registered");
            }
        }
    });
    return true;
}

// build trigger
