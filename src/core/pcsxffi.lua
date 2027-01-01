-- lualoader, R"EOF(--
--   Copyright (C) 2022 PCSX-Redux authors
--
--   This program is free software; you can redistribute it and/or modify
--   it under the terms of the GNU General Public License as published by
--   the Free Software Foundation; either version 2 of the License, or
--   (at your option) any later version.
--
--   This program is distributed in the hope that it will be useful,
--   but WITHOUT ANY WARRANTY; without even the implied warranty of
--   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
--   GNU General Public License for more details.
--
--   You should have received a copy of the GNU General Public License
--   along with this program; if not, write to the
--   Free Software Foundation, Inc.,
--   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
ffi.cdef [[
typedef union {
    struct {
        uint32_t r0, at, v0, v1, a0, a1, a2, a3;
        uint32_t t0, t1, t2, t3, t4, t5, t6, t7;
        uint32_t s0, s1, s2, s3, s4, s5, s6, s7;
        uint32_t t8, t9, k0, k1, gp, sp, s8, ra;
        uint32_t lo, hi;
    } n;
    uint32_t r[34];
} psxGPRRegs;

typedef union {
    uint32_t r[32];
} psxCP0Regs;

typedef union {
    uint32_t r[32];
} psxCP2Data;

typedef union {
    uint32_t r[32];
} psxCP2Ctrl;

typedef struct {
    psxGPRRegs GPR;
    psxCP0Regs CP0;
    psxCP2Data CP2D;
    psxCP2Ctrl CP2C;
    const uint32_t rawPC;
    uint32_t code;
    uint64_t cycle;
    uint64_t previousCycles;
    uint32_t scheduleMask;
    bool spuInterrupt;
    uint64_t scheduleTargets[32];
    uint64_t lowestTarget;
    uint64_t muldivReady;
    uint64_t gteReady;
    uint8_t iCacheAddr[0x1000];
    uint8_t iCacheCode[0x1000];
} psxRegisters;

enum BreakpointType { Exec, Read, Write, Cop0Read, Cop0Write, GprRead, GprWrite };
typedef struct { uint8_t opaque[?]; } Breakpoint;

uint64_t getCPUCycles();
uint8_t* getMemPtr();
uint8_t* getParPtr();
uint8_t* getRomPtr();
uint8_t* getScratchPtr();
psxRegisters* getRegisters();
typedef struct {
    bool enabled;
    float yaw, pitch, roll;
    float x, y, z;
    float pivot;
    bool clearFrame;
    float clearColor[3];
} FreeCamera;
FreeCamera* getFreeCamera();
void setPC(uint32_t pc);
void setGPR(unsigned index, uint32_t value);
uint8_t** getReadLUT();
uint8_t** getWriteLUT();
Breakpoint* addBreakpoint(uint32_t address, enum BreakpointType type, unsigned width, const char* cause, bool (*invoker)(uint32_t address, unsigned width, const char* cause), const char* label);
void enableBreakpoint(Breakpoint*);
void disableBreakpoint(Breakpoint*);
bool breakpointEnabled(Breakpoint*);
void setBreakpointSkipKernel(Breakpoint*, bool);
bool breakpointSkipsKernel(Breakpoint*);
void removeBreakpoint(Breakpoint*);
void pauseEmulator();
void resumeEmulator();
void frameStepEmulator();
void softResetEmulator();
void hardResetEmulator();
void luaMessage(const char* msg, bool error);
void luaLog(const char* msg);
void jumpToPC(uint32_t address);
void jumpToMemory(uint32_t address, unsigned width);
void invalidateCache();
void scheduleInterrupt(uint32_t eCycle);
bool applyBackendSettings();
bool isDynarec();

typedef struct {
    uint32_t pc, code, regRs, regRt, regRd, hilo, cop, memValue;
    uint64_t cycle;
} PCSX_TraceEntry;

bool startProfiler();
void stopProfiler();
void clearProfiler();
bool getProfilerRunning();
uint64_t getProfilerTotal(unsigned counter);
bool saveProfilerPprof(const char* path);
bool saveProfilerCallgrind(const char* path);
unsigned getProfilerFunctionCount();
const char* getProfilerFunctionName(unsigned index);
uint32_t getProfilerFunctionAddress(unsigned index);
uint64_t getProfilerFunctionSelf(unsigned index, unsigned counter);
uint64_t getProfilerFunctionInclusive(unsigned index, unsigned counter);

uint64_t getCpuTraceSize();
void clearCpuTrace();
bool getCpuTraceEnabled();
void setCpuTraceEnabled(bool enabled);
uint64_t readCpuTrace(void* dest, uint64_t start, uint64_t count);
bool exportCpuTraceText(const char* path);
bool saveCpuTrace(const char* path);
bool loadCpuTrace(const char* path);

typedef struct {
    uint64_t cycle;
    uint32_t pc;
    uint16_t type, flags;
    uint32_t payload[4];
} PCSX_HWEvent;

uint64_t getHWEventsSize();
bool saveHWEvents(const char* path);
bool loadHWEvents(const char* path);
void clearHWEvents();
uint32_t getHWEventsMask();
bool getHWEventsFull();
void setHWEventsMask(uint32_t mask);
uint64_t readHWEvents(void* dest, uint64_t start, uint64_t count);

typedef enum { BPP_16, BPP_24 } ScreenShotBPP;

typedef struct {
    LuaSlice* data;
    uint16_t width, height;
    ScreenShotBPP bpp;
} LuaScreenShot;

LuaScreenShot takeScreenShot();
double getGuestFPS();
void setGPULogging(bool enabled, bool overdrawStats);
typedef struct {
    uint64_t total;
    uint32_t pixels, max;
    uint32_t buckets[5];
} LuaOverdrawCounts;
typedef struct {
    bool valid;
    LuaOverdrawCounts all;
    LuaOverdrawCounts byKind[4];
} LuaOverdrawStats;
LuaOverdrawStats getOverdrawStats(bool read);
uint64_t getOverdrawSum(bool read, int x, int y, int w, int h, int kind);
void startGPUDump(LuaFile*);
void stopGPUDump();
bool isGPUDumpArmed();
bool isGPUDumpRecording();
uint64_t getGPUDumpFrames();
bool loadGPUDumpPlayer(LuaFile*);
void unloadGPUDumpPlayer();
bool stepGPUDumpPlayer();
void rewindGPUDumpPlayer();
uint64_t getGPUDumpPlayerFrame();
uint64_t getGPUDumpPlayerFrameCount();
bool seekGPUDumpPlayer(uint64_t frame);
void setGPUDumpPlayerLogging(bool enabled, bool overdrawStats);
uint32_t getGPUDumpPlayerLoggedCount();
LuaOverdrawStats getGPUDumpPlayerOverdrawStats(bool read);
uint64_t getGPUDumpPlayerOverdrawSum(bool read, int x, int y, int w, int h, int kind);
const char* getGPUDumpPlayerNodeName(unsigned index);
bool setGPUDumpPlayerNodeColor(unsigned index, unsigned vertex, uint32_t color);
bool setGPUDumpPlayerNodeSemiTransparent(unsigned index, bool semi);
bool setGPUDumpPlayerNodeGouraud(unsigned index, bool gouraud);
bool setGPUDumpPlayerNodeRawTexture(unsigned index, bool raw);
bool setGPUDumpPlayerNodeTextured(unsigned index, bool textured);
bool setGPUDumpPlayerNodeDoubleColors(unsigned index, bool doubleColors);
bool setGPUDumpPlayerNodeEnabled(unsigned index, bool enabled);
bool saveGPUDumpPlayerFrame(const char* path);
void clearGPUDumpPlayerNodeOverlay(unsigned index);
void replayGPUDumpPlayer();
LuaSlice* getGPUDumpPlayerVRAM();
LuaSlice* getVRAM();
void setSPULoggerEnabled(bool);
bool isSPULoggerEnabled();
void clearSPULogger();
uint64_t getSPULoggerEventCount();
bool prepareSPULoggerSPD(uint32_t tickRate, bool fullRam);
bool writeSPULoggerSPD(LuaFile*);
const char* getSPULoggerExportError();

LuaSlice* createSaveState();
bool loadSaveStateFromSlice(LuaSlice*);
bool loadSaveStateFromFile(LuaFile*);
LuaScreenShot readSaveStateThumbnail(LuaFile*);

void createRewindState();
bool rewindState();
uint32_t getRewindStateCount();

LuaFile* getMemoryAsFile();

void quit(int code);
void exitNow(int code);
]]

