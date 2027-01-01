/***************************************************************************
 *   Copyright (C) 2022 PCSX-Redux authors                                 *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.           *
 ***************************************************************************/

#include "gui/widgets/gpulogger.h"

#include <algorithm>
#include <iterator>

#include "core/gpulogger.h"
#include "core/psxemulator.h"
#include "core/system.h"
#include "fmt/format.h"
#include "support/imgui-helpers.h"

namespace {

// Draws the outline of a command's write footprint. The footprint comes as triangles, and an edge shared by two
// triangles lying on opposite sides of it is the inside diagonal of a quad or a rectangle, so it is skipped. Two
// triangles on the same side of an edge overlap (a degenerate quad), and that edge is drawn once.
template <typename ToScreen, typename Emit>
void outlineNode(PCSX::GPU::Logged& logged, ToScreen&& toScreen, Emit&& emit) {
    struct Edge {
        PCSX::OpenGL::ivec2 a, b, opposite;
        // Which side of the edge the rest of its triangle lies on.
        int side() {
            // A logged variable size rectangle keeps its unmasked 16 bits size, so the products can pass 32 bits.
            const int64_t s =
                int64_t(b.x() - a.x()) * (opposite.y() - a.y()) - int64_t(b.y() - a.y()) * (opposite.x() - a.x());
            return (s > 0) - (s < 0);
        }
        bool same(const Edge& o) const {
            auto eq = [](PCSX::OpenGL::ivec2 p, PCSX::OpenGL::ivec2 q) { return p.x() == q.x() && p.y() == q.y(); };
            return (eq(a, o.a) && eq(b, o.b)) || (eq(a, o.b) && eq(b, o.a));
        }
    };
    // Large enough for the wrapped copies of a quad; anything past it is simply not deduplicated.
    Edge edges[24];
    unsigned count = 0;
    bool overflow = false;
    logged.getVertices(
        [&](auto v1, auto v2, auto v3) {
            for (auto& e : {Edge{v1, v2, v3}, Edge{v2, v3, v1}, Edge{v3, v1, v2}}) {
                if (count < std::size(edges)) {
                    edges[count++] = e;
                } else {
                    overflow = true;
                    emit(toScreen(e.a), toScreen(e.b));
                }
            }
        },
        PCSX::GPU::Logged::PixelOp::WRITE);
    for (unsigned i = 0; i < count; i++) {
        bool skip = false;
        for (unsigned j = 0; j < count; j++) {
            if (i == j || !edges[i].same(edges[j])) continue;
            // Sides are compared in the same edge direction.
            const int si = edges[i].side();
            const int sj = (edges[i].a.x() == edges[j].a.x() && edges[i].a.y() == edges[j].a.y()) ? edges[j].side()
                                                                                                  : -edges[j].side();
            if (si * sj < 0 || j < i) {
                skip = true;
                break;
            }
        }
        if (!skip || overflow) emit(toScreen(edges[i].a), toScreen(edges[i].b));
    }
}

}  // namespace

PCSX::Widgets::GPULogger::GPULogger(bool& show, std::vector<std::string>& favorites)
    : m_show(show), m_listener(g_system->m_eventBus), m_saveDialog([]() { return _("Save GPU frame"); }, favorites) {
    m_listener.listen<Events::GUI::VRAMHover>([this](auto event) {
        if (!m_filterProbing) return;
        m_filter.x = event.x;
        m_filter.y = event.y;
    });
    m_listener.listen<Events::GUI::VRAMClick>([this](auto event) {
        if (!m_filterProbing) return;
        m_filter.x = event.x;
        m_filter.y = event.y;
        m_filterProbing = false;
    });
}

