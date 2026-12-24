local function play(mode, field)
    local words = {
        0x01000001, 0x08000000 + mode, -- GP1(08h)
        0x00000004, 0xe1000000, 0xe3000000, 0xe4077e7f, 0xe5000000, -- drawing to the display area off
        0x05000000, -- trace begin
    }
    if field then
        words[#words + 1] = 0x07000001
        words[#words + 1] = field
    end
    for _, w in ipairs({ 0x00000003, 0x600000ff, 0x00000000, 0x00100010, 0x02000000 }) do
        words[#words + 1] = w
    end
    local bytes = { 'PSXGPUDUMPv1r1\0\0' }
    for _, w in ipairs(words) do
        bytes[#bytes + 1] = string.char(w % 256, math.floor(w / 256) % 256, math.floor(w / 65536) % 256,
                                        math.floor(w / 16777216))
    end
    local path = os.tmpname()
    local out = io.open(path, 'wb')
    out:write(table.concat(bytes))
    out:close()
    local player = PCSX.GPU.DumpPlayer
    local rows = '-'
    if player.load(path) and player.step() then
        local vram = tostring(player.getVRAM())
        rows = ''
        for y = 0, 7 do
            local o = y * 2048 + 1
            rows = rows .. ((vram:byte(o) + vram:byte(o + 1) ~= 0) and '#' or '.')
        end
    end
    player.unload()
    os.remove(path)
    return rows
end

local ok = true
local function check(name, got, expected)
    if got ~= expected then ok = false end
    print(string.format('%s: rows %s, expected %s', name, got, expected))
end

for name, mode in pairs({ NTSC = 0x27, PAL = 0x2f }) do
    check(name .. ' 480i, no field packet', play(mode, nil), '########')
    check(name .. ' 480i, field 0', play(mode, 0), '.#.#.#.#')
    check(name .. ' 480i, field 1', play(mode, 1), '#.#.#.#.')
end
PCSX.quit(ok and 0 or 1)
