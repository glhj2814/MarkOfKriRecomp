// Mark of Kri launcher: self-test of the disc check, the mod list and the update check.
// Everything here uses small made-up files; no game data and no network.
#include "launcher_look.h"
#include "launcher_core.h"
#include "launcher_disc.h"
#include "launcher_mods.h"
#include "launcher_apply.h"
#include "launcher_update.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mokl
{
namespace
{
std::string readRaw(const fs::path &p)
{
    std::ifstream i(p, std::ios::binary);
    std::stringstream ss;
    ss << i.rdbuf();
    return ss.str();
}
void writeRaw(const fs::path &p, const std::string &s)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << s;
}

void put32(std::string &s, size_t at, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        s[at + i] = static_cast<char>(v >> (8 * i));
}
// A tiny ISO 9660 image: volume descriptor at sector 16, root directory at 18, one file at 19.
std::string makeIso(const std::string &fileName, const std::string &content)
{
    std::string iso(24 * 2048, '\0');
    const size_t pvd = 16 * 2048, dir = 18 * 2048, data = 19 * 2048;
    std::memcpy(&iso[pvd], "\x01" "CD001\x01", 7);
    put32(iso, pvd + 80, 24); // volume size in sectors
    put32(iso, pvd + 156 + 2, 18);
    put32(iso, pvd + 156 + 10, 2048);
    const std::string name = fileName + ";1";
    const size_t length = 33 + name.size() + (name.size() % 2 ? 0 : 1);
    iso[dir] = static_cast<char>(length);
    put32(iso, dir + 2, 19);
    put32(iso, dir + 10, static_cast<uint32_t>(content.size()));
    iso[dir + 32] = static_cast<char>(name.size());
    std::memcpy(&iso[dir + 33], name.data(), name.size());
    std::memcpy(&iso[data], content.data(), content.size());
    return iso;
}

const char *kSampleReleases = R"json([
  {"url":"https://api.github.com/x/1","html_url":"https://github.com/glhj2814/MarkOfKriRecomp/releases/tag/v0.3.0",
   "tag_name":"v0.3.0","name":"Draft","draft":true,"prerelease":false,"body":"not published"},
  {"html_url":"https://github.com/glhj2814/MarkOfKriRecomp/releases/tag/v0.2.0-alpha","tag_name":"v0.2.0-alpha",
   "name":"Second \"alpha\"","draft":false,"prerelease":true,"author":{"login":"a","ids":[1,2,{"x":null}]},
   "assets":[{"name":"MarkOfKri_Setup_0.2.0-alpha.exe","size":75853926,"uploader":{"login":"a"},"digest":"sha256:b17f56338dfa6584ecc091f0a22683def5cbf771d91681192ae82cc2765586ac",
   "browser_download_url":"https://github.com/glhj2814/MarkOfKriRecomp/releases/download/v0.2.0-alpha/MarkOfKri_Setup_0.2.0-alpha.exe"},{"name":"notes.txt","size":12,"digest":null}],"body":"![Header](https://github.com/x/h.svg)\r\n\r\nLine one\r\nLine two \u00e9 \ud83c\udfae"},
  {"html_url":"https://github.com/glhj2814/MarkOfKriRecomp/releases/tag/v0.1.0","tag_name":"v0.1.0","name":null,
   "draft":false,"prerelease":false,"body":null},
  {"tag_name":"nightly","draft":false,"prerelease":false}
])json";
} // namespace