void PCSX::Widgets::GPULogger::draw(PCSX::GPULogger* logger, const char* title, bool replayAllowed) {
    m_hoveredNode = nullptr;
    if (!ImGui::Begin(title, &m_show, ImGuiWindowFlags_MenuBar)) {
        ImGui::End();
        return;
    }

    drawMenuBar();
    drawLoggerOptions(logger);
    drawSaveFrame(logger, replayAllowed);
    NodeFlags flags;
    flags.setHighlightRange = m_setHighlightRange;
    m_setHighlightRange = false;
    drawNodeButtons(flags);
    drawHighlightOptions(flags);
    if (logger->followsEmulator()) drawOutputOptions();
    drawVramBreakpoints(logger);

    ImGui::Separator();
    drawFrameStats(logger);
    ImGui::Separator();
    ImGui::BeginChild("DrawCalls");

    GPU::Logged::Origin origin = GPU::Logged::Origin::REPLAY;
    uint32_t value = 0;
    uint32_t length = 0;
    int n = 0;

    drawEarlierNodes(logger, flags);
    for (auto& logged : logger->m_list) {
        // These act on the whole log, the commands the filter hides included.
        if (flags.disableFromHere) logged.enabled = false;
        if (flags.removeHighlight) logged.highlight = false;
        if (m_filterEnabled && !logged.isInside(m_filter.x, m_filter.y)) {
            // A new highlight span replaces the whole selection, and only covers listed commands.
            if (flags.setHighlightRange) logged.highlight = false;
            continue;
        }
        ImGui::PushID(n);
        if (m_showOrigins) {
            if ((logged.origin != GPU::Logged::Origin::REPLAY) &&
                ((origin != logged.origin) || (value != logged.value) || (length != logged.length))) {
                origin = logged.origin;
                value = logged.value;
                length = logged.length;
                drawOrigin(logged);
            }
        }
        drawNode(logger, logged, n, flags);
        n++;
        ImGui::PopID();
    }

    ImGui::EndChild();
    ImGui::End();

    handleSaveDialog(logger, replayAllowed);

    if (m_replay && replayAllowed) {
        logger->replay(logger->gpu());
    }

    m_hoveredNode = flags.tempHighlight;
    logger->highlight(flags.tempHighlight, flags.tempHighlight && ImGui::GetIO().KeyCtrl);
}

void PCSX::Widgets::GPULogger::drawEarlierNodes(PCSX::GPULogger* logger, NodeFlags& flags) {
    bool listed = false;
    uint64_t frame = 0;
    int n = 0;
    ImGui::PushID("Earlier");
    for (auto& logged : logger->m_earlier) {
        // A new highlight span replaces the whole selection, and only covers the logged frame.
        if (flags.removeHighlight || flags.setHighlightRange) logged.highlight = false;
        if (!m_filterEnabled || !logged.isInside(m_filter.x, m_filter.y)) continue;
        if (!listed || (frame != logged.frame)) {
            frame = logged.frame;
            ImGui::SeparatorText(fmt::format(f_("Frame {}"), frameNumber(frame)).c_str());
        }
        listed = true;
        ImGui::PushID(n);
        drawNode(logger, logged, n++, flags, true);
        ImGui::PopID();
    }
    ImGui::PopID();
    if (listed) ImGui::SeparatorText(_("Logged frame"));
}

void PCSX::Widgets::GPULogger::drawMenuBar() {
    if (ImGui::BeginMenuBar()) {
        if (ImGui::BeginMenu(_("Settings"))) {
            auto& colorFormat = m_settings.colorFormat;
            if (ImGui::BeginMenu(_("Color Format"))) {
                if (ImGui::MenuItem(_("None"), nullptr,
                                    colorFormat == GPU::Logged::DrawLogSettings::ColorFormat::None)) {
                    colorFormat = GPU::Logged::DrawLogSettings::ColorFormat::None;
                }
                if (ImGui::MenuItem(_("Expanded"), nullptr,
                                    colorFormat == GPU::Logged::DrawLogSettings::ColorFormat::Expanded)) {
                    colorFormat = GPU::Logged::DrawLogSettings::ColorFormat::Expanded;
                }
                if (ImGui::MenuItem("HTML", nullptr, colorFormat == GPU::Logged::DrawLogSettings::ColorFormat::HTML)) {
                    colorFormat = GPU::Logged::DrawLogSettings::ColorFormat::HTML;
                }
                ImGui::EndMenu();
            }
            ImGui::EndMenu();
        }
        ImGui::EndMenuBar();
    }
}

void PCSX::Widgets::GPULogger::drawLoggerOptions(PCSX::GPULogger* logger) {
    bool enabled = logger->m_enabled;
    if (ImGui::Checkbox(_("GPU logging"), &enabled)) logger->setEnabled(enabled);
    ImGuiHelpers::ShowHelpMarker(
        _("Logs each frame's draw calls. When enabled, all the commands sent to the GPU will be logged and displayed "
          "here. This will contain only a single frame worth of commands. The feature can be pretty demanding in CPU "
          "and memory."));
    if (logger->followsEmulator()) {
        ImGui::Checkbox(_("Breakpoint on vsync"), &logger->m_breakOnVSync);
        ImGui::SameLine();
        if (ImGui::Button(C_("Emulation", "Resume"))) {
            g_system->resume();
        }
    }
    ImGui::Checkbox(_("Replay frame"), &m_replay);
    ImGuiHelpers::ShowHelpMarker(
        _("When enabled, the framebuffer will be constantly redrawned using the selected commands, allowing to see the "
          "resulting output immediately. This doesn't make sense to have this enabled when: (1) the CPU is running and "
          "(2) the GPU logging isn't enabled. Selection of which commands to replay is done using the first checkbox "
          "in the logger display below. The [T] button will select all commands for replay from the top and until this "
          "command."));
    ImGui::Checkbox(_("Show origins"), &m_showOrigins);
    ImGuiHelpers::ShowHelpMarker(
        _("When enabled, the logger display will also show where did the command come from, which can be useful to "
          "debug or reverse engineer, but will also clutter the logger view."));
}

