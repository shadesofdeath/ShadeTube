// autoeq_test: checks for app/AutoEq (Kulaklık düzeltmesi in Ayarlar > Ses).
//
//   index : results/INDEX.md lines (models with parentheses / brackets / "&", sources with and without a rig, the form
//           from the folder), lines that are not entries, the profile / page URLs
//   search: every word must match, case / accent folded; names starting with the query first; a model's sources stay
//           together in AutoEq's order
//   store : per-device profiles in autoeq.json (set, replace, enable, remove, what the engine gets), persistence, a
//           damaged file kept as autoeq.json.bad
//   live  : (`autoeq_test live`) the real index from GitHub (size, a known model's sources) and its HD 600 profile
//
// Temporary files go to a per-process folder next to the exe (removed at the end).
#include "app/AutoEq.h"

#include "../common/TestPlatform.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace st;
using namespace st::app;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

// Lines as they appear in AutoEq's results/INDEX.md (copied from it), plus a few that must be ignored.
static const char* kIndex =
    "# Index\n"
    "This is a list of all equalization profiles. Target is in parentheses if there are results with multiple targets\n"
    "from the same source.\n"
    "\n"
    "- [1MORE Aero (ANC Off)](./HypetheSonics/GRAS%20RA0045%20in-ear/1MORE%20Aero%20(ANC%20Off)) by HypetheSonics on GRAS RA0045\r\n"
    "- [1MORE ComfoBuds Mini](./DHRME/in-ear/1MORE%20ComfoBuds%20Mini) by DHRME\n"
    "- [Sennheiser HD 600](./oratory1990/over-ear/Sennheiser%20HD%20600) by oratory1990\n"
    "- [Sennheiser HD 600](./crinacle/GRAS%2043AG-7%20over-ear/Sennheiser%20HD%20600) by crinacle on GRAS 43AG-7\n"
    "- [Sennheiser HD 600](./Rtings/Bruel%20&%20Kjaer%205128%20over-ear/Sennheiser%20HD%20600) by Rtings on Bruel & Kjaer 5128\n"
    "- [Sennheiser HD 650](./oratory1990/over-ear/Sennheiser%20HD%20650) by oratory1990\n"
    "- [Apple AirPods Pro 2 [USB-C]](./crinacle/711%20in-ear/Apple%20AirPods%20Pro%202%20[USB-C]) by crinacle on 711\n"
    "- [Beyerdynamic DT 770 PRO 80 Ohm](./oratory1990/over-ear/Beyerdynamic%20DT%20770%20PRO%2080%20Ohm) by oratory1990 (Harman over-ear 2018)\n"
    "- [Sony WH-1000XM4](./oratory1990/over-ear/Sony%20WH-1000XM4) by oratory1990\n"
    "- [Kulaklık Ünlü](./Someone/earbud/Kulakl%C4%B1k%20%C3%9Cnl%C3%BC) by Someone\n"
    "- [Broken line without a link] by nobody\n"
    "- [Escape](./../../etc/passwd) by attacker\n"
    "* [Not a list item](./x/in-ear/y) by z\n";

static void testIndex() {
    std::printf("index\n");
    const auto idx = autoeq::parseIndex(kIndex);
    std::printf("        %zu entries\n", idx.size());
    CHECK(idx.size() == 10);
    if (idx.size() < 10) return;
    CHECK(idx[0].model == "1MORE Aero (ANC Off)");
    CHECK(idx[0].path == "HypetheSonics/GRAS%20RA0045%20in-ear/1MORE%20Aero%20(ANC%20Off)");
    CHECK(idx[0].source == "HypetheSonics" && idx[0].rig == "GRAS RA0045" && idx[0].form == "in-ear");
    CHECK(idx[1].source == "DHRME" && idx[1].rig.empty() && idx[1].form == "in-ear");
    CHECK(idx[2].model == "Sennheiser HD 600" && idx[2].source == "oratory1990" && idx[2].form == "over-ear");
    CHECK(idx[4].rig == "Bruel & Kjaer 5128" && idx[4].form == "over-ear");
    CHECK(idx[6].model == "Apple AirPods Pro 2 [USB-C]");
    CHECK(idx[7].source == "oratory1990 (Harman over-ear 2018)");
    CHECK(idx[9].model == "Kulaklık Ünlü" && idx[9].form == "earbud");
    // URLs: the folder as the index has it, the file named after its last segment.
    CHECK(autoeq::profileUrl(idx[2]) ==
          "https://raw.githubusercontent.com/jaakkopasanen/AutoEq/master/results/oratory1990/over-ear/Sennheiser%20HD%20600/"
          "Sennheiser%20HD%20600%20ParametricEQ.txt");
    CHECK(autoeq::profileUrl(idx[0]).ends_with("/1MORE%20Aero%20(ANC%20Off)/1MORE%20Aero%20(ANC%20Off)%20ParametricEQ.txt"));
    CHECK(autoeq::pageUrl(idx[3]) == "https://github.com/jaakkopasanen/AutoEq/tree/master/results/crinacle/GRAS%2043AG-7%20over-ear/Sennheiser%20HD%20600");
    CHECK(autoeq::describeSource(idx[3]) == "crinacle \xC2\xB7 GRAS 43AG-7");
    CHECK(autoeq::describeSource(idx[2]) == "oratory1990");
    CHECK(autoeq::parseIndex("").empty());
    CHECK(autoeq::parseIndex("<html>404</html>").empty());
}

