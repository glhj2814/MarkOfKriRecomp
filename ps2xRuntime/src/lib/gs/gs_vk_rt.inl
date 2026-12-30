// Part of class GSVkRaster (gs_vk_raster.cpp): ray traced ambient occlusion, experimental, off by default.
//
// The GS gets screen-space triangles, but with 1/distance for each corner, and the game's camera has a fixed opening. So the
// solid triangles of a picture can be put back where they are in front of the camera. RtNote collects them as they are
// queued. At the first translucent or 2D primitive after them (shadows, water, smoke, the HUD), RtApply builds an acceleration
// structure from them, traces short rays from every visible point (gs_vk_rt.hlsl) and darkens the higher-resolution planes
// where the rays hit something near. GS memory, which the game reads, is never changed.
//
// Shadows (gsrt::shadows): the game draws each character's shadow as a picture seen from the light (triangles into a small buffer),
// then lays it over the ground triangles as a texture. Those texture coordinates say where the light is. When that works out,
// RtCasterDone takes the game's own shadow out of the higher-resolution picture, and RtShadows traces rays to that light instead:
// against the character's shadow mesh, which is complete even when the character is out of view, and against the picture.
//
// Reflections (gsrt::reflections): the game's water is a level, see-through sheet drawn after the characters. RtReflections follows rays from
// it and takes the colour of what they meet out of the picture; where the picture does not show that, the game's own water stays.
//
// Limits: only what the game sent for this picture can hide light (nothing behind the camera or outside the view); leaves and
// other cut-out textures neither hide light nor get darker; solid things drawn after the first translucent one stay as they are.

struct RtBuffer
{
    Buffer b;
    VkDeviceAddress address = 0;
};
struct RtStructure
{
    RtBuffer memory;
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
};
struct RtPush
{
    uint32_t scale, fbp, fbw, fpsm;
    uint32_t zbp, zpsm, x0, y0;
    uint32_t w, h, debug, pad;
    float focal[2], centre[2];
    float zA, zB, radius, strength;
    float toLight[3];
    uint32_t bodyStart;
    uint32_t casters;
    float spread, reach, world;
};
using RtV = std::array<double, 3>;
struct RtPose // of the light's camera: its x, y (down) and z axes in the game camera's space, and where that camera is seen from it
{
    std::array<RtV, 3> r{};
    RtV t{};
};

struct Rt
{
    static constexpr uint32_t kMaxTriangles = 1u << 16;
    static constexpr uint32_t kMinTriangles = 100u;
    bool ready = false; // the device can, and the pipelines exist
    VkDescriptorSetLayout set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipes[6] = {}; // occlusion, shadows, blur, apply, reflections, their composition
    // The CPU writes a picture's corners while the GPU may still use those of the pictures before.
    struct Slot
    {
        RtBuffer corners, instance;
        RtBuffer meshes, casters, instances; // shadows
        RtBuffer water, waterUv, waterInstances;
        uint64_t value = 0u;
    };
    std::array<Slot, 6> slots;
    uint32_t slot = 0u;
    RtStructure blas, tlas;
    RtStructure meshBlas, bothTlas; // the characters' shadow meshes; they and the picture
    RtBuffer scratch;
    uint32_t capacity = 0u; // triangles the structures have room for
    RtStructure waterBlas, waterTlas;
    bool shadowRoom = false; // and the shadows' and the water's structures exist
    Buffer points[3];

    // The picture being drawn.
    std::vector<float> corners; // x, y on the screen and 1/distance (below 0: -depth): the world
    std::vector<float> bodies;  // and the characters
    GSGpuState state{};         // of its first solid triangle: the colour and depth buffers
    bool applied = false;
    double n = 0.0, sq = 0.0, sz = 0.0, sqq = 0.0, sqz = 0.0, szz = 0.0; // for z = A + B q
    uint64_t clutKey = 0u;
    uint32_t clutReference = 0u;
    bool clutKnown = false, clutCut = false;

    // Shadows of the picture being drawn.
    static constexpr uint32_t kNotSharp = 16u; // in a primitive's hdr[3]: left out of the higher-resolution picture, drawn in GS memory as ever
    static constexpr uint32_t kMaxCasters = 8u, kMaxMesh = 8192u;
    struct Caster // as in gs_vk_rt.hlsl
    {
        float light[3];
        uint32_t first;
        float axis[3];
        uint32_t last;
    };
    RtPush push{};               // of the occlusion pass; the shadow pass sees the same picture
    bool traced = false;         // this picture's corners are in the slot
    bool built = false;          // and the structure on the GPU is made from them
    bool surface = false;        // points[2] holds what the picture shows at every point
    VkAccelerationStructureGeometryKHR blasGeo{};
    uint32_t blasCount = 0u;
    uint32_t mapBase = ~0u;      // the small buffer drawn last
    std::vector<float> map;      // its triangles: x, y
    std::vector<double> ground;  // the triangles it is laid over: place, and place in the map
    uint32_t groundCount = 0u;
    std::vector<float> meshes;   // corners, three numbers each, of all casters
    std::vector<Caster> casters;
    std::vector<float> water;    // corners, three numbers each, and their place in the texture
    std::vector<float> waterUv;
    uint64_t waterPictures = 0u, waterTriangles = 0u;
    uint64_t shadowPictures = 0u, castersDone = 0u, castersKept = 0u, misfits = 0u;
    double worst = 0.0;
    double zA = 0.0, zB = 0.0, zError = 0.0;
    RtPose lastPose{};
    bool lastPoseKnown = false;
    bool lineKnown = false; // zA and zB come from a picture where every triangle lay on that line: the game never changes it
    uint32_t odd = 0u;      // triangles of this picture that do not, and are left out
    uint64_t odds = 0u;
    float worldFade = 0.0f; // how much of the world's own shadows: they come and go over some pictures, never at once
    uint64_t waterPicture = ~0ull, shadowPicture = ~0ull; // the pictures they were last done in
    uint32_t waterCount = 0u;                             // triangles of water, from RtWaterReady to the end of RtLate
    RtV up{};
    uint64_t lightPicture = 0u; // the picture it was found in

    uint64_t pictures = 0u, skipped = 0u, triangles = 0u, late = 0u, cut = 0u, cpuPictures = 0u;
    double cpuMs = 0.0;
} rt;

bool RtAny() const { return !rt.corners.empty() || !rt.bodies.empty(); }
bool RtActive() const { return rt.ready && scale > 1u && gsrt::enabled(); }
static bool RtExtras() { return gsrt::shadows() || gsrt::reflections(); } // both need the water's structures

bool RtMakeBuffer(RtBuffer &b, VkDeviceSize size, VkBufferUsageFlags usage, VmaAllocationCreateFlags flags)
{
    if (!MakeBuffer(b.b, size, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, flags))
        return false;
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ai.buffer = b.b.buffer;
    b.address = vkGetBufferDeviceAddress(device, &ai);
    return b.address != 0u;
}
void RtDestroyStructure(RtStructure &s)
{
    if (s.handle)
        vkDestroyAccelerationStructureKHR(device, s.handle, nullptr);
    DestroyBuffer(s.memory.b);
    s = RtStructure{};
}
void RtDestroy() // nothing of it is in use any more
{
    RtReport();
    rt.ready = false;
    RtDestroyStructure(rt.blas);
    RtDestroyStructure(rt.tlas);
    RtDestroyStructure(rt.meshBlas);
    RtDestroyStructure(rt.bothTlas);
    RtDestroyStructure(rt.waterBlas);
    RtDestroyStructure(rt.waterTlas);
    DestroyBuffer(rt.scratch.b);
    for (auto &s : rt.slots)
        for (RtBuffer *b : {&s.corners, &s.instance, &s.meshes, &s.casters, &s.instances, &s.water, &s.waterUv, &s.waterInstances})
            DestroyBuffer(b->b);
    for (Buffer &b : rt.points)
        DestroyBuffer(b);
    for (VkPipeline &p : rt.pipes)
        if (p)
            vkDestroyPipeline(device, p, nullptr), p = VK_NULL_HANDLE;
    if (rt.layout)
        vkDestroyPipelineLayout(device, rt.layout, nullptr), rt.layout = VK_NULL_HANDLE;
    if (rt.set)
        vkDestroyDescriptorSetLayout(device, rt.set, nullptr), rt.set = VK_NULL_HANDLE;
}