void PCSX::Widgets::GPULogger::drawSaveFrame(PCSX::GPULogger* logger, bool allowed) {
    ImGui::BeginDisabled(!allowed || !logger->canSaveFrame());
    if (ImGui::Button(_("Save frame..."))) m_saveDialog.openDialog();
    ImGui::EndDisabled();
    ImGuiHelpers::ShowHelpMarker(
        _("Saves the logged frame as a GPU dump: commands unchecked for replay are left out, and edited ones are "
          "saved with their edits. Available while the GPU is stopped, for frames that only use 1MB of VRAM."));
    if (!m_saveError.empty()) ImGui::TextColored(ImVec4(1.0f, 0.3f, 0.3f, 1.0f), "%s", m_saveError.c_str());
}

void PCSX::Widgets::GPULogger::handleSaveDialog(PCSX::GPULogger* logger, bool allowed) {
    if (!m_saveDialog.draw()) return;
    auto& selected = m_saveDialog.selected();
    if (selected.empty()) return;
    // The dialog does not stop the emulation from being resumed behind it.
    if (!allowed || !logger->canSaveFrame()) {
        m_saveError = _("No stopped frame to save.");
        return;
    }
    if (logger->saveFrame(selected[0])) {
        m_saveError.clear();
    } else {
        m_saveError = _("Unable to write the dump file.");
    }
}