local C = ffi.load 'PCSX'

local function notNil(value, what) return Support._internal.notNil(value, what) end

-- These C calls signal events, and the Lua listeners run before the call returns. LuaJIT
-- can't have such a call inside a trace: the nested Lua leaves the VM state set to the
-- interpreter's, and the trace's next exit crashes. jit.off keeps the wrapper out of traces.
local function noJit(f)
    if type(rawget(_G, 'jit')) == 'table' and jit.off then jit.off(f) end
    return f
end

-- Writing pc goes through the cpu, which drops a branch still pending in a delay slot.
ffi.metatype('psxRegisters', {
    __index = function(regs, key)
        if key == 'pc' then return regs.rawPC end
        error('\'psxRegisters\' has no member named \'' .. tostring(key) .. '\'')
    end,
    __newindex = function(regs, key, value)
        if key == 'pc' then return C.setPC(value) end
        error('\'psxRegisters\' has no member named \'' .. tostring(key) .. '\'')
    end,
})

local function removeBreakpoint(bp)
    C.removeBreakpoint(ffi.gc(bp._wrapper, nil))
    bp._wrapper = ffi.cast('Breakpoint*', 0)
    if bp._invokercb ~= nil then
        bp._invokercb:free()
        bp._invokercb = nil
    end
end

