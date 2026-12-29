-- nil where a string is expected ends in a Lua error that pcall can catch, never in a crash.

lu = require 'luaunit'

TestNilArguments = {}

local function check(name, f)
    local ok, message = pcall(f)
    lu.assertFalse(ok, name)
    lu.assertStrContains(tostring(message), 'cannot be nil', false, name)
end

function TestNilArguments:test_open()
    check('open', function() Support.File.open(nil) end)
    check('open for writing', function() Support.File.open(nil, 'TRUNCATE') end)
    check('download', function() Support.File.open(nil, 'DOWNLOAD_URL') end)
    local wait = coroutine.create(function() Support.File.open(nil, 'DOWNLOAD_URL_AND_WAIT') end)
    check('download and wait', function()
        local ok, message = coroutine.resume(wait)
        if not ok then error(message, 0) end
    end)
    check('open in an iso', function() PCSX.getCurrentIso():createReader():open(nil) end)
end

function TestNilArguments:test_the_error_names_the_caller()
    local ok, message = pcall(function() Support.File.open(nil) end)
    lu.assertFalse(ok)
    lu.assertStrContains(message, 'nil-arguments.lua')
end

function TestNilArguments:test_saves()
    check('HWEvents.save', function() PCSX.HWEvents.save(nil) end)
    check('HWEvents.load', function() PCSX.HWEvents.load(nil) end)
    check('savePprof', function() PCSX.Profiler.savePprof(nil) end)
    check('saveCallgrind', function() PCSX.Profiler.saveCallgrind(nil) end)
    check('Trace.save', function() PCSX.CPU.Trace.save(nil) end)
    check('Trace.load', function() PCSX.CPU.Trace.load(nil) end)
    check('Trace.exportText', function() PCSX.CPU.Trace.exportText(nil) end)
end

function TestNilArguments:test_iso_builder_identifiers()
    local builder = PCSX.isoBuilder(Support.File.buffer())
    for _, name in ipairs({
        'System', 'Volume', 'VolSet', 'Publisher', 'DataPreparer', 'Application', 'CopyrightFile', 'AbstractFile',
        'BibliographicFile',
    }) do check(name, function() builder['set' .. name .. 'Ident'](builder, nil) end) end
end

function TestNilArguments:test_iso_builder_files()
    local builder = PCSX.isoBuilder(Support.File.buffer())
    local root = builder:createRoot()
    check('createDir', function() builder:createDir(root, nil) end)
    check('createFile', function() builder:createFile(root, nil, Support.File.buffer()) end)
    check('createAudioFile', function() builder:createAudioFile(root, nil) end)
    check('writeSector', function() builder:writeSector(nil, 2352, 'RAW') end)
end

function TestNilArguments:test_pointers()
    local file = Support.File.buffer()
    check('write', function() file:write(nil, 5) end)
    check('writeAt', function() file:writeAt(nil, 5, 0) end)
    check('read', function() file:read(nil, 5) end)
    check('readAt', function() file:readAt(nil, 5, 0) end)
    check('buffer', function() Support.File.buffer(nil, 10) end)
    lu.assertEquals(file:size(), 0)
end

function TestNilArguments:test_strings_still_work()
    lu.assertTrue(Support.File.open('this-file-does-not-exist'):failed())
    PCSX.isoBuilder(Support.File.buffer()):setVolumeIdent('VOLUME')
end