int runFeatureSelfTest(const fs::path &dir, std::string &log)
{
    int failures = 0;
    auto check = [&](bool ok, const std::string &what) {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    // ---- hashes ----
    check(sha256Hex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256 of 'abc'");
    check(sha256Hex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256 of nothing");
    check(markOfKriDisc().elfName == "SCUS_971.40" && markOfKriDisc().elfSha256.size() == 64 &&
              markOfKriDisc().isoSha256.size() == 64,
          "expected Mark of Kri values present");

    // ---- disc check and extraction ----
    {
        const std::string elf = "\x7f" "ELF made-up test program";
        const std::string good = makeIso("GAME_000.01", elf);
        const DiscExpect expect = {"GAME_000.01", "", ""};
        DiscExpect e;
        e.elfName = "SCUS_971.40";
        e.elfSha256 = sha256Hex(elf.data(), elf.size());
        const std::string image = makeIso(e.elfName, elf);
        e.isoSha256 = sha256Hex(image.data(), image.size());
        const fs::path iso = dir / "disc" / "test.iso";
        const fs::path target = dir / "gamedir" / "original" / "SCUS_971.40";
        auto run = [&](const std::string &bytes, const DiscExpect &x) {
            writeRaw(iso, bytes);
            DiscProgress p;
            return setUpFromDisc(iso, target, x, p);
        };

        DiscResult r = run(image, e);
        check(r.status == DiscStatus::Ok && r.usable(), "good image accepted");
        check(readRaw(target) == elf, "executable extracted byte for byte");

        writeRaw(target, "something else");
        r = run(image, e);
        check(r.status == DiscStatus::Ok && readRaw(target) == elf && readRaw(target.string() + ".bak") == "something else",
              "different existing executable replaced, old one kept as .bak");

        std::string changed = image;
        changed[22 * 2048] = 'x';
        fs::remove(target, ec);
        r = run(changed, e);
        check(r.status == DiscStatus::OtherImage && r.usable() && fs::exists(target),
              "right executable in another image: accepted with a warning");

        fs::remove(target, ec);
        r = run(makeIso("SLES_516.95", elf), e);
        check(r.status == DiscStatus::WrongRegion && r.message.find("SLES_516.95") != std::string::npos &&
                  r.message.find("SCUS-97140") != std::string::npos,
              "wrong region named in the error");
        check(run(makeIso("README.TXT", elf), e).status == DiscStatus::WrongRegion, "disc without a PS2 program rejected");
        std::string patched = image;
        patched[19 * 2048 + 3] = 'f';
        check(run(patched, e).status == DiscStatus::WrongExecutable, "patched or damaged executable rejected");
        check(run(image.substr(0, 20 * 2048), e).status == DiscStatus::Damaged, "truncated image reported as damaged");
        std::string badDir = image;
        badDir[18 * 2048] = 5; // impossible record length
        check(run(badDir, e).status == DiscStatus::Damaged, "damaged file list reported");
        check(run("not a disc", e).status == DiscStatus::NotIso, "non-ISO file rejected");
        check(!fs::exists(target), "rejected images write nothing");

        DiscProgress p;
        check(setUpFromDisc(dir / "none.iso", target, e, p).status == DiscStatus::Missing, "missing image reported");
        writeRaw(iso, image);
        DiscProgress cancelled;
        cancelled.cancel = true;
        check(setUpFromDisc(iso, target, e, cancelled).status == DiscStatus::Cancelled && !fs::exists(target),
              "cancel stops before writing");
        DiscJob job;
        job.start(iso, target, e);
        for (int i = 0; i < 1000 && !job.done(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        check(job.done() && job.fraction() == 1.0f && job.take().status == DiscStatus::Ok && !job.active(),
              "worker thread: progress reaches 100% and gives the result");

        LauncherConfig a;
        a.setDefaults(dir / "gamedir");
        a.elfPath = a.elfFile();
        const fs::path cfg = dir / "launcher.ini";
        check(a.save(cfg) && readRaw(cfg).find("elf_path=original") != std::string::npos,
              "usual executable path saved relative");
        LauncherConfig b;
        b.load(cfg, dir / "gamedir");
        check(b.elfFile() == a.elfFile() && b.elfArgument() == fs::path(kElfArgument) && !b.checkUpdates,
              "usual executable path: relative argument; update check off by default");
        b.elfPath = dir / "elsewhere" / "SCUS_971.40";
        b.checkUpdates = true;
        b.save(cfg);
        LauncherConfig c;
        c.load(cfg, dir / "gamedir");
        check(c.elfArgument() == b.elfPath && c.checkUpdates, "other executable path and update opt-in remembered");
        check(buildGameCommandLine(L"C:\\g\\r.exe", L"D:\\d.iso", L"E:\\x y\\SCUS_971.40") ==
                  L"\"C:\\g\\r.exe\" \"E:\\x y\\SCUS_971.40\" \"D:\\d.iso\"",
              "game command line with another executable path");

        // launcher.ini in a parent folder, as byog.py leaves it for a build in launcher/build/Release.
        const fs::path repo = dir / "repo", exeDir = repo / "launcher" / "build" / "Release";
        fs::remove_all(repo, ec);
        fs::create_directories(exeDir, ec);
        writeRaw(repo / "launcher" / "launcher.ini", "[other]\nprogram=x\n"); // not ours: passed over
        writeRaw(repo / "launcher.ini", "# Mark of Kri launcher settings\n"
                                        "runner_exe=out/build/ps2xRuntime/Release/ps2EntryRunner.exe\ngame_dir=.\n");
        check(findLauncherRoot(exeDir) == repo, "launcher.ini found in a parent folder");
        LauncherConfig d;
        d.load(findLauncherRoot(exeDir) / "launcher.ini", findLauncherRoot(exeDir));
        check(d.gameDir.lexically_normal() == (repo / ".").lexically_normal() &&
                  d.elfFile() == (repo / "original" / "SCUS_971.40").lexically_normal() &&
                  d.runnerExe == (repo / "out/build/ps2xRuntime/Release/ps2EntryRunner.exe").lexically_normal(),
              "its paths are taken from that folder");
        writeRaw(exeDir / "ps2EntryRunner.exe", "x");
        check(findLauncherRoot(exeDir) == exeDir, "with the game beside the launcher its own folder is used");
        fs::remove(exeDir / "ps2EntryRunner.exe", ec);
        writeRaw(exeDir / "launcher.ini", "keep_open=1\n");
        check(findLauncherRoot(exeDir) == exeDir, "the launcher's own launcher.ini comes first");
        fs::remove_all(repo, ec);
        // Nothing within reach: the folder itself (the test folder may lie in a set-up source folder).
        const fs::path bare = fs::path(dir.root_path()) / "mok launcher test, not there";
        check(findLauncherRoot(bare) == bare, "no launcher.ini anywhere: the launcher's own folder");
    }

    // ---- mods ----
    {
        const fs::path mods = dir / "mods";
        check(scanMods(mods).empty() && !fs::exists(mods), "no mods folder: empty list, nothing created");
        fs::create_directories(mods / fromUtf8("Textures \xC3\xBC"), ec);
        writeRaw(mods / "audio.ZIP", "x");
        writeRaw(mods / "b.pak", "x");
        writeRaw(mods / "readme.txt", "x");
        std::vector<ModEntry> m = scanMods(mods);
        check(m.size() == 3 && !m[0].enabled && !m[1].enabled && !m[2].enabled, "folders, .zip and .pak listed, all off");
        check(moveMod(m, 2, -1) && moveMod(m, 1, -1) && !moveMod(m, 0, -1) && !moveMod(m, 2, 1), "move up, not past the ends");
        m[0].enabled = true;
        const std::string first = m[0].name, second = m[1].name, third = m[2].name;
        check(saveMods(mods, m), "save mod list");
        std::vector<ModEntry> r = scanMods(mods);
        check(r.size() == 3 && r[0].name == first && r[1].name == second && r[2].name == third && r[0].enabled &&
                  !r[1].enabled,
              "order and enabled state reload");
        fs::remove_all(mods / fromUtf8(first), ec);
        writeRaw(mods / "new.zip", "x");
        r = scanMods(mods);
        check(r.size() == 4 && r[0].name == first && !r[0].present && r[0].enabled && r[3].name == "new.zip" && !r[3].enabled,
              "removed mod kept as missing, new mod added last and off");
        writeRaw(mods / "b.pak", "x"); // removed above
        writeRaw(mods / kModListFile, "junk\nmaybe|x\non|B.PAK\noff|b.pak\non|\n");
        r = scanMods(mods);
        check(!r.empty() && r[0].name == "b.pak" && r[0].enabled && r[0].present &&
                  std::count_if(r.begin(), r.end(), [](const ModEntry &x) { return x.name == "b.pak"; }) == 1,
              "bad and duplicate lines ignored, names match without case");
    }

    // ---- the game's look, read from the disc image ----
    {
        check(archiveNameHash("sprite/Logo0.at") == 0x5E93FED3u && archiveNameHash("SPRITE\\LOGO0.AT") == 0x5E93FED3u, "archive name hash");
        GameLetter ring{'A', 9, 9, std::vector<float>(81, 1.0f)}; // a square with a hole
        for (int y = 3; y < 6; ++y)
            for (int x = 3; x < 6; ++x)
                ring.cover[static_cast<size_t>(y) * 9 + x] = 0.0f;
        GameLetter cross{'X', 8, 8, std::vector<float>(64, 0.0f)}; // squares that touch at corners only
        for (int i = 0; i < 64; ++i)
            cross.cover[static_cast<size_t>(i)] = ((i / 16) + (i % 8) / 2) % 2 ? 1.0f : 0.0f;
        const std::vector<unsigned char> font = makeFont({ring, cross, {'B', 3, 3, std::vector<float>(9, 0.0f)}, {'C', 5, 5, {}}});
        check(font.size() > 600 && font.size() % 4 == 0 && font[1] == 1 && font[5] == 7, "font made from letters, also empty and broken ones");
        GameLook look;
        check(!loadGameLook(dir / "no such image.iso", look) && look.font.empty(), "no disc image: no look");
        writeRaw(dir / "noise.iso", std::string(40000, '\x01'));
        check(!loadGameLook(dir / "noise.iso", look), "not a disc image: no look");
        check(!writeGameIcon(look, dir / "look" / "none.ico") && !fs::exists(dir / "look" / "none.ico"), "no icon written without a look");
        // A disc image whose archive claims more than there is, cut at every kind of place.
        std::string iso(24 * 2048, '\0');
        iso.replace(16 * 2048, 6, "\x01" "CD001", 6);
        const auto put = [&](size_t at, uint32_t v) { for (int k = 0; k < 4; ++k) iso[at + k] = static_cast<char>(v >> (8 * k)); };
        put(16 * 2048 + 158, 18), put(16 * 2048 + 166, 2048);
        iso[18 * 2048] = 44, iso[18 * 2048 + 32] = 10;
        put(18 * 2048 + 2, 20), put(18 * 2048 + 10, 4 * 2048);
        iso.replace(18 * 2048 + 33, 10, "BARB.WAD;1");
        put(20 * 2048, 1), put(20 * 2048 + 4, archiveNameHash("fonts\\shellS.at")), put(20 * 2048 + 8, 0xFFFFFFFFu), put(20 * 2048 + 16, 2);
        for (const size_t size : {iso.size(), size_t(21 * 2048), size_t(20 * 2048 + 10), size_t(18 * 2048 + 20), size_t(16 * 2048 + 100)})
        {
            writeRaw(dir / "damaged.iso", iso.substr(0, size));
            check(!loadGameLook(dir / "damaged.iso", look), "damaged disc image of " + std::to_string(size) + " bytes: no look");
        }
        put(20 * 2048, 0xFFFFFFFFu);
        writeRaw(dir / "damaged.iso", iso);
        check(!loadGameLook(dir / "damaged.iso", look), "archive with an impossible count: no look");
        // The pictures of the menus, with made-up files of every length and nonsense in them.
        GameArt art;
        check(!readGameArt([](const std::string &, std::vector<unsigned char> &) { return false; }, art) && art.paper.empty(), "no file of the menus: none of their art");
        int used = 0;
        for (const size_t size : {size_t(0), size_t(3), size_t(95), size_t(97), size_t(4000), size_t(140000)})
            for (const unsigned fill : {0x00u, 0x08u, 0x40u, 0xffu})
                used += readGameArt([&](const std::string &, std::vector<unsigned char> &f) {
                    f.assign(size, static_cast<unsigned char>(fill));
                    if (size > 76) // the head of a picture of the right size, for whoever asks for one
                        f[64] = 0, f[65] = 2, f[66] = f[67] = 0, f[68] = 0, f[69] = 1, f[70] = f[71] = 0, f[72] = 8, f[73] = f[74] = f[75] = 0;
                    return true;
                }, art);
        check(used == 0 && art.sign.rgba.empty(), "files of the menus with nonsense in them: none of their art");
        const ArtPicture big = enlarge({2, 1, {0, 0, 0, 255, 200, 200, 200, 255}}, 4);
        check(big.w == 8 && big.h == 4 && big.rgba.size() == 128 && big.rgba[0] < 10 && big.rgba[28] > 190 && big.rgba[3] == 255, "a small picture made larger");
        ArtPicture mist;
        makeMist(1e7, mist);
        check(mist.w == 64 && mist.rgba.size() == 64 * 64 * 4, "mist after a very long time");
        LauncherConfig c;
        c.setDefaults(dir);
        const fs::path ini = dir / "sounds.ini";
        fs::remove(ini, ec);
        const bool plain = c.menuSounds && c.save(ini) && readRaw(ini).find("menu_sounds") == std::string::npos;
        c.menuSounds = false;
        const bool off = c.save(ini) && c.load(ini, dir) && !c.menuSounds;
        c.menuSounds = true;
        check(plain && off && c.save(ini) && c.load(ini, dir) && c.menuSounds, "menu sounds: on unless switched off, and remembered");
    }

    // ---- versions and releases ----
    {
        check(compareVersions("0.1.0", "v0.1.0") == 0 && compareVersions("1.0", "1.0.0") == 0, "equal versions");
        check(compareVersions("0.10.0", "0.9.0") > 0 && compareVersions("v1.0.0", "0.99.99") > 0, "numbers compare as numbers");
        check(compareVersions("0.1.0-alpha", "0.1.0") < 0 && compareVersions("0.1.0-alpha", "0.1.0-beta") < 0 &&
                  compareVersions("0.1.0-alpha.2", "0.1.0-alpha.10") < 0 && compareVersions("0.1.0-alpha", "0.1.0-alpha.1") < 0,
              "pre-release order");
        check(compareVersions("1.2.3+build5", "1.2.3") == 0, "build metadata ignored");
        check(isVersion("v2") && !isVersion("nightly") && !isVersion("") && !isVersion("1..2"), "what counts as a version");

        std::vector<Release> list;
        std::string error;
        check(parseReleases(kSampleReleases, list, error) && list.size() == 4, "parse the sample release list");
        check(list.size() == 4 && list[1].name == "Second \"alpha\"" && list[1].prerelease &&
                  list[1].notes == "Line one\nLine two \xC3\xA9 \xF0\x9F\x8E\xAE" && list[2].name.empty() && list[0].draft,
              "names, escapes, nulls and drafts read");
        UpdateResult u = evaluateReleases(kSampleReleases, "0.1.0-alpha");
        check(u.ok && u.available && u.release.tag == "v0.2.0-alpha" && isProjectUrl(u.release.url),
              "newest published release offered (drafts and non-versions skipped)");
        ReleaseFile setup;
        std::string why;
        check(u.release.files.size() == 2 && findSetup(u.release, setup, why) && setup.size == 75853926u && setup.sha256.size() == 64u && u.release.files[1].sha256.empty(),
              "the files of a release and their checksums read");
        u = evaluateReleases("[{\"tag_name\":\"v9\",\"assets\":null},{\"tag_name\":\"v8\",\"assets\":[]}]", "1");
        check(u.ok && u.release.files.empty(), "releases without files");
        for (const char *bad : {"[{\"assets\":[1]}]", "[{\"assets\":[{\"name\":}]}]", "[{\"assets\":[{\"name\":\"a\"}"})
            check(!evaluateReleases(bad, "1").ok, std::string("bad file list rejected: ") + bad);
        failures += runApplySelfTest(dir / "update", log);
        u = evaluateReleases(kSampleReleases, "0.2.0");
        check(u.ok && !u.available, "newer installed version: up to date");
        u = evaluateReleases("[]", "0.1.0");
        check(u.ok && u.none && !u.available, "no releases yet");
        for (const char *bad : {"", "{\"message\":\"Not Found\"}", "[{\"tag_name\":\"v1", "[{}] x", "[1]", "<html>"})
            check(!evaluateReleases(bad, "0.1.0").ok, std::string("bad answer rejected: ") + bad);
        const std::string deep = "[{\"a\":" + std::string(10000, '[') + "}]";
        check(!evaluateReleases(deep, "0.1.0").ok, "deeply nested answer rejected");
        u = evaluateReleases("[{\"tag_name\":\"v9.0\",\"html_url\":\"https://example.com/x.exe\"}]", "0.1.0");
        check(u.available && u.release.url == kReleasesPage, "a link outside the project is replaced by the releases page");

        const fs::path game = dir / "gamedir";
        fs::remove(game / "version.txt", ec);
        check(installedVersion(game / "ps2EntryRunner.exe") == kLauncherVersion, "no version.txt: built-in version");
        writeRaw(game / "version.txt", "0.4.1\r\n");
        check(installedVersion(game / "ps2EntryRunner.exe") == "0.4.1", "installed version read from version.txt");
    }
    return failures;
}
} // namespace mokl
