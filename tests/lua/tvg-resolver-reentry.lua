-- thorvg calls a Lottie picture's asset resolver, a Lua callback, from inside setFrame: here for a
-- text layer whose font isn't loaded, so on every frame. With the hot thresholds at 1, the loop is
-- compiled while it only drives an animation without assets, then the same compiled call reaches
-- the one that calls the resolver. If the setFrame wrapper can be part of a trace, LuaJIT refuses
-- the callback and the process dies.
jit.opt.start('hotloop=1', 'hotexit=1')
local header = [[{"v":"5.7.0","fr":30,"ip":0,"op":60,"w":100,"h":100,"ddd":0,"assets":[],]]
local plain = header .. [["layers":[]}]]
local text = header .. [[
"fonts":{"list":[{"fName":"NoSuchFont","fFamily":"NoSuchFont","fStyle":"Regular","ascent":75}]},
"layers":[{"ddd":0,"ind":1,"ty":5,"nm":"t","sr":1,"ip":0,"op":60,"st":0,"bm":0,
"ks":{"o":{"a":0,"k":100},"r":{"a":0,"k":0},"p":{"a":0,"k":[10,50,0]},"a":{"a":0,"k":[0,0,0]},
"s":{"a":0,"k":[100,100,100]}},
"t":{"d":{"k":[{"s":{"s":20,"f":"NoSuchFont","t":"hello","j":0,"tr":0,"lh":24,"ls":0,"fc":[1,0,0]},"t":0}]},
"p":{},"m":{"g":1,"a":{"a":0,"k":[0,0]}},"a":[]}}]}]]
local calls = 0
local function load(json)
    local anim = tvg.LottieAnimation()
    local picture = anim:getPicture()
    picture:setAssetResolver(function(paint, src, data)
        calls = calls + 1
        return false
    end, nil)
    if picture:loadData(json, #json, 'lottie+json', nil, true) ~= 0 then PCSX.quit(2) end
    return anim
end
local anims = { load(plain), load(text) }
local n = 2000
-- The animation is picked without a branch, so the compiled loop has no guard telling them apart.
for i = 1, n do anims[1 + math.floor(i / (n / 2 + 1))]:setFrame(i % 60) end
print(string.format('resolver calls %d over %d frames', calls, n / 2))
-- A picture belongs to its animation, and has to keep it alive.
local weak = setmetatable({}, { __mode = 'v' })
local function orphanPicture()
    local animation = tvg.LottieAnimation()
    weak.animation = animation
    return animation:getPicture()
end
local picture = orphanPicture()
collectgarbage()
collectgarbage()
local kept = weak.animation ~= nil and picture:setOpacity(128) == 0
print('animation kept alive by its picture', kept)
picture = nil
-- Released before quitting: a Lottie text animation finalized by lua_close crashes in ~TextImpl.
anims = nil
collectgarbage()
collectgarbage()
PCSX.quit(calls == n / 2 and kept and 0 or 1)