void PCSX::Widgets::GPULogger::drawNodeButtons(NodeFlags& flags) {
    if (ImGui::BeginTable("Buttons", 2, ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (ImGui::Button(_("Collapse all nodes"))) {
            flags.collapseAll = true;
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::Checkbox(_("Keep collapsed"), &m_collapseAll);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (ImGui::Button(_("Expand all nodes"))) {
            flags.expandAll = true;
        }
        ImGui::TableSetColumnIndex(1);
        ImGui::Checkbox(_("Keep expanded"), &m_expandAll);
        ImGui::EndTable();
    }
}

void PCSX::Widgets::GPULogger::drawHighlightOptions(NodeFlags& flags) {
    ImGui::Separator();
    if (ImGui::Button(_("Remove all highlight selections"))) {
        flags.removeHighlight = true;
    }
    ImGui::Checkbox(_("Highlight on hover"), &m_hoverHighlight);
    ImGuiHelpers::ShowHelpMarker(
        _("When enabled, hovering a command in the logger view will highlight it in the vram display. Individual "
          "commands can be selected for highlight by using the second checkbox in the logger view. The [B] and [E] "
          "buttons can be used to specify the beginning and the end of a span of commands to highlight."));
    ImGui::Checkbox(_("Filter by pixel"), &m_filterEnabled);
    ImGuiHelpers::ShowHelpMarker(_(
        "When enabled, only the commands that are related to the specified pixel will be shown. The pixel location is "
        "specified in the next input fields. The [Probe VRAM] button can be used to set the pixel location by hovering "
        "and clicking inside the VRAM viewer or the Output window. The commands of earlier frames that drew the "
        "picture on screen, or a part of the next one, are listed first, under the number of their frame. They can't "
        "be replayed."));
    ImGui::InputInt2(_("Pixel location"), m_filter.raw);
    if (ImGui::Button(_("Probe VRAM"))) {
        m_filterProbing = true;
    }
    ImGuiHelpers::ShowHelpMarker(_(
        "When enabled, hovering then clicking inside the VRAM viewer or the Output window will set the pixel location "
        "for the filtering."));
}

void PCSX::Widgets::GPULogger::drawOutputOptions() {
    ImGui::Separator();
    ImGui::TextUnformatted(_("Outlines on the Output window:"));
    ImGui::SameLine();
    int outlines = static_cast<int>(m_outputOutlines);
    ImGui::RadioButton(_("Off"), &outlines, static_cast<int>(OutputOutlines::Off));
    ImGui::SameLine();
    ImGui::RadioButton(_("Listed"), &outlines, static_cast<int>(OutputOutlines::Listed));
    ImGui::SameLine();
    ImGui::RadioButton(_("Highlighted"), &outlines, static_cast<int>(OutputOutlines::Highlighted));
    m_outputOutlines = static_cast<OutputOutlines>(outlines);
    ImGuiHelpers::ShowHelpMarker(
        _("Draws the edges of the logged commands over the Output window. Listed draws every command shown in the "
          "logger view below, in yellow when highlighted, Highlighted only the selected ones and the one under the "
          "mouse when highlight on hover "
          "is enabled. When a double buffered game shows the picture of an earlier frame, Listed draws the commands "
          "of that picture. Busy frames can have thousands of commands."));
    const char* maps[] = {_("Auto"), _("Display area"), _("Drawing area")};
    int map = static_cast<int>(m_outputMap);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
    if (ImGui::Combo(_("Output maps to"), &map, maps, IM_ARRAYSIZE(maps))) {
        m_outputMap = static_cast<OutputMap>(map);
    }
    ImGuiHelpers::ShowHelpMarker(
        _("Which part of VRAM the Output window stands for, for the probe and the outlines. Display area is the "
          "buffer being displayed. A double buffered game displays one buffer while it draws the next frame into the "
          "other one, so the logged frame is usually not the one on screen: Drawing area maps the Output window onto "
          "the same spot of the buffer the frame was drawn into. Auto picks Display area while the log "
          "still has the commands that drew the picture on screen. Without them, it picks Drawing area when that one "
          "doesn't overlap the displayed buffer."));
}

auto PCSX::Widgets::GPULogger::getOutputMappings(PCSX::GPULogger* logger) -> OutputMappings {
    auto& display = logger->gpu()->m_display;
    // A 24 bits pixel takes one and a half 16 bits VRAM pixels.
    const bool depth24 = display.info.depth == GPU::CtrlDisplayMode::CD_24BITS;
    const OutputMapping shown{float(display.start.x()), float(display.start.y()),
                              display.size.x() * (depth24 ? 1.5f : 1.0f), float(display.size.y())};
    const auto area = logger->gpu()->drawingArea();
    const OutputMapping drawing{float(area.x0), float(area.y0), shown.w, shown.h};
    if (m_outputMap == OutputMap::Drawing) return {drawing, drawing, false};
    const bool picture = logger->hasPictureOnScreen();
    if (m_outputMap == OutputMap::Display) return {shown, shown, picture};
    // The drawing area end is inclusive.
    const float x0 = area.x0, y0 = area.y0, x1 = area.x1 + 1.0f, y1 = area.y1 + 1.0f;
    // A display running past the right edge of VRAM wraps around to x = 0.
    auto overlapsAt = [&](float mx) {
        return (x0 < mx + shown.w) && (mx < x1) && (y0 < shown.y + shown.h) && (shown.y < y1);
    };
    const bool overlaps = overlapsAt(shown.x) || overlapsAt(shown.x - 1024.0f);
    if (area.empty() || overlaps) return {shown, shown, picture};
    return {picture ? shown : drawing, drawing, picture};
}

void PCSX::Widgets::GPULogger::drawOutputOverlay(PCSX::GPULogger* logger, ImVec2 pos, ImVec2 size, bool hovered) {
    if (!m_show || !logger) return;
    const bool probing = m_filterProbing;
    const bool showFilter = m_filterEnabled || probing;
    if (!probing && !showFilter && (m_outputOutlines == OutputOutlines::Off)) return;
    const auto maps = getOutputMappings(logger);
    // The position changes between the commands below, the size doesn't.
    auto map = maps.shown;
    if ((map.w <= 0.0f) || (map.h <= 0.0f) || (size.x <= 0.0f) || (size.y <= 0.0f)) return;
    const ImVec2 scale(size.x / map.w, size.y / map.h);
    const ImVec2 end(pos.x + size.x, pos.y + size.y);

    if (probing && hovered) {
        const ImVec2 mouse = ImGui::GetMousePos();
        if ((mouse.x >= pos.x) && (mouse.x < end.x) && (mouse.y >= pos.y) && (mouse.y < end.y)) {
            float x = map.x + (mouse.x - pos.x) / scale.x;
            float y = map.y + (mouse.y - pos.y) / scale.y;
            // The display wraps around the right edge of VRAM.
            if (x >= 1024.0f) x -= 1024.0f;
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                g_system->m_eventBus->signal(Events::GUI::VRAMClick{x, y, Events::GUI::VRAM_16BITS});
            } else {
                g_system->m_eventBus->signal(Events::GUI::VRAMHover{x, y, Events::GUI::VRAM_16BITS});
            }
        }
    }

    // A display running past the right edge of VRAM shows x = 0 onwards in its right part, so the outlines are
    // drawn a second time shifted by the VRAM width.
    float shift = 0.0f;
    auto toScreen = [&](OpenGL::ivec2 v) {
        return ImVec2(pos.x + (v.x() + shift - map.x) * scale.x, pos.y + (v.y() - map.y) * scale.y);
    };
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->PushClipRect(pos, end, true);
    // Every line gets a dark edge drawn under it first, so it stays readable on bright and dark frames alike. All
    // the edges go before all the lines, so the edge of one command never covers the line of another.
    m_outlineLines.clear();
    auto addLine = [this](ImVec2 a, ImVec2 b, ImU32 color) { m_outlineLines.push_back({a, b, color}); };
    if (m_outputOutlines != OutputOutlines::Off) {
        const ImU32 listedColor = IM_COL32(0, 255, 128, 255);
        const ImU32 highlightColor = IM_COL32(255, 255, 0, 255);
        auto outline = [&](GPU::Logged& logged, bool listed) {
            const bool highlighted = logged.highlight || (&logged == m_hoveredNode);
            if (m_outputOutlines == OutputOutlines::Highlighted) {
                if (!highlighted) return;
            } else if (m_filterEnabled) {
                if (!logged.isInside(m_filter.x, m_filter.y)) return;
            } else if (!listed && !highlighted) {
                return;
            }
            const bool wraps = map.x + map.w > 1024.0f;
            const ImU32 color = highlighted ? highlightColor : listedColor;
            auto emit = [&](ImVec2 a, ImVec2 b) { addLine(a, b, color); };
            shift = 0.0f;
            outlineNode(logged, toScreen, emit);
            if (wraps) {
                shift = 1024.0f;
                outlineNode(logged, toScreen, emit);
            }
        };
        auto outlineAll = [&](GPU::LoggedList& list, bool logged) {
            for (auto& node : list) {
                const bool onScreen = maps.pictureOnScreen && logger->isOnScreen(node);
                map = onScreen ? maps.shown : maps.drawn;
                outline(node, onScreen || (logged && !maps.pictureOnScreen));
            }
        };
        outlineAll(logger->m_earlier, false);
        outlineAll(logger->m_list, true);
    }
    if (showFilter) {
        map = maps.shown.contains(m_filter.x, m_filter.y) ? maps.shown : maps.drawn;
        // A cross on the probed pixel, accounting for the display wrapping around the right edge of VRAM.
        float px = m_filter.x + 0.5f;
        if (px < map.x) px += 1024.0f;
        const ImVec2 c(pos.x + (px - map.x) * scale.x, pos.y + (m_filter.y + 0.5f - map.y) * scale.y);
        const float r = std::max(4.0f, std::max(scale.x, scale.y) * 2.0f);
        const ImU32 color = IM_COL32(255, 64, 255, 255);
        addLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), color);
        addLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), color);
    }
    for (auto& line : m_outlineLines) drawList->AddLine(line.a, line.b, IM_COL32(0, 0, 0, 200), 3.0f);
    for (auto& line : m_outlineLines) drawList->AddLine(line.a, line.b, line.color);
    drawList->PopClipRect();
}

