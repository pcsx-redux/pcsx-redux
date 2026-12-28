-- CDRom fields 50/51, and a state from before pendingSector.
local pb = require 'pb'
local protoc = require 'protoc'

-- The state's own schema, so the state can be read and edited as a table.
local schema = protoc.new()
assert(schema:load(PCSX.getSaveStateProtoSchema(), 'savestate.proto'))
pb.option('int64_as_string')

local function decode(s) return pb.decode('SaveState', s) end

-- Rewrites the CDRom message: drops fields 50 and 51, then sets them if asked.
local function withFlags(s, set)
    local state = decode(s)
    state.cdrom.sectorReadSinceSeek = nil
    state.cdrom.scexCountersReset = nil
    if set then
        state.cdrom.sectorReadSinceSeek = true
        state.cdrom.scexCountersReset = true
    end
    return pb.encode('SaveState', state)
end

-- A state from before pendingSector: one sector behind the port, taken whole, with the data request still set.
local oldSector = string.rep('\90\165', 1176)
local function withoutPendingSector(s)
    local state = decode(s)
    local cdrom = state.cdrom
    cdrom.dataFIFO = oldSector
    cdrom.dataFIFOIndex = 2048
    cdrom.dataFIFOSize = 2048
    cdrom.dataFIFOPending = 2048
    cdrom.dataRequested = true
    cdrom.pendingSector = nil
    cdrom.newestSector = nil
    cdrom.newestSectorSize = nil
    cdrom.hasPendingSector = nil
    return pb.encode('SaveState', state)
end

-- The value of a CDRom flag, 0 if absent.
local function flag(s, name)
    local cdrom = decode(s).cdrom
    return (cdrom and cdrom[name]) and 1 or 0
end

local function toSlice(s)
    local slice = Support.File.createEmptySlice()
    slice:resize(#s)
    ffi.copy(slice.mutable, s, #s)
    return slice
end

local frames = 0
local base
CDRomFlagsListener = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 60 then
        base = tostring(PCSX.createSaveState())
        PCSX.loadSaveState(toSlice(withFlags(base, true)))
    elseif frames == 61 then
        local s = tostring(PCSX.createSaveState())
        if flag(s, 'sectorReadSinceSeek') ~= 1 then
            print('sectorReadSinceSeek lost across the save state')
            PCSX.quit(1)
            return
        end
        if flag(s, 'scexCountersReset') ~= 1 then
            print('scexCountersReset lost across the save state')
            PCSX.quit(2)
            return
        end
        PCSX.loadSaveState(toSlice(withFlags(base, false)))
    elseif frames == 62 then
        local s = tostring(PCSX.createSaveState())
        if flag(s, 'sectorReadSinceSeek') ~= 0 then
            print('sectorReadSinceSeek survived a state without it')
            PCSX.quit(3)
            return
        end
        if flag(s, 'scexCountersReset') ~= 0 then
            print('scexCountersReset survived a state without it')
            PCSX.quit(4)
            return
        end
        PCSX.loadSaveState(toSlice(withoutPendingSector(base)))
    elseif frames == 63 then
        local s = tostring(PCSX.createSaveState())
        local cdrom = decode(s).cdrom
        if cdrom.pendingSector ~= oldSector or cdrom.dataFIFOPending ~= 2048 then
            print('the sector of an older state is not the one the next data request gives')
            PCSX.quit(5)
            return
        end
        if flag(s, 'dataRequested') ~= 0 then
            print('the data request of an older state stays set after its last byte')
            PCSX.quit(6)
            return
        end
        PCSX.quit(0)
    end
end)
