-- Prints 20000 characters through B0h(3Dh) with an interrupt every hundred cycles or so. An
-- interrupt taken on the way into the call returns to it, and the character must still be seen once.
local function put(address, source)
    PCSX.Assembler.New():parse(source):compileToMemory(PCSX.getMemPtr(), address, 0x80000000)
end
local frames = 0
BiosPutcharVsync = PCSX.Events.createEventListener('GPU::Vsync', function()
    frames = frames + 1
    if frames == 60 then
        put(0x80000080, [[
    lui   $k1, 0x1f80
    sw    $zero, 0x1070($k1)
    mfc0  $k0, $epc
    nop
    jr    $k0
    rfe
]])
        put(0x800000b0, [[
    jr    $ra
    nop
]])
        put(0x80100000, [[
    mtc0  $zero, $sr
    lui   $s0, 0x1f80
    li    $t0, 97
    sw    $t0, 0x1128($s0)
    li    $t0, 0x58
    sw    $t0, 0x1124($s0)
    li    $t0, 0x40
    sw    $zero, 0x1070($s0)
    sw    $t0, 0x1074($s0)
    li    $t0, 0x401
    mtc0  $t0, $sr
    li    $s1, 20000
    li    $a0, 0x30
    li    $t2, 0xb0
    li    $t1, 0x3d
    jalr  $t2
    nop
    addiu $a0, $a0, 1
    li    $t0, 0x3a
    bne   $a0, $t0, 2
    addiu $s1, $s1, -1
    li    $a0, 0x30
    bne   $s1, $zero, -10
    nop
    sw    $zero, 0x1074($s0)
    li    $a0, 10
    jalr  $t2
    nop
    lui   $t1, 0x8011
    li    $t0, 0x600d
    sw    $t0, 0($t1)
    b     -1
    nop
]])
        PCSX.invalidateCache()
        PCSX.getRegisters().pc = 0x80100000
    elseif frames > 60 and ffi.cast('uint32_t*', PCSX.getMemPtr())[0x110000 / 4] == 0x600d then
        PCSX.quit(0)
    elseif frames > 300 then
        PCSX.quit(1)
    end
end)
