#include "Common.h"
#include "FileIO.h"
#include "../Syscalls/Sync.h"
#include "runtime/ee_scheduler.h"

namespace ps2_stubs
{
    void sceFsDbChk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceFsDbChk", rdram, ctx, runtime);
    }

    void sceFsIntrSigSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceFsIntrSigSema", rdram, ctx, runtime);
    }

    void sceFsSemExit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceFsSemExit", rdram, ctx, runtime);
    }

    void sceFsSemInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
                // Retail filesystem semaphore ID is stored at 0x0040DBCC.
        // Retail parameters: initial count=1, maximum count=1, attr=0, option=0.
        if (rdram == nullptr || ctx == nullptr || runtime == nullptr)
        {
            if (ctx != nullptr)
                SET_GPR_U32(ctx, 2, static_cast<uint32_t>(-1));
            return;
        }

        // Bind the EE context before creating the semaphore. The first syscall
        // binding initializes the scheduler and resets its kernel objects.
        runtime->eeScheduler().bindMainContextForSyscall(*ctx, rdram);

        constexpr uint32_t kFileSystemSemaphoreIdAddress = 0x0040DBCCu;
        uint8_t *idAddress = getMemPtr(rdram, kFileSystemSemaphoreIdAddress);
        if (idAddress == nullptr)
        {
            SET_GPR_U32(ctx, 2, static_cast<uint32_t>(-1));
            return;
        }

        int32_t semaphoreId = -1;
        std::memcpy(&semaphoreId, idAddress, sizeof(semaphoreId));

        if (semaphoreId == -1)
        {
            semaphoreId = runtime->eeScheduler().createSemaphore(1, 1, 0u, 0u);
            std::memcpy(idAddress, &semaphoreId, sizeof(semaphoreId));
        }

        SET_GPR_U32(ctx, 2, static_cast<uint32_t>(semaphoreId));
    }

    void sceFsSigSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
                // Retail trampoline loads the shared filesystem semaphore ID into a0
        // before invoking the existing EE SignalSema syscall handler.
        if (rdram == nullptr || ctx == nullptr || runtime == nullptr)
        {
            if (ctx != nullptr)
                SET_GPR_U32(ctx, 2, static_cast<uint32_t>(-1));
            return;
        }

        constexpr uint32_t kFileSystemSemaphoreIdAddress = 0x0040DBCCu;
        uint8_t *idAddress = getMemPtr(rdram, kFileSystemSemaphoreIdAddress);
        if (idAddress == nullptr)
        {
            SET_GPR_U32(ctx, 2, static_cast<uint32_t>(-1));
            return;
        }

        int32_t semaphoreId = -1;
        std::memcpy(&semaphoreId, idAddress, sizeof(semaphoreId));

        SET_GPR_U32(ctx, 4, static_cast<uint32_t>(semaphoreId));
        ps2_syscalls::SignalSema(rdram, ctx, runtime);
    }

    void close(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioClose(rdram, ctx, runtime);
    }

    void fstat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t statAddr = getRegU32(ctx, 5);
        if (uint8_t *statBuf = getMemPtr(rdram, statAddr))
        {
            std::memset(statBuf, 0, 128);
            setReturnS32(ctx, 0);
            return;
        }
        setReturnS32(ctx, -1);
    }

    void lseek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioLseek(rdram, ctx, runtime);
    }

    void open(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioOpen(rdram, ctx, runtime);
    }

    void read(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioRead(rdram, ctx, runtime);
    }

    void sceClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioClose(rdram, ctx, runtime);
    }

    void sceFsInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceFsReset(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceIoctl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t cmd = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t argAddr = getRegU32(ctx, 6);

        // HTCI wait paths poll sceIoctl(fd, 1, &state) and expect state to move
        // away from 1 once host-side I/O is no longer busy.
        if (cmd == 1 && argAddr != 0u)
        {
            uint8_t *argPtr = getMemPtr(rdram, argAddr);
            if (!argPtr)
            {
                setReturnS32(ctx, -1);
                return;
            }

            const uint32_t ready = 0u;
            std::memcpy(argPtr, &ready, sizeof(ready));
        }

        setReturnS32(ctx, 0);
    }

    void sceLseek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioLseek(rdram, ctx, runtime);
    }

    void sceOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioOpen(rdram, ctx, runtime);
    }

    void sceRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioRead(rdram, ctx, runtime);
    }

    void sceWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioWrite(rdram, ctx, runtime);
    }

    void stat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t statAddr = getRegU32(ctx, 5);
        uint8_t *statBuf = getMemPtr(rdram, statAddr);
        if (!statBuf)
        {
            setReturnS32(ctx, -1);
            return;
        }

        // Minimal fake stat payload: zeroed structure indicates a valid, readable file.
        std::memset(statBuf, 0, 128);
        setReturnS32(ctx, 0);
    }

    void write(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2_syscalls::fioWrite(rdram, ctx, runtime);
    }

    void cvFsSetDefDev(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static int logCount = 0;
        if (logCount < 8)
        {
            RUNTIME_LOG("ps2_stub cvFsSetDefDev");
            ++logCount;
        }
        setReturnS32(ctx, 0);
    }
}