// Once, from Init. The game draws as always when anything here fails.
void RtInit()
{
    if (!gsrt::prepare())
        return;
    if (!dev->rayQuery)
    {
        std::fprintf(stderr, "[gs:rt] ray tracing is on, but %s or its driver has no ray queries: drawn without\n", dev->props.deviceName);
        return;
    }
    const auto t0 = Clock::now();
    VkDescriptorSetLayoutBinding b[8];
    for (uint32_t i = 0; i < 8u; ++i)
        b[i] = {i, i == 0u ? VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    sci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    sci.bindingCount = 8u;
    sci.pBindings = b;
    bool ok = vkCreateDescriptorSetLayout(device, &sci, nullptr, &rt.set) == VK_SUCCESS;
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(RtPush)};
    VkPipelineLayoutCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1u;
    pci.pSetLayouts = &rt.set;
    pci.pushConstantRangeCount = 1u;
    pci.pPushConstantRanges = &range;
    ok = ok && vkCreatePipelineLayout(device, &pci, nullptr, &rt.layout) == VK_SUCCESS;
    const auto make = [&](const auto &words, VkPipeline &pipe) {
        VkShaderModuleCreateInfo mci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mci.codeSize = sizeof(words);
        mci.pCode = words;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName = "main";
        ci.layout = rt.layout;
        if (!ok || vkCreateShaderModule(device, &mci, nullptr, &ci.stage.module) != VK_SUCCESS)
            return false;
        const VkResult r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1u, &ci, nullptr, &pipe);
        vkDestroyShaderModule(device, ci.stage.module, nullptr);
        return r == VK_SUCCESS;
    };
    ok = ok && make(gsvk::rtspirv::k_trace, rt.pipes[0]) && make(gsvk::rtspirv::k_shadow, rt.pipes[1]) &&
         make(gsvk::rtspirv::k_blur, rt.pipes[2]) && make(gsvk::rtspirv::k_apply, rt.pipes[3]) &&
         make(gsvk::rtspirv::k_reflect, rt.pipes[4]) && make(gsvk::rtspirv::k_compose, rt.pipes[5]);
    if (!ok)
    {
        std::fprintf(stderr, "[gs:rt] ray tracing could not be set up: drawn without\n");
        RtDestroy();
        return;
    }
    rt.ready = true;
    std::fprintf(stderr, "[gs:rt] ray tracing on:%s%s%s (experimental, set up in %.0f ms)\n", gsrt::occlusion() ? " shading" : "", gsrt::shadows() ? " shadows" : "", gsrt::reflections() ? " reflections" : "", msSince(t0));
}

void RtStart(const GSGpuState &state)
{
    rt.corners.clear();
    rt.bodies.clear();
    rt.meshes.clear();
    rt.casters.clear();
    rt.water.clear();
    rt.waterUv.clear();
    rt.map.clear();
    rt.ground.clear();
    rt.groundCount = 0u;
    rt.traced = rt.applied = rt.built = rt.surface = false;
    rt.state = state;
    rt.n = rt.sq = rt.sz = rt.sqq = rt.sqz = rt.szz = 0.0;
}

// Every primitive, before it is queued.
void RtNote(const GSGpuPrim &prim, const GSGpuState &state, const uint32_t *clut, uint64_t clutKey)
{
    if (gsrt::shadows() && RtAny() && RtNoteShadow(prim, state))
        return;
    const uint32_t screenW = state.scissor[1] - state.scissor[0] + 1u;
    if (state.frame[2] > 1u || screenW < 320u || state.scissor[1] < state.scissor[0]) // 32 or 24 bits a pixel, the main picture
        return;
    const bool here = state.frame[0] == rt.state.frame[0];
    const uint32_t test = state.pipe[0], method = (test >> 1) & 7u, reference = (test >> 4) & 0xFFu;
    // Characters are drawn with a low alpha reference (0x20), the world with 0x58 or 0x7D, and see-through things among the latter:
    // whether something is solid shows in the opacity of its corners and its palette.
    const bool cuts = (test & 1u) != 0u && (method == 5u || method == 6u) && reference < 0x80u, body = cuts && reference < 0x40u;
    bool solid = prim.hdr[0] == 2u && (state.pipe[2] & GSGpuFlags::kFst) == 0u && state.zbuf[2] == 0u && state.zbuf[3] >= 2u &&
                       ((state.pipe[2] & GSGpuFlags::kAbe) == 0u || (cuts && std::min({prim.col[0] >> 24, prim.col[1] >> 24, prim.col[2] >> 24}) >= 0x80u)) &&
                 prim.q[0] > 0.0f && prim.q[1] > 0.0f && prim.q[2] > 0.0f;
    if (solid && clut && cuts && (state.pipe[2] & GSGpuFlags::kTme) != 0u)
    {
        if (!rt.clutKnown || rt.clutKey != clutKey || rt.clutReference != reference)
        {
            uint32_t holes = 0u;
            for (uint32_t i = 0; i < 256u; ++i)
                holes += (clut[i] >> 24) < reference ? 1u : 0u;
            rt.clutKey = clutKey;
            rt.clutReference = reference;
            rt.clutKnown = true;
            rt.clutCut = holes > 16u; // one unused colour of a 16-colour palette counts 16 times
        }
        if (rt.clutCut) // leaves and the like: only their outline would be wrong, but that shows
        {
            if (here && RtAny())
                ++rt.cut;
            return;
        }
    }
    if (!solid)
    {
        if (!here || !RtAny())
            return;
        if (prim.hdr[0] == 3u && state.zbuf[2] == 0u && state.zbuf[3] == 1u && prim.box[0] <= static_cast<int32_t>(state.scissor[0]) &&
            prim.box[2] >= static_cast<int32_t>(state.scissor[1]))
            RtStart(state); // the buffer is cleared: a new picture
        else if (!rt.applied)
        {
            // See-through pieces of the world lie among the solid ones; what comes after the characters, and flat things, on top.
            if (!rt.bodies.empty() || prim.hdr[0] != 2u || (state.pipe[2] & GSGpuFlags::kFst) != 0u)
                RtApply();
        }
        else if (!rt.casters.empty() || prim.hdr[0] != 2u || (state.pipe[2] & GSGpuFlags::kFst) != 0u || prim.q[0] == 1.0f)
            RtLate();
        if (rt.traced && RtExtras())
            RtNoteWater(prim, state);
        return;
    }
    if (!here)
    {
        if (!rt.applied && RtAny())
            RtApply();
        else
            RtLate();
        RtStart(state);
    }
    if (rt.applied)
    {
        ++rt.late;
        return;
    }
    if (!RtAny())
        rt.state = state;
    if (rt.corners.size() + rt.bodies.size() >= Rt::kMaxTriangles * 9u)
        return;
    double depth[3];
    for (uint32_t i = 0; i < 3u; ++i)
    {
        const uint64_t bits = static_cast<uint64_t>(prim.zhi[i]) << 32 | prim.zlo[i];
        std::memcpy(&depth[i], &bits, sizeof(double));
        if (depth[i] < 4.0) // the sky lies at 0
            return;
    }
    // Some characters come without perspective (1/distance is 1 everywhere): RtApply works it out from their depth.
    const bool flat = prim.q[0] == 1.0f && prim.q[1] == 1.0f && prim.q[2] == 1.0f && depth[0] < 12000.0;
    if (!flat && rt.lineKnown)
        for (uint32_t i = 0; i < 3u; ++i)
            if (std::fabs(depth[i] - rt.zA - rt.zB * prim.q[i]) > 12.0 + 0.004 * depth[i])
            {
                ++rt.odd; // drawn with another depth: one such thing must not cost the whole picture its shading
                return;
            }
    std::vector<float> &list = body ? rt.bodies : rt.corners;
    for (uint32_t i = 0; i < 3u; ++i)
    {
        const double z = depth[i];
        if (flat)
        {
            list.insert(list.end(), {prim.vx[i], prim.vy[i], -static_cast<float>(z)});
            continue;
        }
        const double q = prim.q[i];
        rt.n += 1.0, rt.sq += q, rt.sz += z, rt.sqq += q * q, rt.sqz += q * z, rt.szz += z * z;
        list.insert(list.end(), {prim.vx[i], prim.vy[i], prim.q[i]});
    }
}