void PCSX::Widgets::GPULogger::drawVramBreakpoints(PCSX::GPULogger* logger) {
    ImGui::Separator();
    // Breakpoints pause the emulator, so they only make sense on the emulator's own logger.
    if (logger->followsEmulator() && ImGui::TreeNode(_("VRAM breakpoints"))) {
        ImGuiHelpers::ShowHelpMarker(
            _("Pauses emulation when a command reads from or writes to one of these VRAM rectangles. Handy to catch "
              "the texture upload that stomped an area, since those are hard to spot in a frame that redraws "
              "everything. The command that triggered gets highlighted in the logger view below. Note the footprints "
              "are unclipped, so a primitive that ends up entirely outside the drawing area still counts as a write."));
        if (ImGui::Button(_("Add breakpoint"))) {
            logger->m_vramBreakpoints.emplace_back();
        }
        if (!logger->m_vramBreakpoints.empty()) {
            ImGui::TextUnformatted(_("Enable, then X, Y, width, height:"));
        }
        unsigned toRemove = logger->m_vramBreakpoints.size();
        for (unsigned i = 0; i < logger->m_vramBreakpoints.size(); i++) {
            auto& bp = logger->m_vramBreakpoints[i];
            ImGui::PushID(i);
            ImGui::Checkbox("##enabled", &bp.enabled);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);
            ImGui::InputInt4("##area", bp.area.raw);
            ImGui::SameLine();
            ImGui::Checkbox(_("Read"), &bp.onRead);
            ImGui::SameLine();
            ImGui::Checkbox(_("Write"), &bp.onWrite);
            ImGui::SameLine();
            if (ImGui::Button(_("Remove"))) toRemove = i;
            ImGui::PopID();
        }
        if (toRemove != logger->m_vramBreakpoints.size()) {
            logger->m_vramBreakpoints.erase(logger->m_vramBreakpoints.begin() + toRemove);
        }
        ImGui::TreePop();
    }
}

