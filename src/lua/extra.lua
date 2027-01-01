-- lualoader, R"EOF(--
--   Copyright (C) 2024 PCSX-Redux authors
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
uint64_t djbHash(const char* str, size_t len);
]]

local C = ffi.load 'SUPPORT_EXTRA'

-- The wasm build runs PUC-Lua, which has none of these three. They are globals there too, as the
-- other scripts here and the ones users write for LuaJIT rely on them. A proxy from newproxy only
-- ever carries a __gc, which PUC-Lua honors on tables.
loadstring = loadstring or load
unpack = unpack or table.unpack
newproxy = newproxy or function() return {} end

local loadstring = loadstring
local unpack = unpack

-- Relative names resolve next to the caller's own chunk, which the C side reads off the stack. A file
-- run by dofile that forwards with a tail call ("return Support.extra.dofile(...)") has no frame left
-- by then, and the frame the C side sees is the pcall in runAs. That shape is exact: only runAs calls
-- pcall directly, so when it shows up two levels above a wrapper, the running file is the base.
-- Functions returned by loadfile are the plain chunks, so they get the caller's frame only.
local mainThread = {}
local running = setmetatable({}, { __mode = 'k' })
local pcall = pcall
local getinfo = debug.getinfo

local function runningStack()
    local co = coroutine.running() or mainThread
    local stack = running[co]
    if not stack then
        stack = {}
        running[co] = stack
    end
    return stack
end

local runAs

