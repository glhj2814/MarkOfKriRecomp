#pragma once

// VIF1 + VU1 on a worker thread, in the spirit of PCSX2's MTVU. The game turns it on, eagerly
// (enableByDefault(), PS2Runtime::run); off in tests and tools. PS2X_MTVU=0/1/2 forces it off/on/eager everywhere.
//
// A VIF1 DMA kick hands the (already copied) transfer to the worker and returns, so guest EE
// code keeps running while VU1 executes. The DMA completion (D_STAT, CHCR.STR, the DMAC
// interrupt) is applied on the EE thread: either when the worker's EeEventType::Dmac event is
// processed, or earlier when the EE touches state the worker owns (DMA/VIF/GIF/GS registers,
// VU1 memory, vblank), which first waits for the worker to go idle.
//
// PS2X_MTVU=2 ("eager", as PCSX2 does it): the transfer counts as done as soon as it has been copied, exactly
// what the EE sees without a worker, and any number of VIF1 and GIF transfers queue up in kick order. The EE
// waits only when it touches state the worker owns (VIF1/GIF/GS registers, FIFOs, VU1 memory) and at vblank.
//
// Internal to the runtime library; not included by generated code.

#include <cstdint>
#include <functional>

class PS2Memory;

namespace ps2mtvu
{
    // PS2X_MTVU if set, else whether enableByDefault() was called. Must not change while a
    // transfer is queued: the runtime calls enableByDefault() before guest code starts.
    bool enabled();
    bool eager(); // PS2X_MTVU=2, or unset after enableByDefault()
    void enableByDefault();

    // True on the worker thread.
    bool onWorker();

    // Wait for the worker to finish everything queued, then apply pending completions.
    // No-op on the worker thread or when nothing was ever queued.
    void sync(const char *why = "other");

    // Apply completions of finished work without waiting (EE thread, Dmac event).
    void finishCompleted();

    // EE thread hooks installed by the runtime.
    void setNotify(std::function<void()> notify);                  // post the Dmac event
    void setFbrstSource(std::function<uint32_t()> source);         // read VU0 FBRST at kick time
    void setVpuStatSink(std::function<void(bool d, bool t)> sink); // apply VU1 D/T stop to VPU_STAT

    // Eager mode: GIF packets leave the VU1 worker in arbitration order for a second thread, which runs the GS
    // front end (register writes, primitive assembly). sync() waits for both. PS2X_GIF_STAGE=0 turns it off.
    void setGifProcess(std::function<void(const uint8_t *, uint32_t)> process);
    void processGif(const uint8_t *data, uint32_t sizeBytes); // hands over from the worker, else runs here

    // Worker side: FBRST captured when the running job was kicked, and the VU1 stop reason.
    uint32_t workerFbrst();
    void recordVu1Stop(bool stoppedByD, bool stoppedByT);
}