local defaultInvoker = noJit(function(address, width, cause)
    C.pauseEmulator()
    return true
end)

local validBpTypes = {
    Exec = true,
    Read = true,
    Write = true,
    Cop0Read = true,
    Cop0Write = true,
    GprRead = true,
    GprWrite = true,
}
-- These watch registers, one by default.
local registerBpTypes = { Cop0Read = true, Cop0Write = true, GprRead = true, GprWrite = true }

local function addBreakpoint(address, bptype, width, cause, invoker, label)
    if type(address) ~= 'number' then error 'PCSX.addBreakpoint needs an address' end
    if bptype == nil then bptype = 'Exec' end
    if not validBpTypes[bptype] then error 'PCSX.addBreakpoint needs a valid breakpoint type' end
    if width == nil then width = registerBpTypes[bptype] and 1 or 4 end
    if type(width) ~= 'number' then error 'PCSX.addBreakpoint needs a width that is a number' end
    if cause == nil then cause = '' end
    if type(cause) == 'function' and invoker == nil then
        invoker = cause
        cause = ''
    end
    if type(cause) ~= 'string' then error 'PCSX.addBreakpoint needs a cause that is a string' end
    local invokercb = defaultInvoker
    if invoker ~= nil then
        if type(invoker) ~= 'function' then error 'PCSX.addBreakpoint needs an invoker that is a function' end
        invokercb = function(address, width, cause)
            cause = ffi.string(cause)
            -- This runs as an FFI callback: a Lua error must not unwind out of it into C++.
            local ok, ret = pcall(invoker, address, width, cause)
            if not ok then
                local printed, msg = pcall(tostring, ret)
                if not printed then msg = '(error object could not be converted to a string)' end
                C.luaMessage('Lua breakpoint invoker failed, deleting breakpoint: ' .. msg, true)
                return false
            end
            if ret == false then
                return false
            else
                return true
            end
        end
    end
    if label == nil then label = '' end
    if type(label) ~= 'string' then error 'PCSX.addBreakpoint needs a label that is a string' end
    invokercb = ffi.cast('bool (*)(uint32_t address, unsigned width, const char* cause)', invokercb)
    local wrapper = C.addBreakpoint(address, bptype, width, cause, invokercb, label)
    local bp = {
        _wrapper = wrapper,
        _proxy = newproxy(),
        _invokercb = invokercb,
        enable = function(bp) C.enableBreakpoint(bp._wrapper) end,
        disable = function(bp) C.disableBreakpoint(bp._wrapper) end,
        isEnabled = function(bp) return C.breakpointEnabled(bp._wrapper) end,
        setSkipKernel = function(bp, skip) C.setBreakpointSkipKernel(bp._wrapper, skip ~= false) end,
        skipsKernel = function(bp) return C.breakpointSkipsKernel(bp._wrapper) end,
        remove = function(bp) removeBreakpoint(bp) end,
    }
    -- Use a proxy instead of doing this on the wrapper directly using ffi.gc, because of a bug in LuaJIT,
    -- where circular references on finalizers using ffi.gc won't actually collect anything.
    debug.setmetatable(bp._proxy, { __gc = function() removeBreakpoint(bp) end })
    return bp
