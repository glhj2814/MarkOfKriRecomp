// The parts of GSCpuBackend high frame rates need (runtime/mok_high_fps.h). Included by gs_cpu_backend.cpp.

// GS thread of the game's renderer. Primitive and upload data is moved out of the command, which is done with it.
void GSCpuBackend::TapHighFps(Command &command)
{
    switch (command.kind)
    {
    case Command::Kind::Submit:
        mokhfps::tapPrim(command.batch);
        break;
    case Command::Kind::SubmitMany:
        mokhfps::tapPrims(std::move(command.data));
        break;
    case Command::Kind::LoadClut:
        mokhfps::tapLoadClut(command.tex0, command.texclut);
        break;
    case Command::Kind::BeginTransfer:
        mokhfps::tapTransfer(command.transfer);
        break;
    case Command::Kind::UploadImage:
        mokhfps::tapUpload(std::move(command.data));
        break;
    case Command::Kind::TextureFlush:
        mokhfps::tapTextureFlush();
        break;
    case Command::Kind::ClearFramebuffer:
        mokhfps::tapClear(command.context, command.args[0]);
        break;
    case Command::Kind::WriteVram:
        mokhfps::tapWriteVram(command.args);
        break;
    case Command::Kind::CaptureFrame:
        if (mokhfps::tapCapture(command.display, m_gpu ? m_gpu->Scale() : 1u, g_hiAniso.load()))
        {
            GSSecondaryState state;
            CopySecondaryState(state);
            mokhfps::giveState(std::move(state));
        }
        break;
    }
}

void GSCpuBackend::CopySecondaryState(GSSecondaryState &out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Readback);
    ResolveDeferredClut();
    GpuCpuReadAll();
    if (m_vram)
        out.vram.assign(m_vram, m_vram + m_vramSize);
    out.clut = m_clut;
    out.clutCbp = m_clutCbp;
    out.transfer = m_transfer;
    out.transferState = m_transferState;
    out.uploadCarry = m_uploadCarry;
    out.uploadCarryBytes = m_uploadCarryBytes;
}

void GSCpuBackend::LoadSecondaryState(const GSSecondaryState &in)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushPendingUnlocked(FlushReason::Readback);
    if (g_deferredCluts[1].owner == this)
        g_deferredCluts[1].count = 0u;
    if (m_vram && in.vram.size() == m_vramSize)
    {
        if (m_gpu)
        {
            m_gpu->CpuReplace(0u, 512u); // every byte is about to be replaced: nothing to read back
            m_gpu->CpuWrite(0u, 512u);
        }
        std::memcpy(m_vram, in.vram.data(), in.vram.size());
    }
    m_clut = in.clut;
    m_clutCbp = in.clutCbp;
    m_clutGeneration = nextClutGeneration();
    m_transfer = in.transfer;
    m_transferState = in.transferState;
    m_uploadCarry = in.uploadCarry;
    m_uploadCarryBytes = in.uploadCarryBytes;
    m_texturePageCache.Invalidate();
}

bool GSCpuBackend::StartSecondary(uint8_t *vram, uint32_t vramSize)
{
    m_secondary = true;
    m_gpuWanted = true;
    m_rasterParticipants = 1u;
    InitializeNow(vram, vramSize);
    return m_gpu != nullptr;
}

bool GSCpuBackend::SecondaryResolve(const GSPresentationRequest &display, uint32_t ringWidth, uint32_t ringHeight,
                                    const std::function<int(uint32_t)> &pickSlot, SecondaryPicture &out, uint32_t body)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    uint32_t bp = 0u, bw = 0u, psm = 0u, ox = 0u, oy = 0u, w = 0u, h = 0u, src = 0u;
    if (!m_gpu || m_gpu->Scale() <= 1u || !hiResDisplaySource(display, bp, bw, psm, ox, oy, w, h, src))
        return false;
    const uint32_t S = m_gpu->Scale();
    // The same size as the game's own ring, so that the window can hold both as one.
    if (!m_gpu->EnsureShareRing(std::max(w * S, ringWidth), std::max(h * S, ringHeight)))
        return false;
    GSGpuRaster::ShareInfo info;
    if (!m_gpu->GetShareInfo(info))
        return false;
    out.slot = pickSlot(info.generation);
    out.ringGen = info.generation;
    out.width = w * S;
    out.height = h * S;
    return out.slot >= 0 && m_gpu->ResolveBodyToSlot(body, static_cast<uint32_t>(out.slot), psm, bp, bw, ox, oy, w, h, out.fence);
}
