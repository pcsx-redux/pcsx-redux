---
description: "How to set execution, read and write breakpoints on PlayStation code from Lua in PCSX-Redux, and run your own function when they trigger."
---

# Breakpoints
If the debugger is activated, and while using the interpreter, the Lua code can insert powerful breakpoints using the following API:

Breakpoints added while the debugger is off are accepted, but won't trigger until it is turned on, either with the `-debugger` command line flag or from the configuration menu. `PCSX.addBreakpoint` prints a warning in that case.

```lua
PCSX.addBreakpoint(address, type, width, cause, invoker, label)
```

**Important**: the return value of this function will be an object that represents the breakpoint itself. If this object gets garbage collected, the corresponding breakpoint will be removed. Thus it is important to store it somewhere that won't get garbage collected right away.

The only mandatory argument is `address`, which will by default place an execution breakpoint at the corresponding address. The second argument `type` is an enum which can be represented by one of the following strings: `'Exec'`, `'Read'`, `'Write'`, `'Cop0Read'`, `'Cop0Write'`, `'GprRead'`, `'GprWrite'`, and will set the breakpoint type accordingly. The last four watch registers, and are described below. The third argument `width` is the width of the breakpoint, which indicates how many bytes should intersect from the base address with operations done by the emulated CPU in order to actually trigger the breakpoint. The fourth argument `cause` is a string that will be displayed in the logs about why the breakpoint triggered. It will also be displayed in the Breakpoint Debug UI. And the fifth and final argument `invoker` is a Lua function that will be called whenever the breakpoint is triggered. By default, this will simply call `PCSX.pauseEmulator()`. The optional sixth argument `label` is a string naming the breakpoint in the Breakpoint Debug UI; when absent or empty, the `cause` is used. If `cause` is a function and `invoker` is omitted, the function is taken as the invoker. If the invoker returns `false`, the breakpoint will be permanently removed, permitting temporary breakpoints for example. The signature of the invoker callback is:

```lua
function(address, width, cause)
    -- body
end
```

The `address` parameter will contain the address that triggered the breakpoint. For `'Exec'` breakpoints, this is going to be the same as the current `pc`, but for `'Read'` and `'Write'`, it's going to be the actual accessed address. The `width` parameter will contain the width of the access that triggered the breakpoint, which can be different from what the breakpoint is monitoring. And the `cause` parameter will contain a string describing the reason for the breakpoint; the latter may or may not be the same as what was passed to the `addBreakpoint` function. Note that you don't need to strictly adhere to the signature, and have zero, one, two, or three arguments for your invoker callback. The return value of the invoker callback is also optional.

For example, these two examples are well formed and perfectly valid:

```lua
bp1 = PCSX.addBreakpoint(0x80000000, 'Write', 0x80000, 'Write tracing', function(address, width, cause)
    local regs = PCSX.getRegisters()
    local pc = regs.pc
    print('Writing at ' .. address .. ' from ' .. pc .. ' with width ' .. width .. ' and cause ' .. cause)
end)

bp2 = PCSX.addBreakpoint(0x80030000, 'Exec', 4, 'Shell reached - pausing', function()
    PCSX.pauseEmulator()
    return false
end)
```

The returned breakpoint object will have a few methods attached to it:

- `:disable()`
- `:enable()`
- `:isEnabled()`
- `:remove()`

- `:setSkipKernel(skip)`
- `:skipsKernel()`

The last two only matter for register breakpoints, see below.

A removed breakpoint will no longer have any effect whatsoever, and none of its methods will do anything. Remember it is possible for the user to still manually remove a breakpoint from the UI.

A Lua error raised by the invoker is caught, reported in the Lua console, and the breakpoint is deleted, as if the invoker had returned `false`. The invoker can still catch its own errors with `pcall` to keep the breakpoint alive. For example:

