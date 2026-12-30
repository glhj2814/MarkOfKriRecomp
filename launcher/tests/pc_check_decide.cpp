// decide() with made-up PCs. No graphics calls. Exit code: number of failures.
#include "../src/pc_check/json.h"

#include <cstdio>
#include <functional>

using namespace mokpc_check;

namespace
{
    int g_failed = 0, g_cases = 0;
    constexpr uint64_t GB = 1ull << 30;
    constexpr uint32_t v(uint32_t a, uint32_t b) { return (a << 22) | (b << 12); }

    Adapter card(const char *name, uint32_t vendor, uint64_t bytes, uint64_t luid)
    {
        Adapter a;
        a.name = name, a.vendor = vendor, a.dedicatedBytes = bytes, a.luid = luid;
        a.d3d11Tried = a.d3d11Device = a.doubles = a.extendedDoubles = true;
        a.d3d11Level = 0xb100;
        a.d3d12Tried = a.d3d12Device = true, a.d3d12Level = 0xc200, a.shaderModel = 0x66;
        return a;
    }
    VulkanGpu gpu(const char *name, uint32_t vendor, uint64_t bytes, uint64_t luid, uint32_t type = 2)
    {
        VulkanGpu g;
        g.name = name, g.vendor = vendor, g.localBytes = bytes, g.luid = luid, g.type = type, g.api = v(1, 3);
        g.float64 = g.int64 = g.sync2 = g.dynamicRendering = g.timeline = g.pushDescriptor = g.swapchain = g.presents = true;
        g.invocations = 1024, g.groupX = g.groupY = 1024, g.sharedMemory = 32768, g.storageRange = 0xFFFFFFFFu;
        g.graphicsQueues = 16, g.computeQueues = 8;
        g.frameGeneration = g.rayExtensions = g.rayFeatures = g.deviceTried = g.deviceMade = true;
        return g;
    }
    Adapter basicRender()
    {
        Adapter a;
        a.name = "Microsoft Basic Render Driver", a.vendor = 0x1414, a.software = true, a.luid = 99;
        return a;
    }
    Facts pc(std::vector<Adapter> adapters, std::vector<VulkanGpu> gpus)
    {
        Facts f;
        f.winMajor = 10, f.winBuild = 22631;
        f.dxgi = f.d3d11 = f.d3d12 = f.vulkan = Probe::Ok;
        f.adapters = std::move(adapters);
        f.adapters.push_back(basicRender());
        f.gpus = std::move(gpus);
        f.vulkanLoader = v(1, 3), f.vulkanInstance = f.vulkanSurface = true;
        return f;
    }
    Facts rtx3080() { return pc({card("RTX 3080", 0x10DE, 10 * GB, 1)}, {gpu("RTX 3080", 0x10DE, 10 * GB, 1)}); }

    // usable: vulkan, d3d11, cpu as y or n; word: must be in the reason of the first one that is not usable, or in the notes
    Decision check(const char *what, const Facts &f, const char *recommended, const char *usable, const char *word = "")
    {
        ++g_cases;
        const Decision d = decide(f);
        std::string got;
        for (const char *id : {"vulkan", "d3d11", "cpu"})
            got += d.find(id)->usable ? 'y' : 'n';
        std::string all;
        for (const Renderer &r : d.renderers)
            if (!r.usable && r.inThisVersion)
                all += r.reason + "\n";
        for (const std::string &n : d.notes)
            all += n + "\n";
        const Renderer *dx12 = d.find("d3d12");
        bool ok = d.recommended == recommended && got == usable && all.find(word) != std::string::npos && !dx12->usable && !dx12->inThisVersion && !d.reason.empty();
        for (const Renderer &r : d.renderers)
            ok = ok && !r.reason.empty();
        ok = ok && (d.recommended.empty() || d.find(d.recommended)->usable);
        std::printf("%s  %s: %s, %s\n", ok ? "PASS" : "FAIL", what, d.recommended.c_str(), got.c_str());
        if (!ok)
            std::printf("      wanted %s, %s, \"%s\"; said:\n%s\n", recommended, usable, word, all.c_str());
        g_failed += !ok;
        return d;
    }
    void expect(const char *what, bool ok)
    {
        ++g_cases;
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
        g_failed += !ok;
    }
    Facts with(Facts f, const std::function<void(Facts &)> &change)
    {
        change(f);
        return f;
    }
}