void PCSX::Widgets::GPULogger::drawFrameStats(PCSX::GPULogger* logger) {
    std::string label = fmt::format(f_("Frame {}###FrameCounterNode"), frameNumber(logger->m_frameCounter));
    if (ImGui::TreeNode(label.c_str())) {
        if (ImGui::Button(_("Reset frame counter"))) {
            m_frameCounterOrigin = logger->m_frameCounter;
        }
        ImGui::Text(_("%i primitives"), logger->m_list.size());
        GPU::GPUStats stats;
        for (auto& logged : logger->m_list) {
            logged.cumulateStats(&stats);
        }
        ImGui::Text(_("%i triangles"), stats.triangles);
        ImGui::Text(_("%i textured triangles"), stats.texturedTriangles);
        ImGui::Text(_("%i rectangles"), stats.rectangles);
        ImGui::Text(_("%i sprites"), stats.sprites);
        ImGui::Text(_("%i pixel writes"), stats.pixelWrites);
        ImGui::Text(_("%i pixel reads"), stats.pixelReads);
        ImGui::Text(_("%i texel reads"), stats.texelReads);
        ImGui::Checkbox(_("Overdraw statistics"), &logger->m_overdrawStats);
        ImGuiHelpers::ShowHelpMarker(
            _("Counts how many times each VRAM pixel was touched during the previous frame, from the same buffers as "
              "the overdraw heatmap. Reading them back costs a GPU stall per frame."));
        if (logger->m_overdrawStats && logger->hasOverdrawStats()) {
            auto showOverdraw = [](const char* title, const PCSX::GPULogger::OverdrawStats& o) {
                ImGui::TextUnformatted(title);
                ImGui::Indent();
                ImGui::Text(_("%u pixels, %llu touches, mean %.2f, max %u"), o.pixels, (unsigned long long)o.total,
                            o.mean(), o.max);
                ImGui::Text(_("1x: %u  2x: %u  3-4x: %u  5-8x: %u  9x+: %u"), o.buckets[0], o.buckets[1], o.buckets[2],
                            o.buckets[3], o.buckets[4]);
                ImGui::Unindent();
            };
            showOverdraw(_("Pixels written"), logger->getWrittenOverdraw());
            drawOverdrawKinds("WrittenKinds", logger->getWrittenOverdraw());
            showOverdraw(_("Pixels read"), logger->getReadOverdraw());
            drawOverdrawKinds("ReadKinds", logger->getReadOverdraw());
        }
        if (logger->m_overdrawStats) drawOverdrawHistory(logger);

        ImGui::TreePop();
    }
}

static const char* overdrawKindName(unsigned kind) {
    switch (PCSX::GPULogger::OverdrawKind(kind)) {
        case PCSX::GPULogger::OverdrawKind::Polygons:
            return _("Polygons");
        case PCSX::GPULogger::OverdrawKind::Rectangles:
            return _("Rectangles");
        case PCSX::GPULogger::OverdrawKind::Lines:
            return _("Lines");
        default:
            return _("Fills and transfers");
    }
}

void PCSX::Widgets::GPULogger::drawOverdrawKinds(const char* id, const PCSX::GPULogger::OverdrawStats& stats) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit;
    ImGui::Indent();
    if (ImGui::BeginTable(id, 6, flags)) {
        ImGui::TableSetupColumn(_("Kind"));
        ImGui::TableSetupColumn(_("Pixels"));
        ImGui::TableSetupColumn(_("Touches"));
        ImGui::TableSetupColumn(_("Share"));
        ImGui::TableSetupColumn(_("Mean"));
        ImGui::TableSetupColumn(_("Max"));
        ImGui::TableHeadersRow();
        for (unsigned k = 0; k < PCSX::GPULogger::c_overdrawKinds; k++) {
            auto& o = stats.byKind[k];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(overdrawKindName(k));
            ImGui::TableNextColumn();
            ImGui::Text("%u", o.pixels);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", (unsigned long long)o.total);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f%%", stats.total ? 100.0 * double(o.total) / double(stats.total) : 0.0);
            ImGui::TableNextColumn();
            ImGui::Text("%.2f", o.mean());
            ImGui::TableNextColumn();
            ImGui::Text("%u", o.max);
        }
        ImGui::EndTable();
    }
    ImGui::Unindent();
}