-- Called from a wrapper: level 3 is the wrapper's caller, level 4 the one above it.
local function forwardedFrom()
    local caller = getinfo(3, 'f')
    if not caller or caller.func ~= pcall then return end
    local above = getinfo(4, 'f')
    if not above or above.func ~= runAs then return end
    local stack = runningStack()
    return stack[#stack]
end

local function pack(...) return { n = select('#', ...), ... } end

runAs = function(func, name, ...)
    local stack = runningStack()
    stack[#stack + 1] = name
    local ret = pack(pcall(func, ...))
    stack[#stack] = nil
    if not ret[1] then error(ret[2], 0) end
    return unpack(ret, 2, ret.n)
end

local stockRequire = require
local require

-- The file that called require, read off the stack above our own require.
local function requireCaller()
    local level = 2
    while true do
        local info = getinfo(level, 'f')
        if not info then return end
        if info.func == require then break end
        level = level + 1
    end
    level = level + 1
    while true do
        local info = getinfo(level, 'Sf')
        if not info then return end
        if info.func == runAs then
            -- The chunk tail-called require, so its frame is gone and runAs is all that is left of it.
            local stack = runningStack()
            return stack[#stack]
        end
        if info.what ~= 'C' then
            local source = info.source
            if source:sub(1, 1) == '@' then return source:sub(2) end
            return
        end
        level = level + 1
    end
end

local function moduleFiles(name)
    local path = name:gsub('%.', '/')
    return path .. '.lua', path .. '/init.lua'
end

local function openModule(name, caller)
    for _, nestedName in ipairs { moduleFiles(name) } do
        local success, file, actualName, key = pcall(Support._internal.loadfile, nestedName, caller)
        if success and file then return file, actualName, key end
    end
end

-- A module that comes from an archive, or from a file next to the caller, is loaded once per file rather
-- than once per name, so that two packages can each have their own child.lua. package.loaded holds it under
-- the name of its file, and also under the name it was last required by. Clearing that second one makes the
-- next require run the file again, as usual.
local loaded = package.loaded
local placed = {} -- What require itself put in package.loaded under a module's name.
local fromStock = {} -- The names the stock require was asked for,
local stockModule = {} -- and what came of them.
local files = {} -- The file each caller got for a name, or false, to not look for it every time.
local loadingFile = {} -- The file being loaded under a name.
local loading = {} -- The files being loaded.

local function place(name, value)
    loaded[name] = value
    placed[name] = value
end

-- What the stock require has in package.loaded while it loads a module, and after that fails. PUC-Lua has nothing.
local stockLoading
do
    local name = 'Support.extra stock require'
    package.preload[name] = function() stockLoading = loaded[name] end
    stockRequire(name)
    package.preload[name], loaded[name] = nil, nil
end

-- These add what was tried to the error message of the stock require. There is no such file by the time it runs.
local searchers = {}
for index = 1, 2 do
    searchers[index] = function(name)
        local nestedName = select(index, moduleFiles(name))
        return '\n\tno archive or relative file found for ' .. name .. ' as ' .. nestedName
    end
    table.insert(package.searchers, index, searchers[index])
end

-- Whether a searcher that a script put before these has the module.
local function foundBefore(name)
    for _, searcher in ipairs(package.searchers) do
        if searcher == searchers[1] then return false end
        local success, loader = pcall(searcher, name)
        if not success or type(loader) == 'function' then return true end
    end
    return true -- A script took them out.
end

local function hasStock(name)
    for _, searcher in ipairs(package.searchers) do
        local success, loader = pcall(searcher, name)
        if not success or type(loader) == 'function' then return true end
    end
    return false
end

local function loadModule(name, file, actualName, key)
    if loading[key] then error('loop or previous error loading module \'' .. name .. '\'', 3) end
    local func, msg = loadstring(file, '@' .. actualName)
    if not func then error(msg, 0) end
    local previousModule, previousPlaced, previousFile = loaded[name], placed[name], loadingFile[name]
    place(name, nil)
    loaded[key] = nil
    loadingFile[name] = key
    loading[key] = true
    local success, ret = pcall(runAs, func, actualName, name, actualName)
    loading[key] = nil
    local current = loaded[name]
    if current == placed[name] then
        current = nil
    elseif loadingFile[name] ~= key then
        -- Meanwhile someone else got a stock module of this name.
        if current ~= stockLoading then stockModule[name] = current end
        current = nil
    end
    loadingFile[name] = previousFile
    if not success then
        loaded[key] = nil
        loaded[name], placed[name] = previousModule, previousPlaced
        error(ret, 0)
    end
    -- A module may put itself in package.loaded instead of returning a value.
    if ret == nil then ret = current end
    if ret == nil then ret = loaded[key] end
    if ret == nil then ret = true end
    loaded[key] = ret
end

require = function(name)
    if type(name) ~= 'string' then return stockRequire(name) end
    local current = loaded[name] or nil -- A false there is no module, as in the stock require.
    if current ~= nil and current == stockLoading then return stockRequire(name) end
    if current ~= nil and current ~= placed[name] then
        if loadingFile[name] then
            -- The module put itself there and isn't done yet.
            loaded[loadingFile[name]] = current
            placed[name] = current
        elseif fromStock[name] then
            stockModule[name] = current
        else
            return current -- The emulator or a script put this one there.
        end
    end

    local caller = requireCaller()
    local where = (caller or '') .. '\n' .. name
    local key = files[where]
    if key == nil or current == nil or (key and not loaded[key]) then
        local file, actualName
        key = nil
        if not foundBefore(name) then file, actualName, key = openModule(name, caller) end
        if file then
            -- Not after another caller's file gave a false.
            local cleared = current == nil and loaded[name] ~= placed[name]
            if cleared or not loaded[key] then loadModule(name, file, actualName, key) end
        end
        files[where] = key or false
    end
    if key then
        place(name, loaded[key])
        return loaded[key]
    end

    -- There is no such file for this caller, but the name may stand for one that another caller got.
    if current ~= nil then
        if current ~= placed[name] then return current end
        if stockModule[name] ~= nil then
            loaded[name], placed[name] = stockModule[name], nil
            return loaded[name]
        end
        if not hasStock(name) then return current end
    end
    place(name, nil)
    stockModule[name] = nil
    fromStock[name] = true
    loadingFile[name] = nil -- What appears there from now on is not from that file.
    return stockRequire(name) -- As a tail call, for the position in its error messages.
end
_G.require = require

Support.extra = {
    loadfile = function(name)
        local file, actualName = Support._internal.loadfile(name, forwardedFrom())
        return loadstring(file, '@' .. actualName)
    end,

    dofile = function(name)
        local file, actualName = Support._internal.loadfile(name, forwardedFrom())
        local func, msg = loadstring(file, '@' .. actualName)
        if func then return runAs(func, actualName) end
        error(msg)
    end,

    open = function(name)
        return Support.File._createFileWrapper(ffi.cast('LuaFile*', Support._internal.open(name, forwardedFrom())))
    end,

    safeFFI = function(name, func, ...)
        local status, ret = pcall(func, ...)
        if status then return ret end
        error('FFI call failed in ' .. name .. ': ' .. ret)
    end,

    djbHash = function(str) return C.djbHash(str, #str) end,
}

-- nil reaches C as a null pointer, which most functions there don't expect.
Support._internal.notNil = function(value, what)
    if value == nil then error(what .. ' cannot be nil', 3) end
    return value
end
-- )EOF"