static void testSearch() {
    std::printf("search\n");
    const auto idx = autoeq::parseIndex(kIndex);
    auto names = [&](const std::vector<size_t>& hits) {
        std::string s;
        for (size_t i : hits) s += idx[i].model + " / " + idx[i].source + "; ";
        return s;
    };
    auto hd = autoeq::search(idx, "hd 6");
    std::printf("        \"hd 6\": %s\n", names(hd).c_str());
    CHECK(hd.size() == 4);
    CHECK(hd.size() == 4 && hd[0] == 2 && hd[1] == 3 && hd[2] == 4 && hd[3] == 5);   // HD 600's sources in order, then 650
    auto sen = autoeq::search(idx, "SENNHEISER 650");
    CHECK(sen.size() == 1 && idx[sen[0]].model == "Sennheiser HD 650");
    // Names starting with the query come first, then a word starting with it, then the rest.
    auto pro = autoeq::search(idx, "pro");
    std::printf("        \"pro\": %s\n", names(pro).c_str());
    CHECK(pro.size() == 2 && idx[pro[0]].model.starts_with("Apple") && idx[pro[1]].model.starts_with("Beyerdynamic"));
    auto wh = autoeq::search(idx, "wh-1000");
    CHECK(wh.size() == 1 && idx[wh[0]].model == "Sony WH-1000XM4");
    auto tr = autoeq::search(idx, "kulaklik unlu");   // accents folded
    CHECK(tr.size() == 1 && idx[tr[0]].model == "Kulaklık Ünlü");
    CHECK(autoeq::search(idx, "").empty());
    CHECK(autoeq::search(idx, "   ").empty());
    CHECK(autoeq::search(idx, "nothing like this").empty());
    CHECK(autoeq::search(idx, "e", 3).size() == 3);
}

