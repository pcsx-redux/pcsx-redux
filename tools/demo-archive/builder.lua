--   Copyright (C) 2026 PCSX-Redux authors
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

-- Makes a demo archive: a zip with programs in it, and a player for them. Opening the archive in PCSX-Redux,
-- or giving it with -archive, shows the player.
--
-- With a window:
--     pcsx-redux -dofile tools/demo-archive/builder.lua
-- From a script, or from the command line, where each item is a file name, or a table with a file and a title:
--     pcsx-redux -no-ui -dofile tools/demo-archive/builder.lua \
--         -exec "DemoArchive.build('demo.zip', { 'intro.ps-exe', { file = 'song.minipsf', title = 'A song' } })
--         PCSX.quit()"
--
-- The items are PS-EXE files, or anything else that can be loaded as a binary, PSF and minipsf included. The
-- libraries of a minipsf go into the archive with it.

local bit = require('bit')

DemoArchive = {}

local crcTable = {}
for i = 0, 255 do
    local c = i
    for _ = 1, 8 do c = bit.bxor(bit.rshift(c, 1), bit.band(c, 1) ~= 0 and 0xedb88320 or 0) end
    crcTable[i] = c
end

local function crc32(data)
    local c = -1
    for i = 1, #data do
        c = bit.bxor(bit.rshift(c, 8), crcTable[bit.band(bit.bxor(c, data:byte(i)), 0xff)])
    end
    return bit.bnot(c) % 0x100000000
end

local function u16(n) return string.char(n % 256, math.floor(n / 256) % 256) end
local function u32(n) return u16(n % 65536) .. u16(math.floor(n / 65536)) end