void PCSX::Widgets::GPULogger::drawOverdrawHistory(PCSX::GPULogger* logger) {
    auto& history = logger->getOverdrawHistory();
    std::string label = fmt::format(f_("Overdraw per frame ({} frames)###OverdrawHistory"), history.size());
    if (!ImGui::TreeNode(label.c_str())) return;
    if (ImGui::Button(_("Clear"))) logger->clearOverdrawHistory();
    if (m_compareGeneration != logger->getOverdrawGeneration()) {
        m_compareGeneration = logger->getOverdrawGeneration();
        m_compareA = m_compareB = ~uint64_t(0);
    }
    ImGui::SameLine();
    ImGuiHelpers::ShowHelpMarker(
        _("The overdraw statistics of the last frames, newest last. Pick a frame in the A column and another in the "
          "B column to compare them below. The list starts over when the frames go backwards, such as when a dump "
          "is rewound."));
    const PCSX::GPULogger::OverdrawFrame* a = nullptr;
    const PCSX::GPULogger::OverdrawFrame* b = nullptr;
    constexpr ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    const unsigned columns = 7 + PCSX::GPULogger::c_overdrawKinds;
    if (ImGui::BeginTable("OverdrawHistoryTable", columns, flags,
                          ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 12))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("A");
        ImGui::TableSetupColumn("B");
        ImGui::TableSetupColumn(_("Frame"));
        ImGui::TableSetupColumn(_("Pixels"));
        ImGui::TableSetupColumn(_("Touches"));
        ImGui::TableSetupColumn(_("Max"));
        for (unsigned k = 0; k < PCSX::GPULogger::c_overdrawKinds; k++) ImGui::TableSetupColumn(overdrawKindName(k));
        ImGui::TableSetupColumn(_("Read touches"));
        ImGui::TableHeadersRow();
        for (auto& f : history) {
            ImGui::PushID(&f);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ImGui::RadioButton("##a", m_compareA == f.frame)) m_compareA = f.frame;
            ImGui::TableNextColumn();
            if (ImGui::RadioButton("##b", m_compareB == f.frame)) m_compareB = f.frame;
            ImGui::TableNextColumn();
            ImGui::Text("%lld", (long long)frameNumber(f.frame));
            ImGui::TableNextColumn();
            ImGui::Text("%u", f.written.pixels);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", (unsigned long long)f.written.total);
            ImGui::TableNextColumn();
            ImGui::Text("%u", f.written.max);
            for (unsigned k = 0; k < PCSX::GPULogger::c_overdrawKinds; k++) {
                ImGui::TableNextColumn();
                ImGui::Text("%llu", (unsigned long long)f.written.byKind[k].total);
            }
            ImGui::TableNextColumn();
            ImGui::Text("%llu", (unsigned long long)f.read.total);
            ImGui::PopID();
            if (f.frame == m_compareA) a = &f;
            if (f.frame == m_compareB) b = &f;
        }
        ImGui::EndTable();
    }
    if (a && b) {
        drawOverdrawCompare(*a, *b);
    } else {
        ImGui::TextUnformatted(_("Pick two frames to compare them."));
    }
    ImGui::TreePop();
}

void PCSX::Widgets::GPULogger::drawOverdrawCompare(const PCSX::GPULogger::OverdrawFrame& a,
                                                   const PCSX::GPULogger::OverdrawFrame& b) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit;
    if (!ImGui::BeginTable("OverdrawCompare", 4, flags)) return;
    ImGui::TableSetupColumn("");
    ImGui::TableSetupColumn(fmt::format(f_("A: frame {}"), frameNumber(a.frame)).c_str());
    ImGui::TableSetupColumn(fmt::format(f_("B: frame {}"), frameNumber(b.frame)).c_str());
    ImGui::TableSetupColumn("B - A");
    ImGui::TableHeadersRow();
    auto row = [](const char* name, int64_t va, int64_t vb) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(name);
        ImGui::TableNextColumn();
        ImGui::Text("%lld", (long long)va);
        ImGui::TableNextColumn();
        ImGui::Text("%lld", (long long)vb);
        ImGui::TableNextColumn();
        const int64_t d = vb - va;
        if (d == 0) {
            ImGui::TextDisabled("0");
        } else {
            ImGui::TextColored(d > 0 ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f) : ImVec4(0.4f, 0.85f, 0.4f, 1.0f), "%+lld",
                               (long long)d);
        }
    };
    auto meanRow = [](const char* name, float va, float vb) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(name);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", va);
        ImGui::TableNextColumn();
        ImGui::Text("%.2f", vb);
        ImGui::TableNextColumn();
        ImGui::Text("%+.2f", vb - va);
    };
    auto block = [&](const PCSX::GPULogger::OverdrawStats& sa, const PCSX::GPULogger::OverdrawStats& sb, bool kinds) {
        row(_("Pixels"), sa.pixels, sb.pixels);
        row(_("Touches"), sa.total, sb.total);
        meanRow(_("Mean"), sa.mean(), sb.mean());
        row(_("Max"), sa.max, sb.max);
        static const char* const bucketNames[] = {"1x", "2x", "3-4x", "5-8x", "9x+"};
        for (unsigned i = 0; i < 5; i++) row(bucketNames[i], sa.buckets[i], sb.buckets[i]);
        if (!kinds) return;
        for (unsigned k = 0; k < PCSX::GPULogger::c_overdrawKinds; k++) {
            auto name = fmt::format(f_("{} touches"), overdrawKindName(k));
            row(name.c_str(), sa.byKind[k].total, sb.byKind[k].total);
            name = fmt::format(f_("{} pixels"), overdrawKindName(k));
            row(name.c_str(), sa.byKind[k].pixels, sb.byKind[k].pixels);
        }
    };
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(_("Written"));
    block(a.written, b.written, true);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(_("Read"));
    block(a.read, b.read, true);
    ImGui::EndTable();
}

