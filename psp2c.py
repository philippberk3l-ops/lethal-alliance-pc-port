#!/usr/bin/env python3
"""
psp2c.py - static recompiler for PSP games (MIPS Allegrex -> C).

Reads a program (an ELF such as STARWARS_PSP.PRX or BOOT.BIN) straight out of
your own ISO and translates its machine code into C, one C function per game
function. The C compiles against runtime/runtime.h; the runtime stands in for
the PSP's system calls, screen, controls, sound and GE graphics chip.

Usage:
    python psp2c.py GAME.iso                              show the program's layout
    python psp2c.py GAME.iso -o out                       write C files into "out"
    python psp2c.py GAME.iso --elf /PSP_GAME/SYSDIR/BOOT.BIN -o boot_c
    python psp2c.py GAME.iso -o out --learned native_learned.txt
"""
import argparse
import collections
import hashlib
import os
import re
import struct
import sys
import zlib

GAME_ELF = "/PSP_GAME/USRDIR/SYSTEM/STARWARS_PSP.PRX"

# ------------------------------------------------------------------ ISO 9660

class Iso:
    """Reads files out of a PSP UMD image. Paths are matched without case."""

    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        pvd = self.sector(16)
        if pvd[1:6] != b"CD001":
            raise ValueError(f"{path} is not an ISO 9660 image")
        root = pvd[156:156 + 34]
        self.files = {}
        self._walk(struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0], "")

    def sector(self, n, count=1):
        self.f.seek(n * 2048)
        return self.f.read(2048 * count)

    def _walk(self, lba, size, path):
        data = self.sector(lba, (size + 2047) // 2048)
        off = 0
        while off < size:
            ln = data[off]
            if ln == 0:
                off = (off // 2048 + 1) * 2048
                continue
            rec = data[off:off + ln]
            off += ln
            elba, esz = struct.unpack_from("<I", rec, 2)[0], struct.unpack_from("<I", rec, 10)[0]
            name = rec[33:33 + rec[32]]
            if name in (b"\x00", b"\x01"):
                continue
            p = path + "/" + name.decode("ascii", "replace").split(";")[0]
            if rec[25] & 2:
                self._walk(elba, esz, p)
            else:
                self.files[p.upper()] = (elba, esz)

    def read(self, path):
        lba, size = self.files["/" + path.replace("\\", "/").strip("/").upper()]
        self.f.seek(lba * 2048)
        return self.f.read(size)

# ------------------------------------------------------------------ ELF / PRX

# SDK function names. A PSP import is named by its NID: the first four bytes of
# the SHA-1 of the function's name, read little-endian. Names are matched by
# hashing, so a wrong or missing name can never bind the wrong function.
SDK_NAMES = """
sceUtilitySavedataInitStart sceUtilitySavedataGetStatus sceUtilitySavedataShutdownStart sceUtilitySavedataUpdate
sceUtilityMsgDialogInitStart sceUtilityMsgDialogGetStatus sceUtilityMsgDialogShutdownStart sceUtilityMsgDialogUpdate
sceUtilityGetSystemParamInt sceUtilityGetSystemParamString sceUtilityOskInitStart sceUtilityOskGetStatus
sceUtilityOskShutdownStart sceUtilityOskUpdate sceUtilityNetconfInitStart sceUtilityNetconfGetStatus
sceUtilityNetconfShutdownStart sceUtilityNetconfUpdate sceUtilityLoadModule sceUtilityUnloadModule
sceUtilityLoadNetModule sceUtilityUnloadNetModule sceUtilityLoadAvModule sceUtilityUnloadAvModule
sceUtilityLoadUsbModule sceUtilityGameSharingInitStart sceUtilityGameSharingGetStatus
sceUtilityGameSharingShutdownStart sceUtilityGameSharingUpdate sceUtilitySetSystemParamInt
scePowerSetClockFrequency scePowerGetCpuClockFrequency scePowerGetBusClockFrequency scePowerRegisterCallback
scePowerUnregisterCallback scePowerGetBatteryLifePercent scePowerIsBatteryCharging scePowerIsPowerOnline
scePowerSetCpuClockFrequency scePowerSetBusClockFrequency scePowerGetCpuClockFrequencyInt scePowerTick
scePowerLock scePowerUnlock scePowerIsBatteryExist scePowerGetBatteryLifeTime scePowerIsLowBattery scePowerGetBatteryTemp
sceRtcGetCurrentTick sceRtcGetCurrentClock sceRtcGetCurrentClockLocalTime sceRtcGetTickResolution sceRtcSetTick
sceRtcGetTick sceRtcConvertUtcToLocalTime sceRtcGetDayOfWeek sceRtcGetDaysInMonth sceRtcTickAddSeconds
sceRtcTickAddMicroseconds sceRtcCompareTick sceRtcSetDosTime sceRtcGetDosTime sceRtcGetTime_t sceRtcSetTime_t
sceRtcIsLeapYear sceRtcCheckValid
sceUmdActivate sceUmdDeactivate sceUmdGetDriveStat sceUmdWaitDriveStat sceUmdWaitDriveStatWithTimer
sceUmdWaitDriveStatCB sceUmdCheckMedium sceUmdRegisterUMDCallBack sceUmdUnRegisterUMDCallBack sceUmdGetErrorStat
sceUmdGetDiscInfo sceUmdCancelWaitDriveStat
sceAudioOutput sceAudioOutputBlocking sceAudioOutputPanned sceAudioOutputPannedBlocking sceAudioChReserve
sceAudioChRelease sceAudioGetChannelRestLen sceAudioGetChannelRestLength sceAudioSetChannelDataLen
sceAudioChangeChannelConfig sceAudioChangeChannelVolume sceAudioSRCChReserve sceAudioSRCChRelease
sceAudioSRCOutputBlocking sceAudioOutput2Reserve sceAudioOutput2Release sceAudioOutput2OutputBlocking
sceAudioOutput2GetRestSample sceAudioOutput2ChangeLength sceAudioOneshotOutput sceAudioInputBlocking
sceAudioGetInputLength sceAudioWaitInputEnd sceAudioInputInit sceAudioPollInputEnd sceAudioInput sceAudioSetVolumeOffset
sceCtrlSetSamplingCycle sceCtrlGetSamplingCycle sceCtrlSetSamplingMode sceCtrlGetSamplingMode sceCtrlPeekBufferPositive
sceCtrlPeekBufferNegative sceCtrlReadBufferPositive sceCtrlReadBufferNegative sceCtrlPeekLatch sceCtrlReadLatch
sceCtrlSetIdleCancelThreshold sceCtrlGetIdleCancelThreshold
sceDisplaySetMode sceDisplayGetMode sceDisplaySetFrameBuf sceDisplayGetFrameBuf sceDisplayWaitVblankStart
sceDisplayWaitVblankStartCB sceDisplayWaitVblank sceDisplayWaitVblankCB sceDisplayGetVcount sceDisplayIsVblank
sceDisplayGetCurrentHcount sceDisplayGetAccumulatedHcount sceDisplayGetFramePerSec sceDisplayIsForeground
sceDisplayGetBrightness sceDisplaySetHoldMode sceDisplayAdjustAccumulatedHcount sceDisplayIsVsync
sceDisplaySetResumeMode sceDisplayGetResumeMode sceDisplayGetVblankRest
sceGeEdramGetAddr sceGeEdramGetSize sceGeListEnQueue sceGeListEnQueueHead sceGeListDeQueue sceGeListSync sceGeDrawSync
sceGeListUpdateStallAddr sceGeSetCallback sceGeUnsetCallback sceGeSaveContext sceGeRestoreContext sceGeGetCmd
sceGeGetMtx sceGeBreak sceGeContinue sceGeGetStack sceGeEdramSetAddrTranslation
sceKernelLoadModule sceKernelLoadModuleByID sceKernelStartModule sceKernelStopModule sceKernelUnloadModule
sceKernelSelfStopUnloadModule sceKernelStopUnloadSelfModule sceKernelGetModuleIdList sceKernelQueryModuleInfo
sceKernelGetModuleId sceKernelGetModuleIdByAddress sceKernelLoadModuleMs sceKernelLoadModuleBufferUsbWlan
sceKernelGetModuleGPByAddress
sceIoOpen sceIoOpenAsync sceIoClose sceIoCloseAsync sceIoRead sceIoReadAsync sceIoWrite sceIoWriteAsync sceIoLseek
sceIoLseekAsync sceIoLseek32 sceIoLseek32Async sceIoRemove sceIoMkdir sceIoRmdir sceIoChdir sceIoRename sceIoDopen
sceIoDread sceIoDclose sceIoDevctl sceIoIoctl sceIoIoctlAsync sceIoGetstat sceIoChstat sceIoWaitAsync sceIoWaitAsyncCB
sceIoPollAsync sceIoGetAsyncStat sceIoCancel sceIoAssign sceIoUnassign sceIoSync sceIoChangeAsyncPriority
sceIoSetAsyncCallback sceIoGetDevType sceIoGetFdList
sceKernelCpuSuspendIntr sceKernelCpuResumeIntr sceKernelCpuResumeIntrWithSync sceKernelIsCpuIntrSuspended
sceKernelIsCpuIntrEnable sceKernelMemcpy sceKernelMemset sceKernelLockLwMutex sceKernelUnlockLwMutex
sceKernelTryLockLwMutex sceKernelLockLwMutexCB sceKernelReferLwMutexStatus
sceKernelExitGame sceKernelRegisterExitCallback sceKernelLoadExec sceKernelExitGameWithStatus
sceKernelStdin sceKernelStdout sceKernelStderr sceKernelStdioRead sceKernelStdioWrite sceKernelStdioOpen
sceKernelStdioClose sceKernelStdioSendChar sceKernelStdioLseek
sceKernelAllocPartitionMemory sceKernelFreePartitionMemory sceKernelGetBlockHeadAddr sceKernelTotalFreeMemSize
sceKernelMaxFreeMemSize sceKernelDevkitVersion sceKernelPrintf sceKernelSetCompiledSdkVersion
sceKernelSetCompilerVersion sceKernelGetCompiledSdkVersion sceKernelSetUsersystemLibWork sceKernelQueryMemoryInfo
sceKernelCreateThread sceKernelDeleteThread sceKernelStartThread sceKernelExitThread sceKernelExitDeleteThread
sceKernelTerminateThread sceKernelTerminateDeleteThread sceKernelSuspendDispatchThread sceKernelResumeDispatchThread
sceKernelChangeCurrentThreadAttr sceKernelChangeThreadPriority sceKernelRotateThreadReadyQueue
sceKernelReleaseWaitThread sceKernelGetThreadId sceKernelGetThreadCurrentPriority sceKernelGetThreadExitStatus
sceKernelCheckThreadStack sceKernelGetThreadStackFreeSize sceKernelReferThreadStatus sceKernelReferThreadRunStatus
sceKernelSleepThread sceKernelSleepThreadCB sceKernelWakeupThread sceKernelCancelWakeupThread sceKernelSuspendThread
sceKernelResumeThread sceKernelWaitThreadEnd sceKernelWaitThreadEndCB sceKernelDelayThread sceKernelDelayThreadCB
sceKernelDelaySysClockThread sceKernelDelaySysClockThreadCB sceKernelCreateSema sceKernelDeleteSema
sceKernelSignalSema sceKernelWaitSema sceKernelWaitSemaCB sceKernelPollSema sceKernelCancelSema
sceKernelReferSemaStatus sceKernelCreateEventFlag sceKernelDeleteEventFlag sceKernelSetEventFlag
sceKernelClearEventFlag sceKernelWaitEventFlag sceKernelWaitEventFlagCB sceKernelPollEventFlag
sceKernelCancelEventFlag sceKernelReferEventFlagStatus sceKernelCreateMbx sceKernelDeleteMbx sceKernelSendMbx
sceKernelReceiveMbx sceKernelReceiveMbxCB sceKernelPollMbx sceKernelCancelReceiveMbx sceKernelReferMbxStatus
sceKernelCreateMsgPipe sceKernelDeleteMsgPipe sceKernelSendMsgPipe sceKernelSendMsgPipeCB sceKernelTrySendMsgPipe
sceKernelReceiveMsgPipe sceKernelReceiveMsgPipeCB sceKernelTryReceiveMsgPipe sceKernelCancelMsgPipe
sceKernelReferMsgPipeStatus sceKernelCreateVpl sceKernelDeleteVpl sceKernelAllocateVpl sceKernelAllocateVplCB
sceKernelTryAllocateVpl sceKernelFreeVpl sceKernelCancelVpl sceKernelReferVplStatus sceKernelCreateFpl
sceKernelDeleteFpl sceKernelAllocateFpl sceKernelAllocateFplCB sceKernelTryAllocateFpl sceKernelFreeFpl
sceKernelCancelFpl sceKernelReferFplStatus sceKernelCreateCallback sceKernelDeleteCallback sceKernelNotifyCallback
sceKernelCancelCallback sceKernelGetCallbackCount sceKernelCheckCallback sceKernelReferCallbackStatus
sceKernelCreateAlarm sceKernelSetAlarm sceKernelSetSysClockAlarm sceKernelCancelAlarm sceKernelReferAlarmStatus
sceKernelCreateVTimer sceKernelDeleteVTimer sceKernelGetVTimerBase sceKernelGetVTimerBaseWide
sceKernelGetVTimerTime sceKernelGetVTimerTimeWide sceKernelSetVTimerTime sceKernelSetVTimerTimeWide
sceKernelStartVTimer sceKernelStopVTimer sceKernelSetVTimerHandler sceKernelSetVTimerHandlerWide
sceKernelCancelVTimerHandler sceKernelReferVTimerStatus sceKernelGetSystemTimeLow sceKernelGetSystemTimeWide
sceKernelGetSystemTime sceKernelUSec2SysClock sceKernelUSec2SysClockWide sceKernelSysClock2USec
sceKernelSysClock2USecWide sceKernelReferSystemStatus sceKernelGetThreadmanIdList sceKernelGetThreadmanIdType
sceKernelCreateLwMutex sceKernelDeleteLwMutex sceKernelExtendThreadStack sceKernelCreateMutex
sceKernelDeleteMutex sceKernelLockMutex sceKernelLockMutexCB sceKernelTryLockMutex sceKernelUnlockMutex
sceKernelReferMutexStatus sceKernelCancelMutex _sceKernelReturnFromCallback sceKernelDonateWakeupThread
sceKernelRegisterThreadEventHandler sceKernelReleaseThreadEventHandler
sceKernelLibcTime sceKernelLibcClock sceKernelLibcGettimeofday sceKernelDcacheWritebackAll
sceKernelDcacheWritebackInvalidateAll sceKernelDcacheWritebackRange sceKernelDcacheWritebackInvalidateRange
sceKernelDcacheInvalidateRange sceKernelIcacheInvalidateAll sceKernelIcacheInvalidateRange
sceKernelUtilsMt19937Init sceKernelUtilsMt19937UInt sceKernelUtilsMd5Digest sceKernelUtilsSha1Digest
sceKernelGetGPI sceKernelSetGPO
sceKernelPowerLock sceKernelPowerUnlock sceKernelPowerTick sceKernelVolatileMemLock sceKernelVolatileMemTryLock
sceKernelVolatileMemUnlock
sceDmacMemcpy sceDmacTryMemcpy
sceMpegInit sceMpegFinish sceMpegQueryMemSize sceMpegCreate sceMpegDelete sceMpegRegistStream sceMpegUnRegistStream
sceMpegMallocAvcEsBuf sceMpegFreeAvcEsBuf sceMpegQueryStreamOffset sceMpegQueryStreamSize sceMpegInitAu
sceMpegChangeGetAuMode sceMpegChangeGetAvcAuMode sceMpegGetAvcAu sceMpegGetAtracAu sceMpegGetPcmAu
sceMpegAvcDecodeMode sceMpegAvcDecode sceMpegAvcDecodeStop sceMpegAvcDecodeFlush sceMpegAvcDecodeDetail
sceMpegAvcDecodeYCbCr sceMpegAvcDecodeStopYCbCr sceMpegAtracDecode sceMpegRingbufferQueryMemSize
sceMpegRingbufferConstruct sceMpegRingbufferDestruct sceMpegRingbufferPut sceMpegRingbufferAvailableSize
sceMpegFlushAllStream sceMpegFlushStream sceMpegQueryAtracEsSize sceMpegQueryPcmEsSize sceMpegQueryUserdataEsSize
sceMpegAvcCsc sceMpegAvcQueryYCbCrSize sceMpegAvcInitYCbCr sceMpegAvcCopyYCbCr sceMpegAvcConvertToYuv420
sceMpegGetAvcEsAu sceMpegNextAvcRpAu
__sceSasInit __sceSasCore __sceSasCoreWithMix __sceSasSetVoice __sceSasSetVoicePCM __sceSasSetKeyOn __sceSasSetKeyOff
__sceSasSetPause __sceSasGetPauseFlag __sceSasSetVolume __sceSasSetPitch __sceSasSetNoise __sceSasSetADSR
__sceSasSetADSRmode __sceSasSetSL __sceSasSetSimpleADSR __sceSasGetEnvelopeHeight __sceSasGetEndFlag __sceSasRevType
__sceSasRevParam __sceSasRevEVOL __sceSasRevVON __sceSasGetOutputmode __sceSasSetOutputmode __sceSasSetGrain
__sceSasGetGrain __sceSasSetTrianglarWave __sceSasSetSteepWave __sceSasGetAllEnvelopeHeights
sceNetInit sceNetTerm sceNetGetLocalEtherAddr sceNetFreeThreadinfo sceNetThreadAbort sceNetEtherNtostr
sceNetEtherStrton sceNetGetMallocStat
sceNetAdhocInit sceNetAdhocTerm sceNetAdhocPdpCreate sceNetAdhocPdpDelete sceNetAdhocPdpSend sceNetAdhocPdpRecv
sceNetAdhocGetPdpStat sceNetAdhocPtpOpen sceNetAdhocPtpListen sceNetAdhocPtpAccept sceNetAdhocPtpConnect
sceNetAdhocPtpSend sceNetAdhocPtpRecv sceNetAdhocPtpClose sceNetAdhocPtpFlush sceNetAdhocGetPtpStat
sceNetAdhocPollSocket sceNetAdhocSetSocketAlert sceNetAdhocGetSocketAlert
sceNetAdhocMatchingInit sceNetAdhocMatchingTerm sceNetAdhocMatchingCreate sceNetAdhocMatchingDelete
sceNetAdhocMatchingStart sceNetAdhocMatchingStop sceNetAdhocMatchingSelectTarget sceNetAdhocMatchingCancelTarget
sceNetAdhocctlInit sceNetAdhocctlTerm sceNetAdhocctlConnect sceNetAdhocctlCreate sceNetAdhocctlJoin
sceNetAdhocctlScan sceNetAdhocctlDisconnect sceNetAdhocctlAddHandler sceNetAdhocctlDelHandler
sceNetAdhocctlGetState sceNetAdhocctlGetAdhocId sceNetAdhocctlGetPeerList sceNetAdhocctlGetPeerInfo
sceNetAdhocctlGetAddrByName sceNetAdhocctlGetNameByAddr sceNetAdhocctlGetParameter sceNetAdhocctlGetScanInfo
sceWlanGetEtherAddr sceWlanDevIsPowerOn sceWlanGetSwitchState
"""

def nid_of(name):
    return struct.unpack("<I", hashlib.sha1(name.encode()).digest()[:4])[0]

NID_NAMES = {nid_of(n): n for n in SDK_NAMES.split()}


class Elf:
    """A PSP program: a little-endian MIPS ELF with one PT_LOAD segment and the
    module info block (imports and exports) that the PSP's loader reads."""

    def __init__(self, data, name):
        if data[:4] != b"\x7fELF":
            raise ValueError(f"{name} is not a plain ELF (encrypted ~PSP files are not supported)")
        self.name = name
        self.raw = data
        self.crc = zlib.crc32(data) & 0xFFFFFFFF
        e_type, e_machine = struct.unpack_from("<HH", data, 16)
        if e_machine != 8:
            raise ValueError(f"{name} is not MIPS code")
        if e_type != 2:
            raise ValueError(f"{name} is relocatable (type {e_type:#x}); only fixed-address programs are supported")
        self.entry, phoff, shoff = struct.unpack_from("<III", data, 24)
        phnum = struct.unpack_from("<H", data, 44)[0]
        shnum, shstrndx = struct.unpack_from("<HH", data, 48)
        loads = []
        for i in range(phnum):
            p = struct.unpack_from("<8I", data, phoff + i * 32)
            if p[0] == 1:
                loads.append(p)
        if not loads:
            raise ValueError("no loadable segment")
        self.base = min(p[2] for p in loads)
        self.memsz = max(p[2] + p[5] for p in loads) - self.base
        self.image = bytearray(self.memsz)
        for p in loads:
            self.image[p[2] - self.base:p[2] - self.base + p[4]] = data[p[1]:p[1] + p[4]]
        # The PSP keeps the module info's file offset in the first segment's paddr.
        mi_off = loads[0][3]
        self.module_info_addr = loads[0][2] + mi_off - loads[0][1]

        self.sections = []
        if shoff and shnum:
            secs = [struct.unpack_from("<10I", data, shoff + i * 40) for i in range(shnum)]
            st = secs[shstrndx]
            for s in secs:
                nm = data[st[4] + s[0]:data.index(b"\0", st[4] + s[0])].decode()
                if s[3] and s[5]:
                    self.sections.append((nm, s[1], s[2], s[3], s[5]))  # name, type, flags, addr, size
        exec_secs = [(a, a + n) for (nm, t, fl, a, n) in self.sections if fl & 4 and t == 1]
        if not exec_secs:
            raise ValueError("no code sections")
        self.text_ranges = sorted(exec_secs)
        self.text_lo = min(a for a, b in exec_secs)
        self.text_hi = max(b for a, b in exec_secs)
        self.data_ranges = sorted((a, a + n) for (nm, t, fl, a, n) in self.sections
                                  if not fl & 4 and t == 1 and fl & 2)

        mi = self.module_info_addr - self.base
        attr, ver = struct.unpack_from("<HH", self.image, mi)
        self.module_name = self.image[mi + 4:mi + 32].split(b"\0")[0].decode("ascii", "replace")
        self.gp, ent, ent_end, stub, stub_end = struct.unpack_from("<5I", self.image, mi + 32)
        self.imports = []      # (stub address, library, nid, name)
        a = stub
        while a < stub_end:
            lname, v, at, entlen, nvar, nfunc, nids, funcs = struct.unpack_from("<IHHBBHII", self.image, a - self.base)
            lib = self.cstr(lname)
            for k in range(nfunc):
                nid = self.u32(nids + 4 * k)
                self.imports.append((funcs + 8 * k, lib, nid, NID_NAMES.get(nid, f"{lib}_{nid:08X}")))
            a += entlen * 4
        self.exports = []      # function addresses the module exports (module_start etc.)
        a = ent
        while a < ent_end:
            lname, v, at, entlen, nvar, nfunc, table = struct.unpack_from("<IHHBBHI", self.image, a - self.base)
            for k in range(nfunc):
                self.exports.append(self.u32(table + 4 * (nfunc + nvar) + 4 * k))
            a += entlen * 4

    def u32(self, addr):
        return struct.unpack_from("<I", self.image, addr - self.base)[0]

    def cstr(self, addr):
        o = addr - self.base
        return self.image[o:self.image.index(b"\0", o)].decode("ascii", "replace")

    def in_text(self, a):
        return any(lo <= a < hi for lo, hi in self.text_ranges)

    def word(self, a):
        return struct.unpack_from("<I", self.image, a - self.base)[0]

# ------------------------------------------------------------------ decoding

def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v & 0x8000 else v

def R(n):
    return "0u" if n == 0 else f"c->r[{n}]"

def S(n):
    return f"(s32){R(n)}"

JR_RA = 0x03E00008
NOP = 0

def branch_info(pc, w):
    """Describe a control-flow instruction: (kind, target, link, likely).
    kind: 'b' conditional/unconditional relative branch, 'j' absolute jump,
          'jr' register jump, None for ordinary instructions."""
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    rel = (pc + 4 + (s16(w) << 2)) & 0xFFFFFFFF
    if op == 0:
        fn = w & 63
        if fn == 8:
            return ("jr", None, False, False)
        if fn == 9:
            return ("jalr", None, True, False)
        return None
    if op == 1:
        if rt in (0, 1, 2, 3):
            return ("b", rel, False, rt >= 2)
        if rt in (0x10, 0x11, 0x12, 0x13):
            return ("b", rel, True, rt >= 0x12)
        return None
    if op in (2, 3):
        return ("j", ((pc + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2), op == 3, False)
    if op in (4, 5, 6, 7):
        return ("b", rel, False, False)
    if op in (0x14, 0x15, 0x16, 0x17):
        return ("b", rel, False, True)
    if op == 0x11 and rs == 8:
        return ("b", rel, False, bool(rt & 2))
    if op == 0x12 and rs == 8:
        return ("b", rel, False, bool((w >> 17) & 1))
    return None


def branch_cond(pc, w):
    """C expression that is true when the branch at pc is taken."""
    op = w >> 26
    rs, rt = (w >> 21) & 31, (w >> 16) & 31
    if op == 1:
        k = rt & 3
        return f"{S(rs)} < 0" if k in (0, 2) else f"{S(rs)} >= 0"
    if op in (4, 0x14):
        return "1" if rs == rt else f"{R(rs)} == {R(rt)}"
    if op in (5, 0x15):
        return f"{R(rs)} != {R(rt)}"
    if op in (6, 0x16):
        return f"{S(rs)} <= 0"
    if op in (7, 0x17):
        return f"{S(rs)} > 0"
    if op == 0x11:
        return "c->fpcond" if rt & 1 else "!c->fpcond"
    if op == 0x12:
        imm3 = (w >> 18) & 7
        tf = (w >> 16) & 1
        return f"((c->vfpu_cc >> {imm3}) & 1) == {tf}"
    return "1"


FCMP = {}
for _cond in range(16):
    parts = []
    if _cond & 1:
        parts.append("isnan(a) || isnan(b)")
    if _cond & 2:
        parts.append("a == b")
    if _cond & 4:
        parts.append("a < b")
    FCMP[_cond] = " || ".join(parts) if parts else "0"


class Translator:
    def __init__(self, elf):
        self.elf = elf
        self.unknown = collections.Counter()
        self.vfpu_ops = collections.Counter()

    def ea(self, base, off):
        if base == 0:
            return f"0x{off & 0xFFFFFFFF:X}u"
        return f"{R(base)} + {off}u" if off >= 0 else f"{R(base)} - {-off}u"

    def plain(self, pc, w):
        """C statements for one instruction that is not a branch or jump."""
        op = w >> 26
        rs, rt, rd = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        sa, fn = (w >> 6) & 31, w & 63
        imm, simm = w & 0xFFFF, s16(w)
        D = lambda reg, expr: "" if reg == 0 else f"c->r[{reg}] = {expr};"
        if w == 0:
            return ""
        if op == 0:
            if fn == 0: return D(rd, f"{R(rt)} << {sa}")
            if fn == 2: return D(rd, f"ROTR({R(rt)}, {sa})" if rs & 1 else f"{R(rt)} >> {sa}")
            if fn == 3: return D(rd, f"(u32)({S(rt)} >> {sa})")
            if fn == 4: return D(rd, f"{R(rt)} << ({R(rs)} & 31)")
            if fn == 6: return D(rd, f"ROTR({R(rt)}, {R(rs)} & 31)" if sa & 1 else f"{R(rt)} >> ({R(rs)} & 31)")
            if fn == 7: return D(rd, f"(u32)({S(rt)} >> ({R(rs)} & 31))")
            if fn == 0xA: return "" if rd == 0 else f"if ({R(rt)} == 0) c->r[{rd}] = {R(rs)};"
            if fn == 0xB: return "" if rd == 0 else f"if ({R(rt)} != 0) c->r[{rd}] = {R(rs)};"
            if fn == 0xC: return f"rt_syscall(c, 0x{pc:08X}u, {(w >> 6) & 0xFFFFF});"
            if fn == 0xD: return f"rt_break(c, 0x{pc:08X}u);"
            if fn == 0xF: return ""
            if fn == 0x10: return D(rd, "c->hi")
            if fn == 0x11: return f"c->hi = {R(rs)};"
            if fn == 0x12: return D(rd, "c->lo")
            if fn == 0x13: return f"c->lo = {R(rs)};"
            if fn == 0x16: return D(rd, f"CLZ({R(rs)})")
            if fn == 0x17: return D(rd, f"CLZ(~{R(rs)})")
            if fn == 0x18: return f"SETHILO((u64)((s64){S(rs)} * {S(rt)}));"
            if fn == 0x19: return f"SETHILO((u64){R(rs)} * {R(rt)});"
            if fn == 0x1A: return f"rt_div(c, {R(rs)}, {R(rt)});"
            if fn == 0x1B: return f"rt_divu(c, {R(rs)}, {R(rt)});"
            if fn == 0x1C: return f"SETHILO(HILO() + (u64)((s64){S(rs)} * {S(rt)}));"
            if fn == 0x1D: return f"SETHILO(HILO() + (u64){R(rs)} * {R(rt)});"
            if fn == 0x2E: return f"SETHILO(HILO() - (u64)((s64){S(rs)} * {S(rt)}));"
            if fn == 0x2F: return f"SETHILO(HILO() - (u64){R(rs)} * {R(rt)});"
            if fn in (0x20, 0x21): return D(rd, f"{R(rs)} + {R(rt)}")
            if fn in (0x22, 0x23): return D(rd, f"{R(rs)} - {R(rt)}")
            if fn == 0x24: return D(rd, f"{R(rs)} & {R(rt)}")
            if fn == 0x25: return D(rd, f"{R(rs)} | {R(rt)}")
            if fn == 0x26: return D(rd, f"{R(rs)} ^ {R(rt)}")
            if fn == 0x27: return D(rd, f"~({R(rs)} | {R(rt)})")
            if fn == 0x2A: return D(rd, f"{S(rs)} < {S(rt)}")
            if fn == 0x2B: return D(rd, f"{R(rs)} < {R(rt)}")
            if fn == 0x2C: return D(rd, f"(u32)({S(rs)} > {S(rt)} ? {S(rs)} : {S(rt)})")
            if fn == 0x2D: return D(rd, f"(u32)({S(rs)} < {S(rt)} ? {S(rs)} : {S(rt)})")
        elif op in (8, 9): return D(rt, f"{R(rs)} + {simm & 0xFFFFFFFF}u" if simm >= 0 else f"{R(rs)} - {-simm}u")
        elif op == 0xA: return D(rt, f"{S(rs)} < {simm}")
        elif op == 0xB: return D(rt, f"{R(rs)} < {simm & 0xFFFFFFFF}u")
        elif op == 0xC: return D(rt, f"{R(rs)} & {imm}u")
        elif op == 0xD: return D(rt, f"{R(rs)} | {imm}u")
        elif op == 0xE: return D(rt, f"{R(rs)} ^ {imm}u")
        elif op == 0xF: return D(rt, f"0x{imm << 16:X}u")
        elif op == 0x10:
            if rs == 0: return D(rt, "0")          # mfc0
            return ""                             # mtc0 and friends
        elif op == 0x11: return self.cop1(pc, w)
        elif op == 0x12 or op in (0x18, 0x19, 0x1B, 0x34, 0x37, 0x3C, 0x3F):
            self.vfpu_ops[self.vfpu_name(w)] += 1
            return f"vf_exec(c, 0x{w:08X}u);"
        elif op == 0x1C:
            if fn == 0x24: return D(rt, "c->ic")     # mfic
            if fn == 0x26: return f"c->ic = {R(rt)};"  # mtic
            return ""                                  # halt and friends
        elif op == 0x1F:
            if fn == 0:  # ext
                size = rd + 1
                mask = (1 << size) - 1
                return D(rt, f"({R(rs)} >> {sa}) & 0x{mask:X}u")
            if fn == 4:  # ins
                size = rd - sa + 1
                if size <= 0:
                    return ""
                mask = (((1 << size) - 1) << sa) & 0xFFFFFFFF
                return D(rt, f"({R(rt)} & 0x{~mask & 0xFFFFFFFF:X}u) | (({R(rs)} << {sa}) & 0x{mask:X}u)")
            if fn == 0x20:
                if sa == 0x10: return D(rd, f"(u32)(s32)(s8){R(rt)}")
                if sa == 0x18: return D(rd, f"(u32)(s32)(s16){R(rt)}")
                if sa == 0x02: return D(rd, f"WSBH({R(rt)})")
                if sa == 0x03: return D(rd, f"__builtin_bswap32({R(rt)})")
                if sa == 0x14: return D(rd, f"BITREV({R(rt)})")
        elif op == 0x20: return D(rt, f"(u32)(s32)LB({self.ea(rs, simm)})") or f"(void)LB({self.ea(rs, simm)});"
        elif op == 0x21: return D(rt, f"(u32)(s32)LH({self.ea(rs, simm)})") or f"(void)LH({self.ea(rs, simm)});"
        elif op == 0x22: return D(rt, f"LWL({R(rt)}, {self.ea(rs, simm)})")
        elif op in (0x23, 0x30): return D(rt, f"LW({self.ea(rs, simm)})") or f"(void)LW({self.ea(rs, simm)});"
        elif op == 0x24: return D(rt, f"LBU({self.ea(rs, simm)})") or f"(void)LBU({self.ea(rs, simm)});"
        elif op == 0x25: return D(rt, f"LHU({self.ea(rs, simm)})") or f"(void)LHU({self.ea(rs, simm)});"
        elif op == 0x26: return D(rt, f"LWR({R(rt)}, {self.ea(rs, simm)})")
        elif op == 0x28: return f"SB({self.ea(rs, simm)}, {R(rt)});"
        elif op == 0x29: return f"SH({self.ea(rs, simm)}, {R(rt)});"
        elif op == 0x2A: return f"SWL({self.ea(rs, simm)}, {R(rt)});"
        elif op == 0x2B: return f"SW({self.ea(rs, simm)}, {R(rt)});"
        elif op == 0x2E: return f"SWR({self.ea(rs, simm)}, {R(rt)});"
        elif op == 0x2F: return ""                     # cache
        elif op == 0x31: return f"c->fu[{rt}] = LW({self.ea(rs, simm)});"
        elif op == 0x38: return f"SW({self.ea(rs, simm)}, {R(rt)});" + (f" c->r[{rt}] = 1;" if rt else "")
        elif op == 0x39: return f"SW({self.ea(rs, simm)}, c->fu[{rt}]);"
        elif op in (0x32, 0x3A, 0x35, 0x3D, 0x36, 0x3E):
            self.vfpu_ops[{0x32: "lv.s", 0x3A: "sv.s", 0x35: "lvl/r.q", 0x3D: "svl/r.q", 0x36: "lv.q", 0x3E: "sv.q"}[op]] += 1
            return f"vf_mem(c, 0x{w:08X}u, {self.ea(rs, s16(w & 0xFFFC))});"
        self.unknown[f"{op:02X}/{fn:02X}"] += 1
        return f"rt_unknown(c, 0x{pc:08X}u, 0x{w:08X}u);"

    def cop1(self, pc, w):
        rs, rt, fs, fd, fn = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
        if rs == 0: return "" if rt == 0 else f"c->r[{rt}] = c->fu[{fs}];"
        if rs == 2: return "" if rt == 0 else f"c->r[{rt}] = rt_cfc1(c, {fs});"
        if rs == 4: return f"c->fu[{fs}] = {R(rt)};"
        if rs == 6: return f"rt_ctc1(c, {fs}, {R(rt)});"
        F = lambda n: f"c->f[{n}]"
        if rs == 0x10:
            if fn == 0: return f"{F(fd)} = {F(fs)} + {F(rt)};"
            if fn == 1: return f"{F(fd)} = {F(fs)} - {F(rt)};"
            if fn == 2: return f"{F(fd)} = {F(fs)} * {F(rt)};"
            if fn == 3: return f"{F(fd)} = {F(fs)} / {F(rt)};"
            if fn == 4: return f"{F(fd)} = sqrtf({F(fs)});"
            if fn == 5: return f"{F(fd)} = fabsf({F(fs)});"
            if fn == 6: return f"c->fu[{fd}] = c->fu[{fs}];"
            if fn == 7: return f"{F(fd)} = -{F(fs)};"
            if fn == 0xC: return f"c->fi[{fd}] = F2I(rintf({F(fs)}));"
            if fn == 0xD: return f"c->fi[{fd}] = F2I(truncf({F(fs)}));"
            if fn == 0xE: return f"c->fi[{fd}] = F2I(ceilf({F(fs)}));"
            if fn == 0xF: return f"c->fi[{fd}] = F2I(floorf({F(fs)}));"
            if fn == 0x24: return f"c->fi[{fd}] = F2I(rt_round_mode(c, {F(fs)}));"
            if fn >= 0x30:
                return f"{{ float a = {F(fs)}, b = {F(rt)}; c->fpcond = {FCMP[fn & 15]}; }}"
        if rs == 0x14 and fn == 0x20:
            return f"{F(fd)} = (float)c->fi[{fs}];"
        self.unknown[f"cop1 {rs:02X}/{fn:02X}"] += 1
        return f"rt_unknown(c, 0x{pc:08X}u, 0x{w:08X}u);"

    @staticmethod
    def vfpu_name(w):
        op = w >> 26
        return f"{op:02X}:{(w >> 23) & 7}" if op != 0x12 else f"12:{(w >> 21) & 31:02X}"

# ------------------------------------------------------------------ program analysis

def lui_lo_constants(elf, lo, hi):
    """Yield (pc, value) for every `lui rX, hi` + `addiu/ori rY, rX, lo` pair close together."""
    lui = {}
    for pc in range(lo, hi, 4):
        w = elf.word(pc)
        op, rs, rt = w >> 26, (w >> 21) & 31, (w >> 16) & 31
        if op == 0xF:
            lui[rt] = (pc, (w & 0xFFFF) << 16)
            continue
        if op in (9, 0xD) and rs in lui and pc - lui[rs][0] <= 32:
            v = lui[rs][1] + (s16(w) if op == 9 else (w & 0xFFFF))
            yield pc, v & 0xFFFFFFFF
        bi = branch_info(pc, w)
        if bi and bi[0] in ("jr", "j") and not bi[2]:
            lui.clear()


def find_jump_tables(elf):
    """Find switch() jump tables: `lui rA, hi ... lw rB, lo(rA') ... jr rB`, bounded by
    an earlier `sltiu rT, rI, N`. Returns {jr address: [targets]} and the set of table words."""
    tables, table_words = {}, set()
    for lo, hi in elf.text_ranges:
        for pc in range(lo, hi, 4):
            w = elf.word(pc)
            if w >> 26 != 0 or w & 63 != 8 or ((w >> 21) & 31) == 31:
                continue
            reg = (w >> 21) & 31
            base = bound = None
            want_lw = reg
            lui_reg = None
            lo_off = None
            for back in range(1, 16):
                p = pc - 4 * back
                if p < lo:
                    break
                x = elf.word(p)
                op, xs, xt = x >> 26, (x >> 21) & 31, (x >> 16) & 31
                if lo_off is None and op == 0x23 and xt == want_lw:
                    lo_off, lw_base = s16(x), xs
                    continue
                if lo_off is not None and lui_reg is None:
                    if op == 0 and (x & 63) == 0x21 and ((x >> 11) & 31) == lw_base:
                        lui_reg = (xs, xt)          # addu lw_base, a, b: one of them is the lui
                        continue
                    if op == 0xF and xt == lw_base:
                        base = ((x & 0xFFFF) << 16) + lo_off
                        lui_reg = (xt,)
                        continue
                if lui_reg and base is None and op == 0xF and xt in lui_reg:
                    base = ((x & 0xFFFF) << 16) + lo_off
                    continue
                if op == 0xB and base is not None and bound is None:
                    bound = x & 0xFFFF
                    break
            if base is None:
                continue
            base &= 0xFFFFFFFF
            targets = []
            n = bound if bound else 1024
            for k in range(n):
                a = base + 4 * k
                if not (elf.base <= a < elf.base + elf.memsz - 3):
                    break
                t = elf.u32(a)
                if not elf.in_text(t) or t & 3:
                    break
                targets.append(t)
                table_words.add(a)
            if targets:
                tables[pc] = targets
    return tables, table_words


def ends_function(elf, a):
    """True when the code just before address a ends a function (so a may start one)."""
    p = a - 4
    while p >= elf.text_lo and elf.word(p) == NOP and a - p < 64:
        p -= 4
    if p < elf.text_lo:
        return True
    for q in (p, p - 4):
        if q < elf.text_lo:
            continue
        w = elf.word(q)
        bi = branch_info(q, w)
        if bi and not bi[2] and (bi[0] in ("jr", "j") or (bi[0] == "b" and w >> 16 == 0x1000)):
            return True
    return False


def find_functions(elf, learned=()):
    starts = {elf.entry} | {a for a in elf.exports if elf.in_text(a)} | {a for a, *_ in elf.imports}
    starts |= {a for a in learned if elf.in_text(a)}
    for lo, hi in elf.text_ranges:
        starts.add(lo)
        for pc in range(lo, hi, 4):
            w = elf.word(pc)
            if w >> 26 == 3:
                t = ((pc + 4) & 0xF0000000) | ((w & 0x3FFFFFF) << 2)
                if elf.in_text(t):
                    starts.add(t)
    tables, table_words = find_jump_tables(elf)
    case_targets = {t for ts in tables.values() for t in ts}
    # Function pointers stored in data (vtables, callbacks) and built in code (thread entries).
    for lo, hi in elf.data_ranges:
        for a in range(lo, hi - 3, 4):
            if a in table_words:
                continue
            t = elf.u32(a)
            if t & 3 or not elf.in_text(t) or t in case_targets:
                continue
            if ends_function(elf, t):
                starts.add(t)
    for lo, hi in elf.text_ranges:
        for pc, v in lui_lo_constants(elf, lo, hi):
            if not v & 3 and elf.in_text(v) and v not in case_targets and ends_function(elf, v):
                starts.add(v)
    # Branches that leave a function make their target a new entry point; repeat until stable.
    while True:
        order = sorted(starts)
        added = set()
        for i, s in enumerate(order):
            end = function_end(elf, order, i)
            for pc in range(s, end, 4):
                bi = branch_info(pc, elf.word(pc))
                if bi and bi[0] in ("b", "j") and not (bi[0] == "j" and bi[2]):
                    t = bi[1]
                    if not (s <= t < end) and elf.in_text(t) and t not in starts:
                        added.add(t)
            for pc in range(s, end, 4):
                for t in tables.get(pc, ()):
                    if not (s <= t < end) and t not in starts:
                        added.add(t)
        if not added:
            return order, tables
        starts |= added


def function_end(elf, order, i):
    s = order[i]
    end = order[i + 1] if i + 1 < len(order) else elf.text_hi
    for lo, hi in elf.text_ranges:
        if lo <= s < hi:
            return min(end, hi)
    return end

# ------------------------------------------------------------------ C output

def fname(prefix, a):
    return f"{prefix}_{a:08X}"


def emit_function(tr, prefix, start, end, tables, stub_index, starts_set):
    elf = tr.elf
    out = [f"void {fname(prefix, start)}(CPU *c) {{"]
    if start in stub_index:
        out.append(f"    HLE(c, {stub_index[start]});")
        out.append("}")
        return out
    labels = set()
    for pc in range(start, end, 4):
        bi = branch_info(pc, elf.word(pc))
        if bi and bi[0] in ("b", "j") and not (bi[0] == "j" and bi[2]) and start <= bi[1] < end:
            labels.add(bi[1])
        for t in tables.get(pc, ()):
            if start <= t < end:
                labels.add(t)

    def go(t):
        if start <= t < end:
            return f"goto L_{t:08X};"
        if t in starts_set:
            return f"TAILCALL({fname(prefix, t)}(c))"
        return f"JUMP(0x{t:08X}u)"

    pc = start
    while pc < end:
        w = elf.word(pc)
        if pc in labels:
            out.append(f"L_{pc:08X}:;")
        bi = branch_info(pc, w)
        if bi is None:
            s = tr.plain(pc, w)
            if s:
                out.append(f"    {s}")
            pc += 4
            continue
        kind, target, link, likely = bi
        ds = tr.plain(pc + 4, elf.word(pc + 4)) if pc + 4 < end or True else ""
        if branch_info(pc + 4, elf.word(pc + 4)):
            ds = f"/* branch in delay slot at {pc + 4:08X} ignored */"
        ret_here = f"0x{pc + 8:08X}u"
        # After a call: if the callee returned somewhere else (hand-written code that pops an
        # older return address), unwind this C frame too, until the frame expecting it.
        back = f"if (c->r[31] != {ret_here}) return;"
        body = []
        if kind == "jr":
            rs = (w >> 21) & 31
            if rs == 31:
                body.append(f"{ds} return;" if ds else "return;")
            else:
                body.append(f"{{ u32 t = {R(rs)}; {ds}")
                if pc in tables:
                    cases = " ".join(f"case 0x{t:08X}u: {go(t)}" for t in sorted(set(tables[pc])))
                    body.append(f"  switch (t) {{ {cases} default: break; }}")
                body.append("  JUMP(t) }")
        elif kind == "jalr":
            rs, rd = (w >> 21) & 31, (w >> 11) & 31
            body.append(f"{{ u32 t = {R(rs)}; " + (f"c->r[{rd}] = {ret_here}; " if rd else "") + f"{ds} dispatch_call(c, t); "
                        + (f"{back} }}" if rd == 31 else "}"))
        elif kind == "j" and link:
            call = f"{fname(prefix, target)}(c);" if target in starts_set else f"dispatch_call(c, 0x{target:08X}u);"
            body.append(f"c->r[31] = {ret_here}; {ds} {call} {back}")
        elif kind == "j" or (kind == "b" and w >> 16 == 0x1000):   # j, or b (beq zero, zero)
            body.append(f"{ds} {go(target)}")
        else:
            cond = branch_cond(pc, w)
            if link:
                body.append(f"{{ int t = {cond}; c->r[31] = {ret_here}; ")
                if likely:
                    body.append(f"  if (t) {{ {ds} {fname(prefix, target)}(c); {back} }} }}" if target in starts_set
                                else f"  if (t) {{ {ds} dispatch_call(c, 0x{target:08X}u); {back} }} }}")
                else:
                    call = f"{fname(prefix, target)}(c);" if target in starts_set else f"dispatch_call(c, 0x{target:08X}u);"
                    body.append(f"  {ds} if (t) {{ {call} {back} }} }}")
            elif likely:
                body.append(f"if ({cond}) {{ {ds} {go(target)} }}")
            else:
                body.append(f"{{ int t = {cond}; {ds} if (t) {go(target)} }}")
        for b in body:
            out.append(f"    {b}")
        # The delay slot ran inside the branch; skip it on the fall-through path.
        if pc + 4 in labels:
            out.append(f"    goto L_{pc + 8:08X};")
            out.append(f"L_{pc + 4:08X}:;")
            s = tr.plain(pc + 4, elf.word(pc + 4))
            if s:
                out.append(f"    {s}")
            labels.add(pc + 8)
            if pc + 8 >= end:
                out.append(f"L_{pc + 8:08X}:;")
        pc += 8
    # Falling off the end runs straight into the next function.
    if end in starts_set:
        out.append(f"    TAILCALL({fname(prefix, end)}(c))")
    else:
        out.append(f"    JUMP(0x{end:08X}u)")
    out.append("}")
    return out


def write_file(path, text):
    old = None
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", newline="\n") as f:
            old = f.read()
    if old != text:
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
        return True
    return False


def write_output(elf, iso_path, outdir, prefix="g", per_file=1500, learned=(), log=print):
    os.makedirs(outdir, exist_ok=True)
    tr = Translator(elf)
    order, tables = find_functions(elf, learned)
    starts_set = set(order)
    stub_index = {a: i for i, (a, lib, nid, name) in enumerate(elf.imports)}
    log(f"{len(order)} functions, {len(tables)} jump tables, {len(elf.imports)} imports")

    decls = [f"void {fname(prefix, a)}(CPU *c);" for a in order]
    write_file(os.path.join(outdir, "funcs.h"),
               "#pragma once\n#include \"runtime.h\"\n" + "\n".join(decls) + "\n")

    files = []
    for n in range(0, len(order), per_file):
        chunk = order[n:n + per_file]
        lines = ['#include "funcs.h"', ""]
        for a in chunk:
            i = order.index(a) if False else None
        idx = n
        for a in chunk:
            end = function_end(elf, order, idx)
            lines += emit_function(tr, prefix, a, end, tables, stub_index, starts_set)
            lines.append("")
            idx += 1
        name = f"recomp_{n // per_file:03d}.c"
        changed = write_file(os.path.join(outdir, name), "\n".join(lines))
        files.append((name, changed))

    disp = ['#include "funcs.h"', "",
            f"const GuestFunc {prefix}_funcs[] = {{"]
    disp += [f"    {{0x{a:08X}u, {fname(prefix, a)}}}," for a in order]
    disp += ["};", f"const int {prefix}_nfuncs = {len(order)};", ""]
    disp.append(f"const HleImport {prefix}_imports[] = {{")
    for a, lib, nid, name in elf.imports:
        disp.append(f'    {{0x{a:08X}u, 0x{nid:08X}u, "{lib}", "{name}"}},')
    disp += ["};", f"const int {prefix}_nimports = {len(elf.imports)};", ""]
    disp.append(f"const ModuleDesc {prefix}_module = {{")
    disp.append(f'    "{elf.name}", "{elf.module_name}", 0x{elf.crc:08X}u, 0x{elf.base:08X}u, 0x{elf.memsz:X}u,')
    disp.append(f"    0x{elf.entry:08X}u, 0x{elf.gp:08X}u, 0x{elf.module_info_addr:08X}u,")
    disp.append(f"    {prefix}_funcs, {len(order)}, {prefix}_imports, {len(elf.imports)} }};")
    write_file(os.path.join(outdir, "dispatch.c"), "\n".join(disp) + "\n")

    report = [f"unknown instructions: {dict(tr.unknown)}",
              f"VFPU instruction groups: {sorted(tr.vfpu_ops.items(), key=lambda x: -x[1])}"]
    write_file(os.path.join(outdir, "translate_report.txt"), "\n".join(report) + "\n")
    for r in report:
        log(r)
    return [f for f, ch in files], [f for f, ch in files if ch]


def read_learned(path):
    out = set()
    if path and os.path.exists(path):
        for line in open(path):
            m = re.match(r"\s*(?:0x)?([0-9A-Fa-f]{8})", line)
            if m:
                out.add(int(m.group(1), 16))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("iso")
    ap.add_argument("--elf", default=GAME_ELF, help="path of the program inside the ISO")
    ap.add_argument("-o", "--out")
    ap.add_argument("--prefix", default="g")
    ap.add_argument("--learned", help="native_learned.txt: code addresses found while playing")
    a = ap.parse_args(argv)
    iso = Iso(a.iso)
    elf = Elf(iso.read(a.elf), a.elf)
    print(f"{elf.name}: module {elf.module_name!r}, base {elf.base:08X}, size {elf.memsz:X}, "
          f"entry {elf.entry:08X}, gp {elf.gp:08X}, crc {elf.crc:08X}")
    for nm, t, fl, ad, n in elf.sections:
        if fl & 4:
            print(f"  code {nm:32} {ad:08X}-{ad + n:08X}")
    missing = [(lib, f"{nid:08X}") for a_, lib, nid, nm in elf.imports if nid not in NID_NAMES]
    print(f"  {len(elf.imports)} imports, {len(missing)} without a known name: {missing}")
    if a.out:
        write_output(elf, a.iso, a.out, a.prefix, learned=read_learned(a.learned))


if __name__ == "__main__":
    main()