static void testStore() {
    std::printf("store\n");
    const fs::path file = g_dir / "autoeq.json";
    autoeq::setStoreFile(file);
    CHECK(autoeq::profiles().empty());
    static int notified = 0;   // static: the listener stays registered after this function returns
    autoeq::onChanged([] { ++notified; });
    autoeq::DeviceProfile p;
    p.deviceId = L"{0.0.0.00000000}.{aaaa}";
    p.deviceName = "Kulaklık (USB)";
    p.name = "Sennheiser HD 600";
    p.source = "oratory1990";
    p.path = "oratory1990/over-ear/Sennheiser%20HD%20600";
    p.profile.enabled = true;
    p.profile.preampDb = -6.3f;
    p.profile.filters = {{audio::PeqType::LowShelf, 105, 6.5f, 0.7f}, {audio::PeqType::Peaking, 125, -2.7f, 0.55f},
                         {audio::PeqType::HighShelf, 10000, -3.1f, 0.7f}};
    autoeq::setProfile(p);
    CHECK(notified == 1);
    autoeq::DeviceProfile q;
    q.deviceId = L"{0.0.0.00000000}.{bbbb}";
    q.deviceName = "Speakers";
    q.name = "room.txt";
    q.profile.enabled = true;
    q.profile.filters = {{audio::PeqType::HighPass, 40, 0, 0.5f}};
    autoeq::setProfile(q);
    CHECK(autoeq::profiles().size() == 2);
    CHECK(autoeq::profileFor(L"{0.0.0.00000000}.{bbbb}") && autoeq::profileFor(L"{0.0.0.00000000}.{bbbb}")->fromFile());
    CHECK(autoeq::profileFor(L"") == nullptr && autoeq::profileFor(L"nope") == nullptr);
    autoeq::setEnabled(q.deviceId, false);
    CHECK(notified == 3);
    auto engine = autoeq::engineProfiles();
    CHECK(engine.size() == 1 && engine.count(p.deviceId) == 1 && engine[p.deviceId].filters.size() == 3);
    // Persisted: read back from the file.
    autoeq::setStoreFile(file);
    CHECK(autoeq::profiles().size() == 2);
    const auto* back = autoeq::profileFor(p.deviceId);
    CHECK(back && back->name == p.name && back->deviceName == p.deviceName && back->source == "oratory1990" && !back->fromFile());
    CHECK(back && back->profile.enabled && std::fabs(back->profile.preampDb + 6.3f) < 1e-4f && back->profile.filters.size() == 3);
    CHECK(back && back->profile.filters[0] == p.profile.filters[0] && back->profile.filters[2].type == audio::PeqType::HighShelf);
    const auto* backQ = autoeq::profileFor(q.deviceId);
    CHECK(backQ && !backQ->profile.enabled && backQ->profile.filters[0].type == audio::PeqType::HighPass);
    // Replace, remove.
    p.name = "Sennheiser HD 650";
    autoeq::setProfile(p);
    CHECK(autoeq::profiles().size() == 2 && autoeq::profileFor(p.deviceId)->name == "Sennheiser HD 650");
    autoeq::removeProfile(q.deviceId);
    CHECK(autoeq::profiles().size() == 1);
    autoeq::removeProfile(q.deviceId);   // nothing to remove: no change
    const auto rev = autoeq::revision();
    autoeq::setEnabled(p.deviceId, true);   // already on: no change
    CHECK(autoeq::revision() == rev);
    // A profile without filters is not stored.
    autoeq::DeviceProfile empty;
    empty.deviceId = L"x";
    autoeq::setProfile(empty);
    CHECK(autoeq::profileFor(L"x") == nullptr);
    // A damaged file: what can be read is kept, the file is set aside.
    {
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f << R"({"version":1,"devices":[{"id":"good","name":"A","filters":[["PK",1000,3,1],["??",1,2,3],["PK","x",1,1]]},)"
             R"({"id":"","filters":[]}, 7, {"id":"nofilters","filters":[]}]})";
    }
    autoeq::setStoreFile(file);
    CHECK(autoeq::profiles().size() == 1 && autoeq::profileFor(L"good") && autoeq::profileFor(L"good")->profile.filters.size() == 1);
    CHECK(fs::exists(g_dir / "autoeq.json.bad"));
    {
        std::ofstream f(file, std::ios::binary | std::ios::trunc);
        f << "not json at all";
    }
    autoeq::setStoreFile(file);
    CHECK(autoeq::profiles().empty());
}

static void testLive() {
    std::printf("live\n");
    try {
        const auto idx = autoeq::loadIndex({});
        std::printf("        index: %zu entries\n", idx->size());
        CHECK(idx->size() > 5000);
        const auto hits = autoeq::search(*idx, "Sennheiser HD 600");
        CHECK(!hits.empty());
        if (hits.empty()) return;
        for (size_t i = 0; i < hits.size() && i < 10; ++i)
            std::printf("        %s / %s\n", (*idx)[hits[i]].model.c_str(), autoeq::describeSource((*idx)[hits[i]]).c_str());
        const auto& e = (*idx)[hits[0]];
        CHECK(e.model == "Sennheiser HD 600" && e.source == "oratory1990");
        const auto p = autoeq::fetchProfile(e, {});
        std::printf("        profile: preamp %.1f dB, %zu filters\n", p.preampDb, p.filters.size());
        CHECK(p.filters.size() >= 5 && p.preampDb < 0);
        const auto again = autoeq::fetchProfile(e, {});   // from the cache now
        CHECK(again == p);
        const auto idx2 = autoeq::loadIndex({});           // fresh cached copy
        CHECK(idx2->size() == idx->size());
    } catch (const std::exception& ex) {
        std::printf("  FAIL live: %s\n", ex.what());
        ++g_failures;
    }
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_dir = fs::path(exe).parent_path() / ("autoeq_test_tmp_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", g_dir.wstring().c_str());
    const bool live = argc > 1 && std::string(argv[1]) == "live";

    testIndex();
    testSearch();
    testStore();
    if (live) testLive();

    fs::remove_all(g_dir, ec);
    std::printf(g_failures ? "%d FAILURE(S)\n" : "all autoeq checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