end

local function printLike(callback, ...)
    local s = ''
    for i, v in ipairs({ ... }) do s = s .. tostring(v) .. ' ' end
    callback(s)
end

local jumpToPC = noJit(function(pc)
    if type(pc) ~= 'number' then error 'PCSX.GUI.jumpToPC requires a numeric address' end
    C.jumpToPC(pc)
end)

local jumpToMemory = noJit(function(address, width)
    if type(address) ~= 'number' then error 'PCSX.GUI.jumpToMemory requires a numeric address' end
    if width == nil then width = 1 end
    if type(width) ~= 'number' then error 'PCSX.GUI.jumpToMemory requires a numeric width' end
    C.jumpToMemory(address, width)
end)

-- The kinds of commands the overdraw counts are split by, in the order of GPULogger::OverdrawKind.
local overdrawKinds = { 'polygons', 'rectangles', 'lines', 'transfers' }
local function overdrawKind(kind)
    if kind == nil then return -1 end
    for i, name in ipairs(overdrawKinds) do if name == kind then return i - 1 end end
    error('unknown overdraw kind: ' .. tostring(kind))
end

local function overdrawCounts(c)
    local total = tonumber(c.total)
    return {
        total = total,
        pixels = c.pixels,
        max = c.max,
        mean = c.pixels > 0 and total / c.pixels or 0,
        buckets = { c.buckets[0], c.buckets[1], c.buckets[2], c.buckets[3], c.buckets[4] },
    }
end

local function overdrawStats(s)
    if not s.valid then return nil end
    local ret = overdrawCounts(s.all)
    ret.byKind = {}
    for i, name in ipairs(overdrawKinds) do ret.byKind[name] = overdrawCounts(s.byKind[i - 1]) end
    return ret
end

local function scheduleInterrupt(eCycle)
    if type(eCycle) ~= 'number' then error 'PCSX.scheduleInterrupt requires a numeric cycle count' end
    if (eCycle < 0) or (eCycle > 0xffffffff) or (eCycle % 1 ~= 0) then
        error 'PCSX.scheduleInterrupt cycle count parameter should be an unsigned 32-bit integer'
    end
    C.scheduleInterrupt(eCycle)
end