```lua
local someActualFunction = function(address, width, cause)
    -- body
end
bp = PCSX.addBreakpoint(0x80030000, 'Write', 4, 'Shell write tracing', function(address, width, cause)
    local success, msg = pcall(function()
        someActualFunction(address, width, cause)
    end)
    if not success then
        print('Error while running Lua breakpoint callback: ' .. msg)
    end
end)
```

This will ensure that the breakpoint will never crash the emulator, and will instead display the error in the logs, but it will also slow down the execution of the breakpoint. It's up to the user to decide whether or not this is acceptable.

It is safe to add or remove breakpoints from within a breakpoint callback, but it's not safe to remove the breakpoint that is currently being executed. For this specific case, simply return `false` from the invoker callback, and the breakpoint will be removed after the callback returns.

## COP0 breakpoints

The `'Cop0Read'` and `'Cop0Write'` types break when the CPU runs an `mfc0` or an `mtc0` on a COP0 register. For these, `address` is the COP0 register number, such as 3 for `BPC`, 7 for `DCIC`, 12 for `SR` or 14 for `EPC`, and `width` is the count of consecutive registers to watch, 1 by default. Unlike the other types, they trigger with the interpreter as well as with the dynarec, whether the debugger is enabled or not. They don't trigger inside a [guest call](guest-calls.md).

The invoker runs before the move. When it pauses the emulation, the move completes and the CPU stops right after it, so the paused `pc` is the next instruction, or the branch target when the move sat in a delay slot. The invoker's `address` is the register number, its `width` is 1, and its `cause` names the move and the PC it ran from, such as `mtc0 BPC (r3) = 80123456 at 80100008`. As with `'Write'` breakpoints, the register still holds its old value when the invoker runs.

The kernel moves COP0 registers all the time: the exception handler reads `CAUSE` and `EPC` on every interrupt, for instance. Calling `:setSkipKernel(true)` on a breakpoint makes it ignore the moves run from the kernel, meaning from the BIOS ROM or from the first 64kB of RAM, which is where the kernel copies itself. `:setSkipKernel(false)` turns it back off, and `:skipsKernel()` returns the current setting.

For example, this logs every write to the hardware breakpoint registers made outside of the kernel, which is a common trick for copy protections and anti-debugging code:

```lua
cop0bps = {}
for _, reg in ipairs({ 3, 5, 7, 9, 11 }) do
    local bp = PCSX.addBreakpoint(reg, 'Cop0Write', 1, 'COP0 debug registers', function(address, width, cause)
        print(cause)
    end)
    bp:setSkipKernel(true)
    cop0bps[#cop0bps + 1] = bp
end
```

The Breakpoints window can create the same breakpoints: pick `COP0 Read` or `COP0 Write` as the type, check the registers to watch, and optionally `Outside the kernel only`.

## CPU register breakpoints

The `'GprRead'` and `'GprWrite'` types break on the instructions that use or set a general purpose register. `address` is the register number, from 1 to 31, then 32 for `lo` and 33 for `hi`, and `width` is the count of consecutive registers to watch, 1 by default. Like the memory breakpoints, they need the interpreter with the debugger enabled. `:setSkipKernel(true)` works on them too, and is usually what you want, as every interrupt goes through most of the registers.

`'GprRead'` triggers before the instruction runs, and `'GprWrite'` after it did, even when the register keeps the same value. The `cause` holds the value and the address of the instruction, such as `write v0 = 00000123 at 80100004`. A load triggers when it runs, with the value it is bringing in, even though the register only changes after the next instruction. An instruction that raises an exception triggers no write, and neither do the registers set by the emulator itself, such as the results of a PCdrv call.

For example, this logs where a function's return value is set to an error code:

```lua
v0bp = PCSX.addBreakpoint(2, 'GprWrite', 1, 'v0', function(address, width, cause)
    if cause:find('= ffffffff', 1, true) then print(cause) end
end)
v0bp:setSkipKernel(true)
```

In the UI, right-click a value in the Registers window and pick `Break on read` or `Break on write`, or use the `Register Read` and `Register Write` types of the Breakpoints window, which also take a condition on the value.