// The displayed buffer is about to be shown: a picture with nothing translucent on it is still waiting.
void RtBeforeShown(uint32_t baseBlock)
{
    if (rt.state.frame[0] != baseBlock || !RtAny())
        return;
    if (!rt.applied)
        RtApply();
    if (rt.traced && rt.groundCount != 0u)
        RtCasterDone();
    RtLate();
    // No character's shadow says where the light is: the world's fade out with the last direction.
    if (rt.shadowPicture != rt.pictures && rt.worldFade > 0.0f && gsrt::shadows() && rt.traced)
        RtShadows();
}

// What needs the finished world: in the place in the drawing order the game's own shadows had, before anything flat.
void RtLate()
{
    if (!rt.water.empty())
        RtWaterReady();
    if (!rt.casters.empty())
        RtShadows();
    if (rt.waterCount != 0u && gsrt::reflections())
        RtReflections();
    rt.waterCount = 0u;
}

// Keeps the triangles that can be water: see-through all over, textured, level, and below the camera.
void RtNoteWater(const GSGpuPrim &prim, const GSGpuState &state)
{
    constexpr uint32_t kKind = GSGpuFlags::kTme | GSGpuFlags::kAbe;
    const uint32_t least = std::min({prim.col[0] >> 24, prim.col[1] >> 24, prim.col[2] >> 24}), most = std::max({prim.col[0] >> 24, prim.col[1] >> 24, prim.col[2] >> 24});
    if (prim.hdr[0] != 2u || (state.pipe[2] & (kKind | GSGpuFlags::kFst)) != kKind || (state.pipe[1] & 0xFFu) != 0x44u || least < 0x08u || most >= 0x80u ||
        rt.water.size() >= Rt::kMaxMesh * 9u || rt.bodies.empty() || prim.vx[0] * 0.0f != 0.0f)
        return;
    RtV p[3];
    for (uint32_t i = 0; i < 3u; ++i)
    {
        if (!(prim.q[i] > 0.0f) || prim.q[i] >= 1.0f)
            return;
        const double w = 1.0 / prim.q[i];
        p[i] = {(prim.vx[i] - rt.push.centre[0]) / rt.push.focal[0] * w, (prim.vy[i] - rt.push.centre[1]) / rt.push.focal[1] * w, w};
    }
    const RtV across = RtCross(RtAdd(p[1], p[0], -1.0), RtAdd(p[2], p[0], -1.0));
    const double size = std::sqrt(RtDot(across, across));
    // The game never tilts its camera sideways: a level sheet has no x in its normal. RtReflections checks it against the light's axes.
    if (!(size > 1.0e-3) || std::fabs(across[0]) > 0.01 * size || std::fabs(across[1]) < 0.1 * size || across[1] * RtDot(across, p[0]) <= 0.0)
        return;
    for (uint32_t i = 0; i < 3u; ++i)
    {
        rt.water.insert(rt.water.end(), {static_cast<float>(p[i][0]), static_cast<float>(p[i][1]), static_cast<float>(p[i][2])});
        rt.waterUv.insert(rt.waterUv.end(), {prim.s[i] / prim.q[i], prim.t[i] / prim.q[i]});
    }
}

// The game's character shadows. True: nothing more to do with this primitive.
bool RtNoteShadow(const GSGpuPrim &prim, const GSGpuState &state)
{
    const bool main = state.frame[0] == rt.state.frame[0];
    bool lays = main && prim.hdr[0] == 2u && rt.mapBase != ~0u && !rt.map.empty() && (state.pipe[2] & (GSGpuFlags::kTme | GSGpuFlags::kFst)) == GSGpuFlags::kTme &&
                      state.tex[0] == rt.mapBase && state.tex[2] == 0u && state.tex2[0] == 256u && state.tex2[1] == 128u &&
                prim.q[0] > 0.0f && prim.q[1] > 0.0f && prim.q[2] > 0.0f;
    if (lays && !rt.applied)
        RtApply(); // nothing see-through before it
    lays = lays && rt.traced;
    if (lays)
    {
        for (uint32_t i = 0; i < 3u; ++i)
        {
            const double q = prim.q[i], w = 1.0 / q;
            rt.ground.insert(rt.ground.end(), {(prim.vx[i] - rt.push.centre[0]) / rt.push.focal[0] * w, (prim.vy[i] - rt.push.centre[1]) / rt.push.focal[1] * w, w, prim.s[i] / q, prim.t[i] / q});
        }
        ++rt.groundCount;
        return true;
    }
    if (rt.groundCount != 0u)
        RtCasterDone();
    if (main || state.frame[2] != 0u || state.scissor[1] - state.scissor[0] > 256u || state.scissor[3] - state.scissor[2] > 256u)
        return false;
    if (prim.hdr[0] == 3u || state.frame[0] != rt.mapBase) // cleared, or another one
        rt.map.clear();
    rt.mapBase = state.frame[0];
    if (prim.hdr[0] == 2u && (state.pipe[2] & GSGpuFlags::kTme) == 0u)
        for (uint32_t i = 0; i < 3u; ++i)
            rt.map.insert(rt.map.end(), {prim.vx[i], prim.vy[i]});
    return true;
}