PCSX = {
    getCPUCycles = function() return C.getCPUCycles() end,
    getMemPtr = function() return C.getMemPtr() end,
    getParPtr = function() return C.getParPtr() end,
    getRomPtr = function() return C.getRomPtr() end,
    getScratchPtr = function() return C.getScratchPtr() end,
    getRegisters = function() return C.getRegisters() end,
    getFreeCamera = function() return C.getFreeCamera() end,
    -- Unlike a store into getRegisters().GPR, also drops a load still pending for that register.
    setGPR = function(index, value)
        if type(index) ~= 'number' or index < 0 or index > 33 or index % 1 ~= 0 then
            error 'PCSX.setGPR needs a register index between 0 and 33'
        end
        C.setGPR(index, value)
    end,
    getReadLUT = function() return C.getReadLUT() end,
    getWriteLUT = function() return C.getWriteLUT() end,
    addBreakpoint = addBreakpoint,
    pauseEmulator = noJit(function() C.pauseEmulator() end),
    resumeEmulator = noJit(function() C.resumeEmulator() end),
    frameStepEmulator = noJit(function() C.frameStepEmulator() end),
    softResetEmulator = noJit(function() C.softResetEmulator() end),
    hardResetEmulator = noJit(function() C.hardResetEmulator() end),
    invalidateCache = function() C.invalidateCache() end,
    scheduleInterrupt = scheduleInterrupt,
    -- Switches the CPU core to match settings.emulator.Dynarec, keeping the machine running.
    -- From an event listener the switch waits for the next vsync, and this returns true once
    -- it is queued. PCSX.CPU.isDynarec() tells which core is running.
    applyBackendSettings = noJit(function() return C.applyBackendSettings() end),
    log = function(...) printLike(function(msg) C.luaLog(msg .. '\n') end, ...) end,
    GUI = { jumpToPC = jumpToPC, jumpToMemory = jumpToMemory },
    WebServer = { Handlers = {} },
    CPU = {
        isDynarec = function() return C.isDynarec() end,
        -- Binary CPU trace. Records are fixed PCSX_TraceEntry structs; the store is
        -- chunked, so read() flattens a range into a fresh FFI array
        -- you can inspect, ffi.string(), or write to a File. getLine() renders the
        -- same annotated disassembly the viewer shows, reconstructed from the record.
        -- A record's cycle is the emulated cycle counter at capture; records loaded
        -- from a version 1 trace file carry 0xffffffffffffffffULL there.
        Trace = {
            size = function() return tonumber(C.getCpuTraceSize()) end,
            clear = function() C.clearCpuTrace() end,
            enabled = function() return C.getCpuTraceEnabled() end,
            enable = function() C.setCpuTraceEnabled(true) end,
            disable = function() C.setCpuTraceEnabled(false) end,
            getLine = function(idx)
                if type(idx) ~= 'number' then error 'PCSX.CPU.Trace.getLine requires a numeric index' end
                return PCSX.getCpuTraceLine(idx)
            end,
            read = function(start, count)
                start = start or 0
                local total = tonumber(C.getCpuTraceSize())
                if start >= total then return nil, 0 end
                if count == nil or count > total - start then count = total - start end
                if count <= 0 then return nil, 0 end
                local arr = ffi.new('PCSX_TraceEntry[?]', count)
                local got = tonumber(C.readCpuTrace(arr, start, count))
                return arr, got
            end,
            exportText = function(path) return C.exportCpuTraceText(notNil(path, 'exportText: the path')) end,
            save = function(path) return C.saveCpuTrace(notNil(path, 'save: the path')) end,
            load = function(path) return C.loadCpuTrace(notNil(path, 'load: the path')) end,
        },
    },
    -- Exact call-path profiler, interpreter only. Counters: instructions, calls.
    Profiler = {
        start = function() return C.startProfiler() end,
        stop = function() C.stopProfiler() end,
        clear = function() C.clearProfiler() end,
        running = function() return C.getProfilerRunning() end,
        totals = function()
            return { instructions = tonumber(C.getProfilerTotal(0)), calls = tonumber(C.getProfilerTotal(1)) }
        end,
        functions = function()
            local ret = {}
            for i = 0, C.getProfilerFunctionCount() - 1 do
                ret[#ret + 1] = {
                    name = ffi.string(C.getProfilerFunctionName(i)),
                    address = C.getProfilerFunctionAddress(i),
                    self = {
                        instructions = tonumber(C.getProfilerFunctionSelf(i, 0)),
                        calls = tonumber(C.getProfilerFunctionSelf(i, 1)),
                    },
                    inclusive = {
                        instructions = tonumber(C.getProfilerFunctionInclusive(i, 0)),
                        calls = tonumber(C.getProfilerFunctionInclusive(i, 1)),
                    },
                }
            end
            return ret
        end,
        savePprof = function(path) return C.saveProfilerPprof(notNil(path, 'savePprof: the path')) end,
        saveCallgrind = function(path) return C.saveProfilerCallgrind(notNil(path, 'saveCallgrind: the path')) end,
    },
    -- Structured hardware events, fixed PCSX_HWEvent records (src/core/hwevents.h).
    -- Nothing is recorded until a source is armed: arm('IRQ', 'DMA'). read() works
    -- like PCSX.CPU.Trace.read.
    HWEvents = {
        Sources = { IRQ = 1, DMA = 2, CDROM = 3, GPU = 4, SPU = 5 },
        Types = {
            IRQAssert = 0x0101,
            DMAStart = 0x0201,
            DMAComplete = 0x0202,
            CDCommand = 0x0301,
            CDResponse = 0x0302,
            CDSector = 0x0303,
            CDReadError = 0x0304,
            GPUCommand = 0x0401,
            GPUControl = 0x0402,
            SPURegWrite = 0x0501,
            SPUKeyOn = 0x0502,
            SPUKeyOff = 0x0503,
        },
        size = function() return tonumber(C.getHWEventsSize()) end,
        save = function(path) return C.saveHWEvents(notNil(path, 'save: the path')) end,
        load = function(path) return C.loadHWEvents(notNil(path, 'load: the path')) end,
        clear = function() C.clearHWEvents() end,
        mask = function() return C.getHWEventsMask() end,
        -- True once the store has hit its limit and stopped recording.
        full = function() return C.getHWEventsFull() end,
        setMask = function(mask) C.setHWEventsMask(mask) end,
        arm = function(...)
            local mask = C.getHWEventsMask()
            for _, name in ipairs({ ... }) do
                local source = PCSX.HWEvents.Sources[name]
                if not source then error('PCSX.HWEvents.arm: unknown source ' .. tostring(name)) end
                mask = bit.bor(mask, bit.lshift(1, source))
            end
            C.setHWEventsMask(mask)
        end,
        disarm = function() C.setHWEventsMask(0) end,
        read = function(start, count)
            start = start or 0
            local total = tonumber(C.getHWEventsSize())
            if start >= total then return nil, 0 end
            if count == nil or count > total - start then count = total - start end
            if count <= 0 then return nil, 0 end
            local arr = ffi.new('PCSX_HWEvent[?]', count)
            local got = tonumber(C.readHWEvents(arr, start, count))
            return arr, got
        end,
    },
    nextTick = function(f)
        local oldCleanup = AfterPollingCleanup
        AfterPollingCleanup = function()
            if oldCleanup then oldCleanup() end
            f()
        end
    end,
    SPU = {
        Logger = {
            enable = function() C.setSPULoggerEnabled(true) end,
            disable = function() C.setSPULoggerEnabled(false) end,
            isEnabled = function() return C.isSPULoggerEnabled() end,
            clear = function() C.clearSPULogger() end,
            getEventCount = function() return tonumber(C.getSPULoggerEventCount()) end,
            -- Writes the captured register stream as an SPU dump. tickRate is 16.16 Hz and
            -- defaults to 1/16th of the hblank rate. Returns true, or false and the reason.
            exportSPD = function(file, tickRate, fullRam)
                local isName = type(file) == 'string'
                if not isName and (type(file) ~= 'table' or file._type ~= 'File') then
                    error('exportSPD: requires a File or a filename')
                end
                if not C.prepareSPULoggerSPD(tickRate or 0, fullRam and true or false) then
                    return false, ffi.string(C.getSPULoggerExportError())
                end
                if isName then file = Support.File.open(file, 'TRUNCATE') end
                if C.writeSPULoggerSPD(file._wrapper) then return true end
                return false, ffi.string(C.getSPULoggerExportError())
            end,
        },
    },
    GPU = {
        takeScreenShot = function()
            local ss = C.takeScreenShot()
            return {
                data = Support.File._createSliceWrapper(ss.data),
                width = ss.width,
                height = ss.height,
                bpp = ss.bpp,
            }
        end,
        getGuestFPS = function() return C.getGuestFPS() end,
        setLogging = function(enabled, overdrawStats) C.setGPULogging(enabled, overdrawStats == true) end,
        getOverdrawSum = function(read, x, y, w, h, kind)
            return tonumber(C.getOverdrawSum(read == true, x, y, w, h, overdrawKind(kind)))
        end,
        getOverdrawStats = function(read) return overdrawStats(C.getOverdrawStats(read == true)) end,
        getVRAM = function() return Support.File._createSliceWrapper(C.getVRAM()) end,
        startDump = function(file)
            if type(file) == 'string' then file = Support.File.open(file, 'TRUNCATE') end
            if type(file) ~= 'table' or file._type ~= 'File' then
                error('startDump: requires a File or a filename')
            end
            C.startGPUDump(file._wrapper)
        end,
        stopDump = function() C.stopGPUDump() end,
        isDumpArmed = function() return C.isGPUDumpArmed() end,
        isDumping = function() return C.isGPUDumpRecording() end,
        getDumpFrames = function() return tonumber(C.getGPUDumpFrames()) end,
        DumpPlayer = {
            load = function(file)
                if type(file) == 'string' then file = Support.File.open(file) end
                if type(file) ~= 'table' or file._type ~= 'File' then
                    error('load: requires a File or a filename')
                end
                return C.loadGPUDumpPlayer(file._wrapper)
            end,
            unload = function() C.unloadGPUDumpPlayer() end,
            step = function() return C.stepGPUDumpPlayer() end,
            rewind = function() C.rewindGPUDumpPlayer() end,
            getFrame = function() return tonumber(C.getGPUDumpPlayerFrame()) end,
            getFrameCount = function() return tonumber(C.getGPUDumpPlayerFrameCount()) end,
            -- Ends up where rewind() then that many step() calls would. False past the last frame.
            seek = function(frame) return C.seekGPUDumpPlayer(frame) end,
            -- The player's own GPU logger, holding the commands of the last frame played.
            -- overdrawStats needs the heatmaps, so an OpenGL context: it does nothing without the GUI.
            setLogging = function(enabled, overdrawStats)
                C.setGPUDumpPlayerLogging(enabled, overdrawStats == true)
            end,
            getOverdrawSum = function(read, x, y, w, h, kind)
                return tonumber(C.getGPUDumpPlayerOverdrawSum(read == true, x, y, w, h, overdrawKind(kind)))
            end,
            getOverdrawStats = function(read)
                return overdrawStats(C.getGPUDumpPlayerOverdrawStats(read == true))
            end,
            getLoggedCount = function() return C.getGPUDumpPlayerLoggedCount() end,
            -- Nodes are indexed from 0 in the order they were logged. An edited node replays with the
            -- edit; the logged node itself is left alone.
            getNodeName = function(index) return ffi.string(C.getGPUDumpPlayerNodeName(index)) end,
            setNodeColor = function(index, vertex, color)
                return C.setGPUDumpPlayerNodeColor(index, vertex, color)
            end,
            -- Draw the node as its semi-transparent, Gouraud-shaded or raw-textured sibling, or not. False
            -- when the node has no such variant with the same fields.
            setNodeSemiTransparent = function(index, semi)
                return C.setGPUDumpPlayerNodeSemiTransparent(index, semi)
            end,
            setNodeGouraud = function(index, gouraud) return C.setGPUDumpPlayerNodeGouraud(index, gouraud) end,
            setNodeRawTexture = function(index, raw) return C.setGPUDumpPlayerNodeRawTexture(index, raw) end,
            -- Draw a textured node without its texture, and with its colours doubled to make up for a
            -- textured colour of 0x80 being full brightness. False on an untextured node.
            setNodeTextured = function(index, textured)
                return C.setGPUDumpPlayerNodeTextured(index, textured)
            end,
            setNodeDoubleColors = function(index, double)
                return C.setGPUDumpPlayerNodeDoubleColors(index, double)
            end,
            -- A disabled node is skipped by replay, as with its checkbox in the logger.
            setNodeEnabled = function(index, enabled) return C.setGPUDumpPlayerNodeEnabled(index, enabled) end,
            clearNodeOverlay = function(index) C.clearGPUDumpPlayerNodeOverlay(index) end,
            replay = function() C.replayGPUDumpPlayer() end,
            -- Writes the logged frame as a dump of its own, drawing what replay() does: edits applied, disabled
            -- nodes left out. False when no frame is logged, when the frame had the second 1MB of VRAM open,
            -- or when the file cannot be written. A refused frame leaves an existing file alone.
            saveFrame = function(path)
                if type(path) ~= 'string' then error('saveFrame requires a filename') end
                return C.saveGPUDumpPlayerFrame(path)
            end,
            getVRAM = function() return Support.File._createSliceWrapper(C.getGPUDumpPlayerVRAM()) end,
        },
    },
    createSaveState = function()
        local slice = C.createSaveState()
        return Support.File._createSliceWrapper(slice)
    end,
    loadSaveState = noJit(function(obj)
        if type(obj) ~= 'table' then error('loadSaveState: requires an object as input') end
        if obj._type == 'Slice' then
            return C.loadSaveStateFromSlice(obj._wrapper)
        elseif obj._type == 'File' then
            return C.loadSaveStateFromFile(obj._wrapper)
        else
            error('loadSaveState: requires a Slice or File as input')
        end
    end),
    readSaveStateThumbnail = function(file)
        if type(file) == 'string' then file = Support.File.open(file) end
        if type(file) ~= 'table' or file._type ~= 'File' then
            error('readSaveStateThumbnail: requires a File or a filename')
        end
        local ss = C.readSaveStateThumbnail(file._wrapper)
        if ss.data == nil then return nil end
        return { data = Support.File._createSliceWrapper(ss.data), width = ss.width, height = ss.height, bpp = ss.bpp }
    end,
    getMemoryAsFile = function() return Support.File._createFileWrapper(C.getMemoryAsFile()) end,
    createRewindState = function() C.createRewindState() end,
    rewindState = noJit(function() return C.rewindState() end),
    getRewindStateCount = function() return C.getRewindStateCount() end,
    quit = function(code) C.quit(code or 0) end,
}

-- Leaves at once with the given code. What was written to files gets there, but nothing else is saved, neither
-- the settings nor the memory cards. PCSX.quit is the orderly way out.
os.exit = function(code)
    if code == nil or code == true then
        code = 0
    elseif code == false then
        code = 1
    else
        code = tonumber(code) or error('os.exit needs a number or a boolean', 2)
    end
    C.exitNow(code)
end

print = function(...) printLike(function(s) C.luaMessage(s, false) end, ...) end
printError = function(...) printLike(function(s) C.luaMessage(s, true) end, ...) end
bit.extract = function(x, n, w) return bit.rshift(bit.band(x, bit.lshift(1, w) - 1), n) end

-- )EOF"