int main()
{
    Decision d = check("RTX 3080", rtx3080(), "vulkan", "yyy");
    expect("  has all extras; says that only one card was tested", d.rayTracing && d.frameGeneration && d.above60 && d.notes.size() == 1 && d.notes[0].find("RTX 3080") != std::string::npos && !d.find("vulkan")->lowEnd);

    Facts old = pc({card("Intel HD 4000", 0x8086, GB / 8, 1)}, {});
    old.adapters[0].d3d11Level = 0xb000, old.adapters[0].extendedDoubles = false, old.vulkan = Probe::Missing;
    check("old Intel without Vulkan", old, "cpu", "nny", "No Vulkan driver is installed");

    Facts uhd = pc({card("Intel UHD 770", 0x8086, GB / 8, 1)}, {gpu("Intel UHD 770", 0x8086, 16 * GB, 1, 1)});
    uhd.adapters[0].doubles = uhd.adapters[0].extendedDoubles = uhd.gpus[0].float64 = false;
    check("Intel UHD 770, no 64-bit floats", uhd, "cpu", "nny", "64-bit");

    Facts amd = pc({card("RX 6800 XT", 0x1002, 16 * GB, 1)}, {gpu("RX 6800 XT", 0x1002, 16 * GB, 1)});
    amd.gpus[0].graphicsQueues = 1, amd.gpus[0].computeQueues = 2;
    d = check("one graphics queue and two compute-only ones", amd, "vulkan", "yyy", "NVIDIA GeForce RTX 3080");
    check("one graphics queue and one compute-only one", with(amd, [](Facts &f) { f.gpus[0].computeQueues = 1; }), "d3d11", "nyy", "too few queues");
    check("one graphics queue and no other", with(amd, [](Facts &f) { f.gpus[0].computeQueues = 0; }), "d3d11", "nyy", "too few queues");
    check("no queue for graphics and compute", with(amd, [](Facts &f) { f.gpus[0].graphicsQueues = 0; }), "d3d11", "nyy", "no queue for both");
    check("two graphics queues and compute", with(amd, [](Facts &f) { f.gpus[0].graphicsQueues = 2; }), "vulkan", "yyy");
    check("two graphics queues, no compute-only family", with(amd, [](Facts &f) { f.gpus[0].graphicsQueues = 2, f.gpus[0].computeQueues = 0; }), "d3d11", "nyy", "3 are needed");
    check("three graphics queues, no compute-only family", with(amd, [](Facts &f) { f.gpus[0].graphicsQueues = 3, f.gpus[0].computeQueues = 0; }), "vulkan", "yyy");

    Facts none = pc({}, {});
    none.vulkan = Probe::Missing;
    check("no graphics card (Basic Render Driver only)", none, "cpu", "nny", "software drawing");

    d = check("2 GB card", pc({card("GTX 1050", 0x10DE, 2 * GB, 1)}, {gpu("GTX 1050", 0x10DE, 2 * GB, 1)}), "vulkan", "yyy", "heaviest settings");
    expect("  is low end", d.find("vulkan")->lowEnd && d.find("d3d11")->lowEnd);

    check("missing feature: dynamic rendering", with(rtx3080(), [](Facts &f) { f.gpus[0].dynamicRendering = false; }), "d3d11", "nyy", "lacks Vulkan features");
    check("missing feature: push descriptors", with(rtx3080(), [](Facts &f) { f.gpus[0].pushDescriptor = false; }), "d3d11", "nyy", "push descriptors");
    check("missing feature: small shared memory", with(rtx3080(), [](Facts &f) { f.gpus[0].sharedMemory = 8192; }), "d3d11", "nyy", "too small");
    check("missing feature: 64-bit integers", with(rtx3080(), [](Facts &f) { f.gpus[0].int64 = false; }), "d3d11", "nyy", "64-bit numbers");
    check("cannot show pictures", with(rtx3080(), [](Facts &f) { f.gpus[0].presents = false; }), "d3d11", "nyy", "cannot show pictures");
    check("driver refuses the device", with(rtx3080(), [](Facts &f) { f.gpus[0].deviceMade = false; }), "d3d11", "nyy", "refused to start");
    d = check("no ray tracing, no frame generation", with(rtx3080(), [](Facts &f) { f.gpus[0].rayExtensions = f.gpus[0].frameGeneration = false; }), "vulkan", "yyy");
    expect("  says so", !d.rayTracing && !d.frameGeneration && d.above60);

    Facts laptop = pc({card("Intel Iris Xe", 0x8086, GB / 8, 1), card("RTX 3050 Laptop", 0x10DE, 4 * GB, 2)},
                      {gpu("Intel Iris Xe", 0x8086, 16 * GB, 1, 1), gpu("RTX 3050 Laptop", 0x10DE, 4 * GB, 2)});
    laptop.gpus[0].float64 = laptop.adapters[0].extendedDoubles = false;
    d = check("laptop with two GPUs", laptop, "vulkan", "yyy");
    expect("  both on the NVIDIA card", d.find("vulkan")->gpu == "RTX 3050 Laptop" && d.find("d3d11")->gpu == "RTX 3050 Laptop");
    d = check("integrated GPU reports more memory than the discrete one", with(laptop, [](Facts &f) { f.gpus[0].float64 = true; }), "vulkan", "yyy");
    expect("  discrete still wins", d.find("vulkan")->gpu == "RTX 3050 Laptop");
    check("two GPUs, Vulkan only on the smaller", with(laptop, [](Facts &f) { f.gpus.pop_back(); f.gpus[0].float64 = true; }), "vulkan", "yyy", "several graphics cards");

    check("driver too old for Vulkan 1.3", with(rtx3080(), [](Facts &f) { f.gpus[0].api = v(1, 1); }), "d3d11", "nyy", "supports only Vulkan 1.1");
    check("old Vulkan loader", with(rtx3080(), [](Facts &f) { f.vulkanLoader = v(1, 2); }), "d3d11", "nyy", "version 1.2");
    check("no Vulkan loader", with(rtx3080(), [](Facts &f) { f.vulkan = Probe::Missing, f.gpus.clear(), f.vulkanLoader = 0; }), "d3d11", "nyy", "No Vulkan driver");
    check("Vulkan driver crashes", with(rtx3080(), [](Facts &f) { f.vulkan = Probe::Crashed; }), "d3d11", "nyy", "crashed");
    check("Vulkan driver hangs", with(rtx3080(), [](Facts &f) { f.vulkan = Probe::TimedOut; }), "d3d11", "nyy", "in time");
    check("Direct3D driver crashes before the card", with(rtx3080(), [](Facts &f) { f.d3d11 = Probe::Crashed, f.adapters[0].d3d11Tried = false; }), "vulkan", "yny", "Direct3D driver crashed");
    check("Direct3D 11 missing", with(rtx3080(), [](Facts &f) { f.d3d11 = Probe::Missing; }), "vulkan", "yny", "missing from this Windows");
    check("Direct3D feature level 10_1", with(old, [](Facts &f) { f.adapters[0].d3d11Level = 0xa100; }), "cpu", "nny", "feature level 11_0");
    check("software Vulkan in a virtual machine", with(none, [](Facts &f) { f.vulkan = Probe::Ok, f.hypervisorGuest = true, f.gpus = {gpu("llvmpipe", 0x10005, 4 * GB, 0, 4)}; }), "cpu", "nny", "software driver");
    check("nothing answers", Facts{}, "", "nnn", "Windows 10");
    check("nothing answers on Windows 11", with(Facts{}, [](Facts &f) { f.winMajor = 10, f.winBuild = 26100; }), "cpu", "nny", "not checked");
    check("Windows 10 before 1903", with(rtx3080(), [](Facts &f) { f.winBuild = 17763; }), "", "nnn", "1903");
    check("remote connection", with(rtx3080(), [](Facts &f) { f.remoteSession = true; }), "vulkan", "yyy", "remote");
    d = check("Direct3D 12 card, only Direct3D 12 works", with(rtx3080(), [](Facts &f) { f.vulkan = Probe::Missing, f.adapters[0].extendedDoubles = false; }), "cpu", "nny");
    expect("  DirectX 12 is listed as not available", d.find("d3d12")->reason == "Not available in this version.");

    const std::string text = json(with(rtx3080(), [](Facts &f) { f.adapters[0].name = "Q\"\\\t\xC3"; }), d);
    expect("JSON escapes names and hides the LUID", text.find("\"Q\\\"\\\\??\"") != std::string::npos && text.find("luid") == std::string::npos);
    const std::string setup = ini(uhd, decide(uhd));
    expect("INI for the setup", setup.rfind("[pc]\r\nrecommended=cpu\r\n", 0) == 0 && setup.find("[vulkan]\r\nlabel=Vulkan\r\nusable=0\r\noffered=1\r\n") != std::string::npos &&
                                   setup.find("[d3d12]\r\nlabel=DirectX 12\r\nusable=0\r\noffered=0\r\nreason=Not available in this version.\r\n") != std::string::npos);
    const std::string two = ini(laptop, decide(laptop));
    expect("INI: the cards, what is possible, the honest note", two.find("\r\ncards=10de:0000 8086:0000\r\nray_tracing=1\r\nframe_generation=1\r\n") != std::string::npos &&
                                                                     two.find("notes=So far it was tested on one graphics card only") != std::string::npos && two.find("gpu=RTX 3050 Laptop") != std::string::npos);
    std::printf("%d checks, %d failed\n", g_cases, g_failed);
    return g_failed;
}