// ---- where the light is: ground holds x, y, z in front of the camera and u, v in the light's picture for every corner ----
static constexpr double kRtFx = 1.96, kRtFy = 2.8419, kRtC = 0.49; // that picture's lens is always the same: measured (NOTES.md)
static double RtDot(const RtV &a, const RtV &b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static RtV RtCross(const RtV &a, const RtV &b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
static RtV RtAdd(const RtV &a, const RtV &b, double k) { return {a[0] + b[0] * k, a[1] + b[1] * k, a[2] + b[2] * k}; }
static RtV RtUnit(const RtV &a)
{
    const double l = std::sqrt(std::max(RtDot(a, a), 1.0e-30));
    return {a[0] / l, a[1] / l, a[2] / l};
}

// The eigenvector of the smallest eigenvalue (Jacobi): what the rows summed into m multiply to nearly nothing.
template <int N>
static std::array<double, N> RtLeast(double (&m)[N][N])
{
    double e[N][N] = {};
    for (int i = 0; i < N; ++i)
        e[i][i] = 1.0;
    for (int sweep = 0; sweep < 30; ++sweep)
    {
        double off = 0.0, on = 0.0;
        for (int a = 0; a < N; ++a)
            for (int b = 0; b < N; ++b)
                (a == b ? on : off) += m[a][b] * m[a][b];
        if (!(off > on * 1.0e-28))
            break;
        for (int a = 0; a < N - 1; ++a)
            for (int b = a + 1; b < N; ++b)
            {
                if (m[a][b] == 0.0)
                    continue;
                const double th = (m[b][b] - m[a][a]) / (2.0 * m[a][b]), t = (th >= 0.0 ? 1.0 : -1.0) / (std::fabs(th) + std::sqrt(th * th + 1.0)), c = 1.0 / std::sqrt(t * t + 1.0), s = t * c;
                const auto turn = [&](double &x, double &y) { const double k = c * x - s * y; y = s * x + c * y, x = k; };
                for (int k = 0; k < N; ++k)
                    turn(m[k][a], m[k][b]);
                for (int k = 0; k < N; ++k)
                    turn(m[a][k], m[b][k]), turn(e[k][a], e[k][b]);
            }
    }
    int least = 0;
    for (int i = 1; i < N; ++i)
        least = m[i][i] < m[least][least] ? i : least;
    std::array<double, N> out;
    for (int i = 0; i < N; ++i)
        out[i] = e[i][least];
    return out;
}

// m x = b, small and symmetric.
template <int N>
static bool RtSolve(double (&m)[N][N], double (&b)[N])
{
    for (int c = 0; c < N; ++c)
    {
        int best = c;
        for (int i = c + 1; i < N; ++i)
            best = std::fabs(m[i][c]) > std::fabs(m[best][c]) ? i : best;
        if (!(std::fabs(m[best][c]) > 1.0e-14))
            return false;
        std::swap(m[c], m[best]), std::swap(b[c], b[best]);
        for (int i = 0; i < N; ++i)
            if (const double k = i == c ? 0.0 : m[i][c] / m[c][c]; k != 0.0)
            {
                for (int n = c; n < N; ++n)
                    m[i][n] -= m[c][n] * k;
                b[i] -= b[c] * k;
            }
    }
    for (int c = 0; c < N; ++c)
        b[c] /= m[c][c];
    return true;
}

// From the pose's axes: finds its place, straightens out both, and returns the largest error left in the light's picture.
static double RtFitPose(const std::vector<double> &ground, RtPose &pose)
{
    const size_t n = ground.size() / 5u;
    const auto at = [&](size_t i) { const double *g = &ground[i * 5u]; const RtV p{g[0], g[1], g[2]}; return RtV{RtDot(pose.r[0], p), RtDot(pose.r[1], p), RtDot(pose.r[2], p)}; };
    double m[3][3] = {}, b[3] = {};
    for (size_t i = 0; i < n; ++i)
    {
        const RtV p = at(i);
        for (int k = 0; k < 2; ++k)
        {
            const double u = (ground[i * 5u + 3u + k] - kRtC) / (k == 0 ? kRtFx : kRtFy), row[3] = {k == 0 ? 1.0 : 0.0, k == 1 ? 1.0 : 0.0, -u}, rest = u * p[2] - p[k];
            for (int x = 0; x < 3; ++x)
            {
                b[x] += row[x] * rest;
                for (int y = 0; y < 3; ++y)
                    m[x][y] += row[x] * row[y];
            }
        }
    }
    if (!RtSolve(m, b))
        return 1.0e9;
    pose.t = {b[0], b[1], b[2]};
    for (int round = 0;; ++round)
    {
        double worst = 0.0, mm[6][6] = {}, bb[6] = {};
        for (size_t i = 0; i < n; ++i)
        {
            const RtV p = RtAdd(at(i), pose.t, 1.0);
            if (!(p[2] > 1.0))
                return 1.0e9;
            for (int k = 0; k < 2; ++k)
            {
                const double f = k == 0 ? kRtFx : kRtFy, x = p[k] / p[2], rest = (ground[i * 5u + 3u + k] - kRtC) / f - x;
                worst = std::max(worst, std::fabs(rest * f));
                RtV d{0.0, 0.0, -x / p[2]};
                d[k] = 1.0 / p[2];
                const RtV w = RtCross(p, d); // of a small turn around the light
                const double row[6] = {w[0], w[1], w[2], d[0], d[1], d[2]};
                for (int a = 0; a < 6; ++a)
                {
                    bb[a] += row[a] * rest;
                    for (int c = 0; c < 6; ++c)
                        mm[a][c] += row[a] * row[c];
                }
            }
        }
        if (worst < 0.0005 || round == 12 || !std::isfinite(worst) || !RtSolve(mm, bb))
            return std::isfinite(worst) ? worst : 1.0e9;
        const RtV w{bb[0], bb[1], bb[2]};
        std::array<RtV, 3> column;
        for (int k = 0; k < 3; ++k)
        {
            const RtV c{pose.r[0][k], pose.r[1][k], pose.r[2][k]};
            column[k] = RtAdd(c, RtCross(w, c), 1.0);
        }
        pose.t = RtAdd(RtAdd(pose.t, RtCross(w, pose.t), 1.0), {bb[3], bb[4], bb[5]}, 1.0);
        const RtV x{column[0][0], column[1][0], column[2][0]}, z{column[0][2], column[1][2], column[2][2]};
        pose.r[2] = RtUnit(z);
        pose.r[0] = RtUnit(RtAdd(x, pose.r[2], -RtDot(x, pose.r[2])));
        pose.r[1] = RtCross(pose.r[2], pose.r[0]);
    }
}

// The axes from the ground's largest plane.
static bool RtPosePlane(const std::vector<double> &ground, RtPose &pose)
{
    const size_t corners = ground.size() / 5u;
    const auto at = [&](size_t i) { return RtV{ground[i * 5u], ground[i * 5u + 1u], ground[i * 5u + 2u]}; };
    RtV n{}, o{};
    double best = 1.0e-6;
    for (size_t i = 0; i + 2u < corners; i += 3u)
    {
        const RtV a = at(i), b = at(i + 1u), c = at(i + 2u), x = RtCross(RtAdd(b, a, -1.0), RtAdd(c, a, -1.0));
        if (const double l = RtDot(x, x); l > best)
            best = l, n = RtUnit(x), o = a;
    }
    const RtV e1 = RtUnit(RtCross(n, std::fabs(n[0]) < 0.8 ? RtV{1.0, 0.0, 0.0} : RtV{0.0, 1.0, 0.0})), e2 = RtCross(n, e1);
    double m[9][9] = {}, size = 1.0e-6;
    uint32_t used = 0u;
    for (size_t i = 0; i < corners; ++i)
        size = std::max({size, std::fabs(RtDot(RtAdd(at(i), o, -1.0), e1)), std::fabs(RtDot(RtAdd(at(i), o, -1.0), e2))});
    for (size_t i = 0; i < corners; ++i)
    {
        const RtV d = RtAdd(at(i), o, -1.0);
        if (std::fabs(RtDot(d, n)) > 0.01)
            continue;
        ++used;
        const double x = RtDot(d, e1) / size, y = RtDot(d, e2) / size, u = (ground[i * 5u + 3u] - kRtC) / kRtFx, v = (ground[i * 5u + 4u] - kRtC) / kRtFy;
        const double rows[2][9] = {{x, y, 1.0, 0.0, 0.0, 0.0, -u * x, -u * y, -u}, {0.0, 0.0, 0.0, x, y, 1.0, -v * x, -v * y, -v}};
        for (const auto &r : rows)
            for (int a = 0; a < 9; ++a)
                for (int b = 0; b < 9; ++b)
                    m[a][b] += r[a] * r[b];
    }
    if (used < 6u)
        return false;
    const auto h = RtLeast(m);
    const double sign = h[8] < 0.0 ? -1.0 : 1.0;
    const RtV h1{h[0] * sign, h[3] * sign, h[6] * sign}, h2{h[1] * sign, h[4] * sign, h[7] * sign};
    const RtV mid = RtUnit(RtAdd(h1, h2, 1.0)), side = RtUnit(RtCross(mid, RtUnit(RtCross(h1, h2))));
    const double half = std::sqrt(0.5);
    RtV c1 = RtAdd(RtV{mid[0] * half, mid[1] * half, mid[2] * half}, side, half), c2 = RtAdd(RtV{mid[0] * half, mid[1] * half, mid[2] * half}, side, -half);
    if (RtDot(c1, h1) < RtDot(c2, h1))
        std::swap(c1, c2);
    const RtV c3 = RtCross(c1, c2); // e1 x e2 = n
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k)
            pose.r[i][k] = c1[i] * e1[k] + c2[i] * e2[k] + c3[i] * n[k];
    return true;
}

// The axes from ground that is not flat.
static bool RtPoseUneven(const std::vector<double> &ground, RtPose &pose)
{
    const size_t corners = ground.size() / 5u;
    RtV o{};
    for (size_t i = 0; i < corners; ++i)
        o = RtAdd(o, {ground[i * 5u], ground[i * 5u + 1u], ground[i * 5u + 2u]}, 1.0 / static_cast<double>(corners));
    double m[12][12] = {};
    for (size_t i = 0; i < corners; ++i)
    {
        const double p[4] = {ground[i * 5u] - o[0], ground[i * 5u + 1u] - o[1], ground[i * 5u + 2u] - o[2], 1.0};
        for (int k = 0; k < 2; ++k)
        {
            const double u = (ground[i * 5u + 3u + k] - kRtC) / (k == 0 ? kRtFx : kRtFy);
            double row[12] = {};
            for (int a = 0; a < 4; ++a)
                row[k * 4 + a] = p[a], row[8 + a] = -u * p[a];
            for (int a = 0; a < 12; ++a)
                for (int b = 0; b < 12; ++b)
                    m[a][b] += row[a] * row[b];
        }
    }
    const auto h = RtLeast(m);
    const double sign = h[11] < 0.0 ? -1.0 : 1.0; // the ground lies in front of the light
    const RtV x{h[0] * sign, h[1] * sign, h[2] * sign}, z{h[8] * sign, h[9] * sign, h[10] * sign};
    pose.r[2] = RtUnit(z);
    pose.r[0] = RtUnit(RtAdd(x, pose.r[2], -RtDot(x, pose.r[2])));
    pose.r[1] = RtCross(pose.r[2], pose.r[0]);
    return true;
}

// The map of one character has been laid over the ground: finds the light, and takes the game's shadow out of what is queued.
// Whether the ground noted so far is in the queue: its first triangle is noted before what was queued earlier gets drawn.
bool RtGroundQueued() const
{
    const GSGpuPrim &last = pendingPrims.back();
    const GSGpuState &st = pendingStates[last.hdr[1]];
    return last.hdr[0] == 2u && (st.pipe[2] & GSGpuFlags::kTme) != 0u && st.tex[0] == rt.mapBase && st.tex2[0] == 256u && st.frame[0] == rt.state.frame[0];
}

void RtCasterDone()
{
    const uint32_t count = rt.groundCount;
    const std::vector<double> ground = std::move(rt.ground);
    rt.ground.clear();
    rt.groundCount = 0u;
    ++rt.castersKept; // until all is well
    // Still queued, all of them, and nothing after them?
    if (rt.shadowPicture == rt.pictures || pendingPrims.size() < count || rt.casters.size() >= Rt::kMaxCasters || rt.meshes.size() / 9u + rt.map.size() / 6u > Rt::kMaxMesh)
        return;
    for (size_t i = pendingPrims.size() - count; i < pendingPrims.size(); ++i)
    {
        const GSGpuState &st = pendingStates[pendingPrims[i].hdr[1]];
        if (pendingPrims[i].hdr[0] != 2u || (st.pipe[2] & GSGpuFlags::kTme) == 0u || st.tex[0] != rt.mapBase)
            return;
    }
    RtPose pose;
    double worst = 1.0e9;
    if (rt.lastPoseKnown)
        pose = rt.lastPose, worst = RtFitPose(ground, pose); // the light hardly turns from one picture to the next
    if (!(worst < 0.01) && RtPosePlane(ground, pose))
        worst = RtFitPose(ground, pose);
    if (!(worst < 0.01) && RtPoseUneven(ground, pose))
        worst = RtFitPose(ground, pose);
    rt.worst = std::max(rt.worst, worst);
    if (!(worst < 0.01))
    {
        ++rt.misfits;
        return;
    }
    rt.lastPose = pose;
    rt.lastPoseKnown = true;
    rt.lightPicture = rt.pictures;
    const auto &rows = pose.r;
    RtV light{};
    for (int k = 0; k < 3; ++k)
        light[k] = -(rows[0][k] * pose.t[0] + rows[1][k] * pose.t[1] + rows[2][k] * pose.t[2]);
    Rt::Caster c{};
    c.first = static_cast<uint32_t>(rt.meshes.size() / 9u);
    // Its mesh, where a character stands: 18.5 of the 20 units between the light and what it looks at.
    for (size_t i = 0; i + 1u < rt.map.size(); i += 2u)
    {
        const RtV d{(rt.map[i] / 256.0 - kRtC) / kRtFx * 18.5, (rt.map[i + 1u] / 128.0 - kRtC) / kRtFy * 18.5, 18.5};
        for (int k = 0; k < 3; ++k)
            rt.meshes.push_back(static_cast<float>(light[k] + rows[0][k] * d[0] + rows[1][k] * d[1] + rows[2][k] * d[2]));
    }
    c.last = static_cast<uint32_t>(rt.meshes.size() / 9u);
    for (int k = 0; k < 3; ++k)
        c.light[k] = static_cast<float>(light[k]), c.axis[k] = static_cast<float>(rows[2][k]);
    rt.casters.push_back(c);
    --rt.castersKept;
    ++rt.castersDone;
    for (size_t i = pendingPrims.size() - count; i < pendingPrims.size(); ++i)
        pendingPrims[i].hdr[3] |= Rt::kNotSharp;
}

bool RtMakeStructure(RtStructure &s, VkAccelerationStructureTypeKHR type, VkDeviceSize size)
{
    if (!RtMakeBuffer(s.memory, size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, 0u))
        return false;
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = s.memory.b.buffer;
    ci.size = size;
    ci.type = type;
    if (vkCreateAccelerationStructureKHR(device, &ci, nullptr, &s.handle) != VK_SUCCESS)
        return false;
    VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ai.accelerationStructure = s.handle;
    s.address = vkGetAccelerationStructureDeviceAddressKHR(device, &ai);
    return s.address != 0u;
}
void RtBarrier(VkPipelineStageFlags2 from, VkPipelineStageFlags2 to)
{
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = from;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = to;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1u;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(Cmd(sharp), &di);
}

// For the characters' shadow meshes: always the same size.
template <typename Sizes>
bool RtMakeShadowStructures(const VkAccelerationStructureGeometryKHR &blasGeo, const VkAccelerationStructureGeometryKHR &tlasGeo, const Sizes &sizes)
{
    constexpr VmaAllocationCreateFlags kWritten = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    constexpr VkBufferUsageFlags kInput = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    // Smaller than the picture's own (16384 triangles or more), so the scratch memory of those is enough.
    bool ok = RtMakeStructure(rt.waterBlas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizes(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, blasGeo, Rt::kMaxMesh).accelerationStructureSize) &&
              RtMakeStructure(rt.waterTlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizes(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tlasGeo, 2u).accelerationStructureSize) &&
              RtMakeStructure(rt.meshBlas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sizes(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, blasGeo, Rt::kMaxMesh).accelerationStructureSize) &&
              RtMakeStructure(rt.bothTlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, sizes(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tlasGeo, 3u).accelerationStructureSize);
    for (auto &s : rt.slots)
        ok = ok && RtMakeBuffer(s.meshes, Rt::kMaxMesh * 36u, kInput, kWritten) && RtMakeBuffer(s.instances, 3u * sizeof(VkAccelerationStructureInstanceKHR), kInput, kWritten) &&
             RtMakeBuffer(s.water, Rt::kMaxMesh * 36u, kInput, kWritten) && RtMakeBuffer(s.waterUv, Rt::kMaxMesh * 24u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kWritten) &&
             RtMakeBuffer(s.waterInstances, 2u * sizeof(VkAccelerationStructureInstanceKHR), kInput, kWritten) &&
             RtMakeBuffer(s.casters, Rt::kMaxCasters * sizeof(Rt::Caster), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, kWritten);
    return ok;
}

// Structures, corner buffers and points for this many triangles and this picture size. False: no memory, off for this run.
bool RtEnsure(uint32_t triangles, VkDeviceSize pointBytes, VkAccelerationStructureGeometryKHR &blasGeo, VkAccelerationStructureGeometryKHR &tlasGeo)
{
    blasGeo = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    blasGeo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blasGeo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    auto &t = blasGeo.geometry.triangles;
    t = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    t.vertexStride = 12u;
    t.indexType = VK_INDEX_TYPE_NONE_KHR;
    tlasGeo = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    tlasGeo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeo.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};

    bool ok = true;
    if (RtExtras() && !rt.shadowRoom)
        rt.capacity = 0u; // made again, with room for them
    if (triangles > rt.capacity || pointBytes > rt.points[0].size)
        ok = Wait(sharp, sharp.submitted.load() + (sharp.open ? 1u : 0u)); // the old ones may be in use
    if (ok && triangles > rt.capacity)
    {
        const uint32_t room = std::clamp(triangles + triangles / 2u, 16384u, Rt::kMaxTriangles);
        RtDestroyStructure(rt.blas);
        RtDestroyStructure(rt.tlas);
        RtDestroyStructure(rt.meshBlas);
        RtDestroyStructure(rt.bothTlas);
        RtDestroyStructure(rt.waterBlas);
        RtDestroyStructure(rt.waterTlas);
        t.maxVertex = room * 3u - 1u;
        const auto sizes = [&](VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR &geo, uint32_t count) {
            VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
            bi.type = type;
            bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
            bi.geometryCount = 1u;
            bi.pGeometries = &geo;
            VkAccelerationStructureBuildSizesInfoKHR out{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
            vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &count, &out);
            return out;
        };
        const auto b = sizes(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, blasGeo, room), i = sizes(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tlasGeo, 1u);
        ok = RtMakeStructure(rt.blas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, b.accelerationStructureSize) &&
             RtMakeStructure(rt.tlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, i.accelerationStructureSize) &&
             (!RtExtras() || RtMakeShadowStructures(blasGeo, tlasGeo, sizes)) &&
             RtMakeBuffer(rt.scratch, std::max(b.buildScratchSize, i.buildScratchSize) + 256u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0u);
        for (auto &s : rt.slots)
            ok = ok && RtMakeBuffer(s.corners, static_cast<VkDeviceSize>(room) * 36u, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                    VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) &&
                 RtMakeBuffer(s.instance, sizeof(VkAccelerationStructureInstanceKHR), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                              VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        rt.shadowRoom = ok && RtExtras();
        rt.capacity = ok ? room : 0u;
    }
    for (Buffer &b : rt.points)
        if (ok && pointBytes > b.size)
            ok = MakeBuffer(b, pointBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 0u);
    if (!ok)
    {
        std::fprintf(stderr, "[gs:rt] not enough GPU memory: ray traced shading off\n");
        rt.ready = false; // the rest is freed with the renderer
    }
    return ok;
}

// An instance as it is, seen by rays with this mask.
static VkAccelerationStructureInstanceKHR RtInstance(const RtStructure &s, uint32_t mask)
{
    VkAccelerationStructureInstanceKHR i{};
    i.transform.matrix[0][0] = i.transform.matrix[1][1] = i.transform.matrix[2][2] = 1.0f;
    i.mask = mask;
    i.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    i.accelerationStructureReference = s.address;
    return i;
}

// Sorts out what of the level sheets is water and makes a structure of it, for the shadows and the reflections.
void RtWaterReady()
{
    std::vector<float> water = std::move(rt.water), uv = std::move(rt.waterUv);
    rt.water.clear();
    rt.waterUv.clear();
    if (!RtActive() || !rt.traced || !rt.shadowRoom || rt.waterPicture == rt.pictures) // its buffers are in use by then
        return;
    // Up: level lines are the camera's x axis and that of the light's camera. Without a light of this picture, what most of the sheet says.
    const auto normal = [&](size_t i, double &area) {
        const RtV a{water[i], water[i + 1u], water[i + 2u]}, b{water[i + 3u], water[i + 4u], water[i + 5u]}, c{water[i + 6u], water[i + 7u], water[i + 8u]};
        RtV n = RtCross(RtAdd(b, a, -1.0), RtAdd(c, a, -1.0));
        area = std::sqrt(RtDot(n, n));
        return RtUnit(n[1] > 0.0 ? RtV{-n[0], -n[1], -n[2]} : n);
    };
    RtV up{};
    double area = 0.0;
    if (rt.lightPicture == rt.pictures && rt.lastPoseKnown)
        up = RtUnit(RtCross({1.0, 0.0, 0.0}, rt.lastPose.r[0]));
    else
        for (size_t i = 0; i < water.size(); i += 9u)
        {
            const RtV n = normal(i, area);
            up = RtAdd(up, n, area);
        }
    up = RtUnit(up[1] > 0.0 ? RtV{-up[0], -up[1], -up[2]} : up);
    // How much there is at each height: the trail of a level sword stroke is small, a pond or stream is not.
    std::vector<std::pair<int, double>> heights;
    const auto height = [&](size_t i) { return static_cast<int>(std::floor(RtDot(up, {water[i], water[i + 1u], water[i + 2u]}) * 2.0)); };
    for (size_t i = 0; i < water.size(); i += 9u)
    {
        if (RtDot(normal(i, area), up) <= 0.9998)
            continue;
        const int at = height(i);
        const auto found = std::find_if(heights.begin(), heights.end(), [&](const auto &h) { return h.first == at; });
        if (found == heights.end())
            heights.push_back({at, area * 0.5});
        else
            found->second += area * 0.5;
    }
    const auto enough = [&](int at) {
        double sum = 0.0;
        for (const auto &h : heights)
            sum += std::abs(h.first - at) <= 1 ? h.second : 0.0;
        return sum > 40.0;
    };
    size_t kept = 0u;
    for (size_t i = 0; i < water.size(); i += 9u)
        if (RtDot(normal(i, area), up) > 0.9998 && enough(height(i)))
        {
            std::copy_n(water.begin() + i, 9u, water.begin() + kept * 9u);
            std::copy_n(uv.begin() + i / 9u * 6u, 6u, uv.begin() + kept * 6u);
            ++kept;
        }
    if (kept == 0u)
        return;
    Draw();
    Rt::Slot &slot = rt.slots[rt.slot]; // the occlusion pass waited for it
    std::memcpy(slot.water.b.mapped, water.data(), kept * 36u);
    std::memcpy(slot.waterUv.b.mapped, uv.data(), kept * 24u);
    vmaFlushAllocation(gpu->vma, slot.water.b.memory, 0, VK_WHOLE_SIZE);
    vmaFlushAllocation(gpu->vma, slot.waterUv.b.memory, 0, VK_WHOLE_SIZE);
    VkAccelerationStructureGeometryKHR sheet{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    sheet.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    sheet.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    auto &t = sheet.geometry.triangles;
    t = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    t.vertexData.deviceAddress = slot.water.address;
    t.vertexStride = 12u;
    t.maxVertex = static_cast<uint32_t>(kept) * 3u - 1u;
    t.indexType = VK_INDEX_TYPE_NONE_KHR;
    constexpr VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    RtBarrier(kBuild | kCompute | VK_PIPELINE_STAGE_2_COPY_BIT, kBuild | kCompute);
    RtBuild(rt.waterBlas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, sheet, static_cast<uint32_t>(kept));
    slot.value = NextValue(sharp);
    rt.waterPicture = rt.pictures;
    rt.waterCount = static_cast<uint32_t>(kept);
    rt.up = up;
}

// The water's own rays, after the shadows that fall on it.
void RtReflections()
{
    const auto t0 = Clock::now();
    Draw();
    Rt::Slot &slot = rt.slots[rt.slot];
    const VkAccelerationStructureInstanceKHR instances[2] = {RtInstance(rt.blas, 1u), RtInstance(rt.waterBlas, 2u)};
    std::memcpy(slot.waterInstances.b.mapped, instances, sizeof(instances));
    vmaFlushAllocation(gpu->vma, slot.waterInstances.b.memory, 0, VK_WHOLE_SIZE);

    RtPush push = rt.push;
    static const float s_rough = RtTune("PS2X_RT_WATER_ROUGH", 0.06f), s_far = RtTune("PS2X_RT_WATER_REACH", 80.0f), s_much = RtTune("PS2X_RT_WATER", 0.8f);
    for (int k = 0; k < 3; ++k)
        push.toLight[k] = static_cast<float>(rt.up[k]);
    push.spread = s_rough, push.reach = s_far, push.strength = s_much;

    VkAccelerationStructureGeometryKHR both{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    both.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    both.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    both.geometry.instances.data.deviceAddress = slot.waterInstances.address;
    static const std::string s_none, s_what = "ray water scene";
    const int timer = BeginTiming(sharp, statsEnabled() ? s_what : s_none);
    constexpr VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    RtBarrier(kBuild | kCompute | VK_PIPELINE_STAGE_2_COPY_BIT, kBuild | kCompute);
    RtScene();
    RtBuild(rt.waterTlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, both, 2u);
    EndTiming(sharp, timer);
    RtPasses(4u, rt.waterTlas, slot, push);
    slot.value = NextValue(sharp);
    ++rt.waterPictures;
    rt.waterTriangles += rt.waterCount;
    rt.cpuMs += msSince(t0);
}

void RtReport() const
{
    if (!statsEnabled() || rt.pictures + rt.skipped == 0u)
        return;
    std::fprintf(stderr, "[gs:rt] %llu pictures (%llu skipped), %llu triangles each, %.3f ms of the GS thread each, %llu solid triangles too late, %llu with holes, %llu at odd depths; z = %.2f + %.1f/w, error %.2f; shadows %llu, of the game's %llu replaced %llu kept (%llu did not fit), worst fit %.5f; water in %llu, %llu triangles\n",
                 static_cast<unsigned long long>(rt.pictures), static_cast<unsigned long long>(rt.skipped), static_cast<unsigned long long>(rt.triangles / std::max<uint64_t>(rt.pictures, 1u)),
                 rt.cpuMs / static_cast<double>(std::max<uint64_t>(rt.pictures, 1u)), static_cast<unsigned long long>(rt.late), static_cast<unsigned long long>(rt.cut), static_cast<unsigned long long>(rt.odds), rt.zA, rt.zB, rt.zError, static_cast<unsigned long long>(rt.shadowPictures),
                 static_cast<unsigned long long>(rt.castersDone), static_cast<unsigned long long>(rt.castersKept), static_cast<unsigned long long>(rt.misfits), rt.worst,
                 static_cast<unsigned long long>(rt.waterPictures), static_cast<unsigned long long>(rt.waterTriangles / std::max<uint64_t>(rt.waterPictures, 1u)));
}

static float RtTune(const char *name, float fallback)
{
    const char *e = std::getenv(name);
    return e ? static_cast<float>(std::atof(e)) : fallback;
}

void RtBuild(RtStructure &s, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR &geo, uint32_t count)
{
    constexpr VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    VkAccelerationStructureBuildGeometryInfoKHR bi{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bi.type = type;
    bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.dstAccelerationStructure = s.handle;
    bi.geometryCount = 1u;
    bi.pGeometries = &geo;
    bi.scratchData.deviceAddress = (rt.scratch.address + 255u) & ~static_cast<VkDeviceAddress>(255u);
    const VkAccelerationStructureBuildRangeInfoKHR range{count, 0u, 0u, 0u};
    const VkAccelerationStructureBuildRangeInfoKHR *ranges = &range;
    vkCmdBuildAccelerationStructuresKHR(Cmd(sharp), 1u, &bi, &ranges);
    RtBarrier(kBuild, kBuild | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
}

// Rays (first: 0 occlusion, 1 shadows, 4 reflections), blur, and onto the picture.
void RtPasses(uint32_t first, const RtStructure &scene, Rt::Slot &slot, const RtPush &push)
{
    const VkCommandBuffer cmd = Cmd(sharp);
    VkWriteDescriptorSetAccelerationStructureKHR sw{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    sw.accelerationStructureCount = 1u;
    sw.pAccelerationStructures = &scene.handle;
    const VkBuffer bound[8] = {VK_NULL_HANDLE, slot.corners.b.buffer, swzBuffer.buffer, planes.buffer, rt.points[0].buffer, rt.points[1].buffer,
                               first == 1u ? slot.casters.b.buffer : first == 4u ? slot.waterUv.b.buffer : slot.corners.b.buffer, rt.points[2].buffer};
    VkDescriptorBufferInfo buffers[8];
    VkWriteDescriptorSet writes[8];
    for (uint32_t i = 0; i < 8u; ++i)
    {
        buffers[i] = {bound[i], 0u, VK_WHOLE_SIZE};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1u;
        writes[i].descriptorType = i == 0u ? VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = i == 0u ? nullptr : &buffers[i];
    }
    writes[0].pNext = &sw;
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt.layout, 0u, 8u, writes);
    vkCmdPushConstants(cmd, rt.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(push), &push);
    const uint32_t shading[3] = {first, 2u, 3u}, water[2] = {4u, 5u};
    for (const uint32_t pipe : first == 4u ? std::span<const uint32_t>(water) : std::span<const uint32_t>(shading))
    {
        if (pipe != first)
            RtBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
        const uint32_t per = pipe == 3u || pipe == 5u ? scale : 2u; // points per PS2 pixel and axis
        static const std::string s_none, s_names[8] = {"ray occlusion", "ray shadows", "ray occlusion blur", "ray occlusion apply", "ray water", "ray water compose", "ray shadows blur", "ray shadows apply"};
        const int timer = BeginTiming(sharp, statsEnabled() ? s_names[first == 1u && pipe != 1u ? pipe + 4u : pipe] : s_none);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rt.pipes[pipe]);
        vkCmdDispatch(cmd, (push.w * per + 7u) / 8u, (push.h * per + 7u) / 8u, 1u);
        EndTiming(sharp, timer);
    }
    sharp.dirty = true;
}

// All character shadows of the picture are known: the rays, in the place in the drawing order the game's own had.
void RtShadows()
{
    const std::vector<Rt::Caster> casters = std::move(rt.casters);
    rt.casters.clear();
    if (!RtActive() || !rt.traced || !rt.shadowRoom)
        return;
    const auto t0 = Clock::now();
    rt.shadowPicture = rt.pictures;
    rt.worldFade = std::clamp(rt.worldFade + (casters.empty() ? -1.0f / 8.0f : 1.0f / 16.0f), 0.0f, 1.0f);
    if (casters.empty() && !(rt.worldFade > 0.0f && rt.lastPoseKnown))
        return;
    Draw();
    Rt::Slot &slot = rt.slots[rt.slot]; // the occlusion pass waited for it
    std::memcpy(slot.meshes.b.mapped, rt.meshes.data(), rt.meshes.size() * 4u);
    std::memcpy(slot.casters.b.mapped, casters.data(), casters.size() * sizeof(Rt::Caster));
    const VkAccelerationStructureInstanceKHR instances[3] = {RtInstance(rt.blas, 1u), RtInstance(rt.meshBlas, 2u), RtInstance(rt.waterBlas, 4u)};
    std::memcpy(slot.instances.b.mapped, instances, sizeof(instances));
    for (const RtBuffer *b : {&slot.meshes, &slot.casters, &slot.instances})
        vmaFlushAllocation(gpu->vma, b->b.memory, 0, VK_WHOLE_SIZE);
    rt.meshes.clear();

    RtPush push = rt.push;
    static const float s_spread = RtTune("PS2X_RT_SPREAD", 0.022f), s_reach = RtTune("PS2X_RT_REACH", 6.0f), s_world = RtTune("PS2X_RT_WORLD", 1.0f), s_dark = RtTune("PS2X_RT_SHADOW", 0.36f);
    for (int k = 0; k < 3; ++k)
        push.toLight[k] = casters.empty() ? -static_cast<float>(rt.lastPose.r[2][k]) : -casters[0].axis[k];
    push.casters = static_cast<uint32_t>(casters.size());
    push.spread = s_spread, push.reach = s_reach, push.world = s_world * rt.worldFade, push.strength = s_dark;

    VkAccelerationStructureGeometryKHR meshGeo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR}, bothGeo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    meshGeo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    meshGeo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    auto &t = meshGeo.geometry.triangles;
    t = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    t.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    t.vertexData.deviceAddress = slot.meshes.address;
    t.vertexStride = 12u;
    const uint32_t meshCount = casters.empty() ? 0u : casters.back().last;
    t.maxVertex = std::max(meshCount, 1u) * 3u - 1u;
    t.indexType = VK_INDEX_TYPE_NONE_KHR;
    bothGeo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    bothGeo.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    bothGeo.geometry.instances.data.deviceAddress = slot.instances.address;
    static const std::string s_none, s_what = "ray shadows scene";
    const int timer = BeginTiming(sharp, statsEnabled() ? s_what : s_none);
    constexpr VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    RtBarrier(kBuild | kCompute | VK_PIPELINE_STAGE_2_COPY_BIT, kBuild | kCompute);
    RtScene();
    RtBuild(rt.meshBlas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, meshGeo, meshCount);
    RtBuild(rt.bothTlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, bothGeo, rt.waterCount != 0u ? 3u : 2u);
    EndTiming(sharp, timer);
    push.pad = rt.surface ? 1u : 0u;
    RtPasses(1u, rt.bothTlas, slot, push);
    slot.value = NextValue(sharp);
    rt.shadowPictures += casters.empty() ? 0u : 1u;
    rt.cpuMs += msSince(t0);
}

// The picture's own triangles as a structure, once.
void RtScene()
{
    if (rt.built)
        return;
    rt.built = true;
    static const std::string s_none, s_what = "ray scene";
    const int timer = BeginTiming(sharp, statsEnabled() ? s_what : s_none);
    constexpr VkPipelineStageFlags2 kBuild = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    RtBarrier(kBuild | kCompute | VK_PIPELINE_STAGE_2_COPY_BIT, kBuild | kCompute);
    RtBuild(rt.blas, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, rt.blasGeo, rt.blasCount);
    EndTiming(sharp, timer);
}

void RtApply()
{
    rt.applied = true;
    const uint32_t world = static_cast<uint32_t>(rt.corners.size() / 9u), triangles = world + static_cast<uint32_t>(rt.bodies.size() / 9u);
    rt.odds += rt.odd;
    if (rt.odd > triangles) // most of it: the line is not what it was
        rt.lineKnown = false;
    rt.odd = 0u;
    if (!RtActive() || triangles < Rt::kMinTriangles)
        return;
    const auto t0 = Clock::now();
    // Depth against 1/distance: a straight line when these really are triangles seen by one camera.
    const double spread = rt.n * rt.sqq - rt.sq * rt.sq;
    const double zB = spread > 0.0 ? (rt.n * rt.sqz - rt.sq * rt.sz) / spread : 0.0, zA = (rt.sz - zB * rt.sq) / rt.n;
    const double error = std::sqrt(std::max(0.0, (rt.szz - 2.0 * zA * rt.sz - 2.0 * zB * rt.sqz + rt.n * zA * zA + 2.0 * zA * zB * rt.sq + zB * zB * rt.sqq) / rt.n));
    const GSGpuState &st = rt.state;
    const uint32_t w = st.scissor[1] - st.scissor[0] + 1u, h = st.scissor[3] >= st.scissor[2] ? st.scissor[3] - st.scissor[2] + 1u : 0u;
    if (!(zB > 0.0) || !(error < 4.0) || h == 0u || w > 1024u || h > 1024u)
    {
        rt.zA = zA, rt.zB = zB, rt.zError = error;
        ++rt.skipped;
        return;
    }
    Draw(); // what is queued lies under the shading
    VkAccelerationStructureGeometryKHR blasGeo, tlasGeo;
    if (!RtEnsure(triangles, static_cast<VkDeviceSize>(w) * h * 4u * 8u, blasGeo, tlasGeo))
        return;
    static const float s_radius = RtTune("PS2X_RT_RADIUS", 1.1f), s_strength = RtTune("PS2X_RT_STRENGTH", 0.9f), s_debug = RtTune("PS2X_RT_DEBUG", 0.0f);
    RtPush &push = rt.push;
    push = RtPush{};
    push.bodyStart = world;
    push.scale = scale, push.fbp = st.frame[0], push.fbw = std::max(st.frame[1], 1u), push.fpsm = st.frame[2];
    push.zbp = st.zbuf[0], push.zpsm = st.zbuf[1], push.x0 = st.scissor[0], push.y0 = st.scissor[2], push.w = w, push.h = h, push.debug = s_debug > 0.0f ? 1u : 0u;
    // The camera: 320 and 400 pixels at distance 1, measured from the game's own pictures (audits/ray_tracing/NOTES.md).
    push.focal[0] = 320.0f * static_cast<float>(w) / 512.0f * gsrt::g_viewX.load(std::memory_order_relaxed);
    push.focal[1] = 400.0f * static_cast<float>(h) / 448.0f * gsrt::g_viewY.load(std::memory_order_relaxed);
    push.centre[0] = static_cast<float>(st.scissor[0]) + static_cast<float>(w) * 0.5f;
    push.centre[1] = static_cast<float>(st.scissor[2]) + static_cast<float>(h) * 0.5f;
    push.zA = static_cast<float>(zA), push.zB = static_cast<float>(zB), push.radius = s_radius, push.strength = s_strength;

    rt.slot = (rt.slot + 1u) % static_cast<uint32_t>(rt.slots.size());
    Rt::Slot &slot = rt.slots[rt.slot];
    if (!Wait(sharp, slot.value))
        return;
    float *out = reinterpret_cast<float *>(slot.corners.b.mapped);
    for (const std::vector<float> *list : {&rt.corners, &rt.bodies})
        for (size_t i = 0; i < list->size(); i += 3u, out += 3u)
        {
            const float q = (*list)[i + 2u], distance = q > 0.0f ? 1.0f / q : push.zB / std::max(-q - push.zA, 1.0f);
            out[0] = ((*list)[i] - push.centre[0]) / push.focal[0] * distance;
            out[1] = ((*list)[i + 1u] - push.centre[1]) / push.focal[1] * distance;
            out[2] = distance;
        }
    VkAccelerationStructureInstanceKHR instance{};
    instance.transform.matrix[0][0] = instance.transform.matrix[1][1] = instance.transform.matrix[2][2] = 1.0f;
    instance.mask = 0xFFu;
    instance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    instance.accelerationStructureReference = rt.blas.address;
    std::memcpy(slot.instance.b.mapped, &instance, sizeof(instance));
    vmaFlushAllocation(gpu->vma, slot.corners.b.memory, 0, VK_WHOLE_SIZE);
    vmaFlushAllocation(gpu->vma, slot.instance.b.memory, 0, VK_WHOLE_SIZE);

    blasGeo.geometry.triangles.vertexData.deviceAddress = slot.corners.address;
    blasGeo.geometry.triangles.maxVertex = triangles * 3u - 1u;
    rt.blasGeo = blasGeo;
    rt.blasCount = triangles;
    rt.traced = true;
    if (gsrt::occlusion()) // else the first shadow or water that needs it builds the scene
    {
        RtScene();
        tlasGeo.geometry.instances.data.deviceAddress = slot.instance.address;
        RtBuild(rt.tlas, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tlasGeo, 1u);
        RtPasses(0u, rt.tlas, slot, push);
        rt.surface = true;
        slot.value = NextValue(sharp);
    }
    rt.lineKnown = rt.lineKnown || (error < 1.5 && triangles >= 1000u);
    ++rt.pictures;
    rt.triangles += triangles;
    rt.cpuMs += msSince(t0);
    rt.zA = zA, rt.zB = zB, rt.zError = error;
    if (rt.pictures % 100u == 0u) // before this picture's shadows
        RtReport();
}