-- Members get stored as they are. The bulk of a PSF is compressed already.
local function makeZip(members)
    local out, directory, offset = {}, {}, 0
    for _, member in ipairs(members) do
        -- Version 2.0, names in UTF-8, no compression, 1980-01-01.
        local common = u16(20) .. u16(0x800) .. u16(0) .. u16(0) .. u16(0x21) .. u32(crc32(member.data)) ..
                           u32(#member.data) .. u32(#member.data) .. u16(#member.name) .. u16(0)
        local header = 'PK\3\4' .. common .. member.name
        directory[#directory + 1] = 'PK\1\2' .. u16(20) .. common .. u16(0) .. u16(0) .. u16(0) .. u32(0) ..
                                        u32(offset) .. member.name
        out[#out + 1] = header
        out[#out + 1] = member.data
        offset = offset + #header + #member.data
    end
    directory = table.concat(directory)
    out[#out + 1] = directory
    out[#out + 1] = 'PK\5\6' .. u16(0) .. u16(0) .. u16(#members) .. u16(#members) .. u32(#directory) .. u32(offset) ..
                        u16(0)
    return table.concat(out)
end

local function splitPath(path)
    local directory, name = path:match('^(.*[/\\])([^/\\]*)$')
    return directory or '', name or path
end

local function readFile(path)
    local file = Support.File.open(path)
    if file:failed() then return nil end
    -- No program for this machine is anywhere near.
    if file:size() > 64 * 1024 * 1024 then error(path .. ' is too large') end
    local data = tostring(file:read(file:size()))
    file:close()
    return data
end

-- The tags of a PSF, or nil for another kind of file: the ones for people, and the libraries as the loader sees
-- them, which takes the last one of each, and doesn't look any further once a number is missing.
local function psfTags(data)
    if data:sub(1, 4) ~= 'PSF\1' then return nil end
    local function u32At(pos)
        local a, b, c, d = data:byte(pos, pos + 3)
        if not d then return 0 end
        return a + b * 0x100 + c * 0x10000 + d * 0x1000000
    end
    local tags, raw, libraries = {}, {}, {}
    local text = data:sub(17 + u32At(5) + u32At(9))
    if text:sub(1, 5) ~= '[TAG]' then return tags, libraries end
    for line in text:sub(6):gmatch('[^\r\n]+') do
        local key, value = line:match('^([^=]*)=(.*)$')
        if key then
            raw[key] = value
            key, value = key:match('^%s*(.-)%s*$'):lower(), value:match('^%s*(.-)%s*$')
            tags[key] = tags[key] and tags[key] .. ' ' .. value or value
        end
    end
    libraries[1] = raw._lib
    local number = 2
    while raw['_lib' .. number] do
        libraries[#libraries + 1] = raw['_lib' .. number]
        number = number + 1
    end
    return tags, libraries
end

-- "seconds", "minutes:seconds" or "hours:minutes:seconds", with decimals.
local function parseTime(text)
    if not text then return nil end
    local seconds = 0
    for part in text:gsub(',', '.'):gmatch('[^:]+') do
        local number = tonumber(part)
        if not number then return nil end
        seconds = seconds * 60 + number
    end
    return seconds > 0 and seconds or nil
end

-- What the player shows for this file, before anyone gives it another title.
function DemoArchive.describe(path)
    local data = readFile(path)
    if not data then return nil, "Can't open " .. path end
    local _, name = splitPath(path)
    local title = name:gsub('%.[^.]*$', '')
    local tags = psfTags(data)
    local seconds
    if tags then
        if tags.title and tags.title ~= '' then
            title = tags.title
            if tags.game and tags.game ~= '' then title = tags.game .. ' - ' .. title end
        end
        local length = parseTime(tags.length)
        if length then seconds = length + (parseTime(tags.fade) or 0) end
    end
    return { file = path, title = title, seconds = seconds }
end

-- The path without its "." and ".." parts, or nil when it leads out of where it starts.
local function normalize(path)
    path = path:gsub('\\', '/')
    if path:match('^/') or path:match('^%a:') then return nil end
    local parts = {}
    for part in path:gmatch('[^/]+') do
        if part == '..' then
            if #parts == 0 then return nil end
            parts[#parts] = nil
        elseif part ~= '.' then
            parts[#parts + 1] = part
        end
    end
    return table.concat(parts, '/')
end

-- Adds a file, and the ones it needs next to it. The files of a directory stay together in the archive, so that
-- the songs of a game share their library. `name` is where the file is from that directory.
local function addFile(state, directory, name, inside, depth)
    local key = inside .. name
    -- Seen before, but what it needs may have been too deep then.
    local seen = state.names[key]
    if seen and seen <= depth then return key end
    local data = readFile(directory .. name)
    if not data then return nil end
    state.names[key] = depth
    if not seen then state.members[#state.members + 1] = { name = key, data = data } end
    local below = splitPath(name)
    local _, libraries = psfTags(data)
    if libraries and depth < 10 then
        for _, library in ipairs(libraries) do
            local path = normalize(below .. library)
            if not path then error(directory .. name .. ' has its library ' .. library .. ' outside of its directory') end
            if not addFile(state, directory, path, inside, depth + 1) then
                error(directory .. name .. ' needs ' .. library .. ', which is not there')
            end
        end
    end
    -- Goes under any program in this directory, when there is one.
    addFile(state, directory, below .. 'libps.exe', inside, depth)
    return key
end

-- The RAM is at 0, at 0x80000000 and at 0xa0000000.
local function inRAM(address)
    local segment = bit.rshift(address, 29)
    return (segment == 0 or segment == 4 or segment == 5) and bit.band(address, 0x1fffffff) < 8 * 1024 * 1024
end

-- Writes the archive. Raises an error, and writes nothing, when an item can't be loaded.
function DemoArchive.build(output, items, options)
    if type(output) ~= 'string' or output == '' then error('A demo archive needs a file name') end
    if type(items) ~= 'table' or #items == 0 then error('A demo archive needs at least one item') end
    options = options or {}
    local _, id = splitPath(output)
    id = id:gsub('%.[^.]*$', '')
    local state = { members = {}, names = {} }
    local directories, count = {}, 0
    local list = {}
    for _, item in ipairs(items) do
        if type(item) == 'string' then item = { file = item } end
        local described, message = DemoArchive.describe(item.file)
        if not described then error(message) end
        local directory = splitPath(item.file)
        if not directories[directory] then
            count = count + 1
            directories[directory] = count .. '/'
        end
        -- Says which library is missing, which the loader doesn't.
        local _, base = splitPath(item.file)
        local name = addFile(state, directory, base, directories[directory], 0)
        local memory = Support.File.mem4g()
        local info = PCSX.Binary.load(Support.File.open(item.file), memory)
        if not info or not info.pc then error(item.file .. ' is not a program') end
        -- Both ends, as a library can use another one of these than the file which needs it.
        if not inRAM(memory:lowestAddress()) or not inRAM(memory:highestAddress() - 1) then
            error(item.file .. ' loads outside of the RAM')
        end
        -- false is for no length, whatever the file says.
        local seconds = item.seconds
        if seconds == nil then seconds = described.seconds end
        list[#list + 1] = { name = name, title = item.title or described.title, seconds = seconds }
    end
    local player = Support.extra.open('player.lua')
    if player:failed() then error("Can't find player.lua, which has to be next to builder.lua") end
    -- A directory of its own, as other demo archives can be open at the same time.
    local content = {}
    for i, member in ipairs(state.members) do content[i] = member.name .. u32(crc32(member.data)) end
    local root = string.format('demo-%08x/', crc32(table.concat(content)))
    for _, member in ipairs(state.members) do member.name = root .. member.name end
    for i, item in ipairs(list) do
        list[i] = string.format('        { name = %q, title = %q, seconds = %s },', root .. item.name, item.title,
                                tostring(item.seconds))
    end
    local autoexec = string.format('local demo = {\n    id = %q,\n    title = %q,\n    items = {\n%s\n    },\n}\n\n', id,
                                   options.title or id, table.concat(list, '\n')) ..
                         tostring(player:read(player:size())):gsub('local demo = demo\n', '')
    table.insert(state.members, 1, { name = 'autoexec.lua', data = autoexec })
    local file = Support.File.open(output, 'TRUNCATE')
    if file:failed() then error("Can't write to " .. output) end
    local archive = makeZip(state.members)
    file:write(archive)
    file:close()
    -- A disk which is full only shows once it's closed.
    local written = Support.File.open(output)
    if written:failed() or written:size() ~= #archive or tostring(written:read(#archive)) ~= archive then
        error("Can't write all of " .. output)
    end
    written:close()
end

if not imgui then return end

-- Not there in a browser.
local uv = luv

local window = { open = true, items = {}, output = 'demo.zip', title = '', message = '' }

local function add(path)
    local success, item, message = pcall(DemoArchive.describe, path)
    if not success then item, message = nil, tostring(item) end
    if item then
        item.seconds = item.seconds and tostring(item.seconds) or ''
        window.items[#window.items + 1] = item
        window.message = ''
    else
        window.message = message
    end
end

local extensions = {}
for extension in ('exe psexe ps-exe psx cpe elf psf minipsf'):gmatch('%S+') do extensions[extension] = true end

local function browse(directory)
    local entries = {}
    local handle = uv.fs_scandir(directory)
    if handle then
        for name, kind in uv.fs_scandir_next, handle do
            if kind == 'link' then
                local stat = uv.fs_stat(directory .. '/' .. name)
                kind = stat and stat.type
            end
            local extension = name:match('%.([^.]*)$')
            if name:sub(1, 1) == '.' then
                -- Hidden.
            elseif kind == 'directory' then
                entries[#entries + 1] = { name = name, directory = true }
            elseif extension and extensions[extension:lower()] then
                entries[#entries + 1] = { name = name }
            end
        end
        table.sort(entries, function(a, b)
            if (a.directory or false) ~= (b.directory or false) then return a.directory or false end
            return a.name:lower() < b.name:lower()
        end)
    end
    window.directory, window.typed, window.entries = directory, directory, entries
end

local function parent(directory)
    local up = directory:match('^(.*)[/\\][^/\\]+[/\\]?$')
    if not up then return directory end
    -- The root, on Windows with its drive.
    if up == '' or up:match('^%a:$') then up = up .. '/' end
    return up
end

local function drawFiles()
    if not uv then
        local _
        _, window.path = imgui.extra.InputText('File', window.path or '')
        imgui.SameLine()
        if imgui.Button('Add') then add(window.path) end
        return
    end
    if not window.entries then browse(uv.cwd()) end
    imgui.SetNextItemWidth(-1)
    local changed, typed = imgui.extra.InputText('###directory', window.typed)
    if changed then
        window.typed = typed
        local stat = uv.fs_stat(typed)
        if stat and stat.type == 'directory' then browse(typed) end
    end
    imgui.safe.BeginChild('files', 0, 180, function()
        local go
        if imgui.Selectable('../') then go = parent(window.directory) end
        for i, entry in ipairs(window.entries) do
            local path = window.directory:gsub('/$', '') .. '/' .. entry.name
            if imgui.Selectable(entry.name .. (entry.directory and '/' or '') .. '###' .. i) then
                if entry.directory then
                    go = path
                else
                    add(path)
                end
            end
        end
        if go then browse(go) end
    end)
end

local function drawItems()
    local move, by
    for i, item in ipairs(window.items) do
        imgui.PushID(tostring(i))
        if imgui.Button('Up') then move, by = i, -1 end
        imgui.SameLine()
        if imgui.Button('Down') then move, by = i, 1 end
        imgui.SameLine()
        if imgui.Button('Remove') then move = i end
        imgui.SameLine()
        imgui.SetNextItemWidth(60)
        local _
        _, item.seconds = imgui.extra.InputText('s###seconds', item.seconds)
        imgui.SameLine()
        imgui.SetNextItemWidth(-1)
        _, item.title = imgui.extra.InputText('###title', item.title)
        imgui.PopID()
    end
    if not move then return end
    local item = table.remove(window.items, move)
    if by then table.insert(window.items, math.max(1, math.min(move + by, #window.items + 1)), item) end
end

local function create()
    local items = {}
    for i, item in ipairs(window.items) do
        local seconds = parseTime(item.seconds)
        if not seconds and item.seconds:match('%S') then
            window.message = '"' .. item.seconds .. '" is not a time in seconds, or in minutes:seconds'
            return
        end
        items[i] = { file = item.file, title = item.title, seconds = seconds or false }
    end
    local title = window.title ~= '' and window.title or nil
    local success, message = pcall(DemoArchive.build, window.output, items, { title = title })
    window.message = success and 'Created ' .. window.output or tostring(message)
end

local function draw()
    if not window.open then return end
    imgui.SetNextWindowSize(600, 560, imgui.constant.Cond.FirstUseEver)
    local _, open = imgui.safe.Begin('Demo archive builder', true, function()
        drawFiles()
        imgui.Separator()
        drawItems()
        imgui.Separator()
        local _
        _, window.title = imgui.extra.InputText('Title', window.title)
        _, window.output = imgui.extra.InputText('Archive', window.output)
        if imgui.Button('Create') then create() end
        imgui.PushTextWrapPos(0)
        imgui.TextUnformatted(window.message)
        imgui.PopTextWrapPos()
    end)
    window.open = open
end

local before = DrawImguiFrame
function DrawImguiFrame()
    if before then before() end
    draw()
end
