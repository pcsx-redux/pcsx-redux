local support_root = path.join(os.scriptdir(), "..", "..")

includes(path.join(support_root, "tools", "xmake"))

common_rules()

-- The input is decoded and resampled through ffmpeg, with src/support's
-- ffmpeg-audio-file.cc. Without the four libraries the tool is built with
-- PCSX_NO_FFMPEG, and only reads WAV files at their own sample rate.
local ffmpeg = {"pkgconfig::libavcodec", "pkgconfig::libavformat",
                "pkgconfig::libavutil", "pkgconfig::libswresample"}
add_requires(ffmpeg, {optional = true})

target("pcsx.vag", function ()
    common_tool()
    add_packages(ffmpeg)
    on_config(function (target)
        local found = true
        for _, name in ipairs(ffmpeg) do
            found = found and target:pkg(name) ~= nil
        end
        if found then
            target:add("files", path.join(support_root, "src", "support", "ffmpeg-audio-file.cc"))
        else
            target:add("defines", "PCSX_NO_FFMPEG")
        end
    end)
end)