void PCSX::Widgets::GPULogger::drawOrigin(GPU::Logged& logged) {
    ImGui::Separator();
    std::string label;
    const auto origin = logged.origin;
    const auto value = logged.value;
    const auto length = logged.length;
    switch (origin) {
        case GPU::Logged::Origin::DATAWRITE:
            ImGui::Text(_("Data port write: %08x"), value);
            break;
        case GPU::Logged::Origin::CTRLWRITE:
            ImGui::Text(_("Control port write: %08x"), value);
            break;
        case GPU::Logged::Origin::DIRECT_DMA:
            ImGui::TextUnformatted(_("Direct DMA from"));
            ImGui::SameLine();
            label = fmt::format("{:08x}", value | 0x80000000);
            if (ImGui::Button(label.c_str())) {
                g_system->m_eventBus->signal(Events::GUI::JumpToMemory{value | 0x80000000, length * 4});
            }
            break;
        case GPU::Logged::Origin::CHAIN_DMA:
            ImGui::TextUnformatted(_("Chain DMA from"));
            ImGui::SameLine();
            label = fmt::format("{:08x}", value | 0x80000000);
            if (ImGui::Button(label.c_str())) {
                g_system->m_eventBus->signal(Events::GUI::JumpToMemory{value | 0x80000000, length * 4 + 4});
            }
            break;
    }
    ImGui::SameLine();
    ImGui::TextUnformatted(_("at PC ="));
    ImGui::SameLine();
    label = fmt::format("{:08x}", logged.pc);
    if (ImGui::Button(label.c_str())) {
        g_system->m_eventBus->signal(Events::GUI::JumpToPC{logged.pc});
    }
}

void PCSX::Widgets::GPULogger::drawNode(PCSX::GPULogger* logger, GPU::Logged& logged, int n, NodeFlags& flags,
                                        bool earlier) {
    ImGui::BeginGroup();
    const bool replayed = m_replay && !earlier;
    if (!replayed) ImGui::BeginDisabled();
    ImGui::Checkbox("##enable", &logged.enabled);
    ImGui::SameLine();
    if (ImGui::Button("T")) {
        for (auto& before : logger->m_list) {
            before.enabled = true;
            if (&before == &logged) break;
        }
        flags.disableFromHere = true;
    }
    if (!replayed) ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("##highlight", &logged.highlight);
    ImGui::SameLine();
    // The span counts the commands of the logged frame.
    if (earlier) ImGui::BeginDisabled();
    if (ImGui::Button("B")) {
        m_setHighlightRange = true;
        m_beginHighlight = n;
    }
    ImGui::SameLine();
    if (ImGui::Button("E")) {
        m_setHighlightRange = true;
        m_endHighlight = n;
    }
    if (earlier) ImGui::EndDisabled();
    ImGui::SameLine();
    if (logged.editable() && !earlier) {
        if (ImGui::SmallButton(_("Edit"))) ImGui::OpenPopup("edit");
        if (ImGui::BeginPopup("edit")) {
            // The overlay is only created once a field is edited.
            GPU::Logged::Overlay scratch;
            logged.drawEditor(logged.overlay ? *logged.overlay : scratch);
            if (!logged.overlay && !scratch.empty()) {
                logged.overlay = std::make_unique<GPU::Logged::Overlay>(scratch);
            }
            ImGui::Separator();
            if (ImGui::Button(_("Revert"))) {
                logged.overlay.reset();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::SameLine();
    } else {
        // Keep the node names in one column whether the row has an Edit button or not.
        const float width = ImGui::CalcTextSize(_("Edit")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::Dummy(ImVec2(width, ImGui::GetTextLineHeight()));
        ImGui::SameLine();
    }
    if (flags.collapseAll || m_collapseAll) ImGui::SetNextItemOpen(false);
    if (flags.expandAll || m_expandAll) ImGui::SetNextItemOpen(true);
    const bool edited = logged.overlay && !logged.overlay->empty();
    std::string label = fmt::format("{}{}##node{}", edited ? "* " : "", logged.getName(), n);
    if (ImGui::TreeNode(label.c_str())) {
        logged.drawLogNode(n, m_settings);
        ImGui::TreePop();
    }
    ImGui::EndGroup();
    if (m_hoverHighlight && ImGui::IsItemHovered()) {
        flags.tempHighlight = &logged;
    }
    if (flags.setHighlightRange && !earlier) {
        logged.highlight = (m_beginHighlight <= n) && (n <= m_endHighlight);
    }
    if (logged.highlight) {
        flags.hasHighlight = true;
    }
}
