/***************************************************************************
 *   Copyright (C) 2021 PCSX-Redux authors                                 *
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

#include "gui/widgets/zep.h"

#include <GL/gl3w.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "fmt/format.h"
#include "gui/gui.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "zep/regress.h"

static float dpi_pixel_height_from_point_size(float pointSize, float pixelScaleY) {
    const auto fontDotsPerInch = 72.0f;
    auto inches = pointSize / fontDotsPerInch;
    return inches * (pixelScaleY * 96.0f);
}

PCSX::Widgets::ZepEditor::ZepEditor(const std::string& name)
    : m_editor(std::make_unique<Zep::ZepEditor>(new Zep::ZepDisplay_ImGui(), Zep::fs::path(""),
                                                Zep::ZepEditorFlags::DisableThreads)) {
    m_editor->RegisterCallback(this);

    Zep::ZepRegressExCommand::Register(*m_editor);

    auto& config = m_editor->GetConfig();
    config.autoHideCommandRegion = false;
    config.showNormalModeKeyStrokes = true;

    // Repl
    Zep::ZepReplExCommand::Register(*m_editor, this);
    Zep::ZepReplEvaluateOuterCommand::Register(*m_editor, this);
    Zep::ZepReplEvaluateInnerCommand::Register(*m_editor, this);
    Zep::ZepReplEvaluateCommand::Register(*m_editor, this);

    ZepSyntax_Lua::registerSyntax(m_editor);

    m_editor->InitWithText(name, "\n");
    m_editor->SetGlobalMode(Zep::ZepMode_Standard::StaticName());
}

void PCSX::Widgets::ZepEditor::draw(GUI* gui) {
    auto dpiScale = ImGui::GetWindowDpiScale();
    if (dpiScale <= 0.0f) return;
    auto font = gui->getMonoFont();
    if (!font) font = ImGui::GetFont();  // The font files are missing

    if (!m_dpiScale.has_value() || (m_dpiScale.value() != dpiScale) || m_font != font) {
        m_dpiScale = dpiScale;
        m_font = font;
        auto& display = m_editor->GetDisplay();
        display.SetPixelScale(Zep::NVec2f(dpiScale));
        int fontPixelHeight = (int)dpi_pixel_height_from_point_size(14.0f, dpiScale);

        display.SetFont(Zep::ZepTextType::UI, std::make_shared<Zep::ZepFont_ImGui>(display, font, fontPixelHeight));
        display.SetFont(Zep::ZepTextType::Text, std::make_shared<Zep::ZepFont_ImGui>(display, font, fontPixelHeight));
        display.SetFont(Zep::ZepTextType::Heading1,
                        std::make_shared<Zep::ZepFont_ImGui>(display, font, int(fontPixelHeight * 1.75)));
        display.SetFont(Zep::ZepTextType::Heading2,
                        std::make_shared<Zep::ZepFont_ImGui>(display, font, int(fontPixelHeight * 1.5)));
        display.SetFont(Zep::ZepTextType::Heading3,
                        std::make_shared<Zep::ZepFont_ImGui>(display, font, int(fontPixelHeight * 1.25)));
    }

    auto min = ImGui::GetCursorScreenPos();
    auto max = ImGui::GetContentRegionAvail();
    max.x = std::max(1.0f, max.x);
    max.y = std::max(1.0f, max.y);

    // Fill the window
    max.x = min.x + max.x;
    max.y = min.y + max.y;
    m_editor->SetDisplayRegion(Zep::NVec2f(min.x, min.y), Zep::NVec2f(max.x, max.y));

    // Display the editor inside this window
    m_editor->Display();

    // Cover the editor with an item so ImGui doesn't treat clicks in it as clicks
    // on empty window space, which would start dragging the window.
    ImGui::SetCursorScreenPos(min);
    ImGui::InvisibleButton("##zep", ImVec2(max.x - min.x, max.y - min.y),
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);

    auto& io = ImGui::GetIO();

    // Taking the wheel keeps a scrollable parent window from also scrolling.
    if (ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY) && io.MouseWheel != 0.0f) {
        m_editor->OnMouseWheel(Zep::toNVec2f(io.MousePos), io.MouseWheel);
    }

    if (io.MouseDelta.x != 0 || io.MouseDelta.y != 0) {
        m_editor->OnMouseMove(Zep::toNVec2f(io.MousePos));
    }

    if (io.MouseClicked[0]) {
        if (m_editor->OnMouseDown(Zep::toNVec2f(io.MousePos), Zep::ZepMouseButton::Left)) {
            // Hide the mouse click from imgui if we handled it
            io.MouseClicked[0] = false;
        }
    }

    if (io.MouseClicked[1]) {
        if (m_editor->OnMouseDown(Zep::toNVec2f(io.MousePos), Zep::ZepMouseButton::Right)) {
            // Hide the mouse click from imgui if we handled it
            io.MouseClicked[0] = false;
        }
    }

    if (io.MouseReleased[0]) {
        if (m_editor->OnMouseUp(Zep::toNVec2f(io.MousePos), Zep::ZepMouseButton::Left)) {
            // Hide the mouse click from imgui if we handled it
            io.MouseClicked[0] = false;
        }
    }

    if (io.MouseReleased[1]) {
        if (m_editor->OnMouseUp(Zep::toNVec2f(io.MousePos), Zep::ZepMouseButton::Right)) {
            // Hide the mouse click from imgui if we handled it
            io.MouseClicked[0] = false;
        }
    }

    if (m_completer) updateCompletion();

    if (ImGui::IsWindowFocused()) {
        // SDL only sends characters while something asks for them, and this isn't an ImGui text box. It also keeps the
        // keys away from the emulated pads.
        ImGui::GetCurrentContext()->PlatformImeData.WantTextInput = true;

        const auto* mode = m_editor->GetActiveTabWindow()->GetActiveWindow()->GetBuffer().GetMode();
        // Vim and the list of names need Escape, which otherwise takes the focus away and toggles the menu.
        if (m_completion || std::string_view(mode->Name()) == Zep::ZepMode_Vim::StaticName()) {
            ImGui::SetKeyOwner(ImGuiKey_Escape, ImGui::GetID("##zep"));
        }

        if (m_completer && completionKeys()) return;

        bool handled = false;

        uint32_t mod = 0;

        static std::map<ImGuiKey, int> MapUSBKeys = {
            {ImGuiKey_F1, Zep::ExtKeys::F1},   {ImGuiKey_F2, Zep::ExtKeys::F2},   {ImGuiKey_F3, Zep::ExtKeys::F3},
            {ImGuiKey_F4, Zep::ExtKeys::F4},   {ImGuiKey_F5, Zep::ExtKeys::F5},   {ImGuiKey_F6, Zep::ExtKeys::F6},
            {ImGuiKey_F7, Zep::ExtKeys::F7},   {ImGuiKey_F8, Zep::ExtKeys::F8},   {ImGuiKey_F9, Zep::ExtKeys::F9},
            {ImGuiKey_F10, Zep::ExtKeys::F10}, {ImGuiKey_F11, Zep::ExtKeys::F11}, {ImGuiKey_F12, Zep::ExtKeys::F12},
        };

        if (io.KeyCtrl) {
            mod |= Zep::ModifierKey::Ctrl;
        }
        if (io.KeyShift) {
            mod |= Zep::ModifierKey::Shift;
        }

        auto pWindow = m_editor->GetActiveTabWindow()->GetActiveWindow();
        const auto& buffer = pWindow->GetBuffer();

        // Check USB Keys
        for (auto& usbKey : MapUSBKeys) {
            if (ImGui::IsKeyPressed(usbKey.first)) {
                buffer.GetMode()->AddKeyPress(usbKey.second, mod);
                return;
            }
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Tab)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::TAB, mod);
            return;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::ESCAPE, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::RETURN, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Delete)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::DEL, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Home)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::HOME, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_End)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::END, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::BACKSPACE, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::RIGHT, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::LEFT, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::UP, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::DOWN, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::PAGEDOWN, mod);
            return;
        } else if (ImGui::IsKeyPressed(ImGuiKey_PageUp)) {
            buffer.GetMode()->AddKeyPress(Zep::ExtKeys::PAGEUP, mod);
            return;
        } else if (io.KeyCtrl && !io.KeyAlt) {
            if (ImGui::IsKeyPressed(ImGuiKey_1)) {
                m_editor->SetGlobalMode(Zep::ZepMode_Standard::StaticName());
                handled = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_2)) {
                m_editor->SetGlobalMode(Zep::ZepMode_Vim::StaticName());
                handled = true;
            } else {
                for (int ch = ImGuiKey_A; ch <= ImGuiKey_Z; ch++) {
                    if (ImGui::IsKeyPressed(ImGuiKey(ch))) {
                        buffer.GetMode()->AddKeyPress(ch - ImGuiKey_A + 'a', mod);
                        handled = true;
                    }
                }

                if (ImGui::IsKeyPressed(ImGuiKey_Space)) {
                    buffer.GetMode()->AddKeyPress(' ', mod);
                    handled = true;
                }
            }
        }

        if (!handled) {
            // Windows reports AltGr as Ctrl and Alt: this is text, not a command.
            if (io.KeyCtrl && io.KeyAlt) mod &= ~Zep::ModifierKey::Ctrl;
            for (int n = 0; n < io.InputQueueCharacters.Size && io.InputQueueCharacters[n]; n++) {
                // Ignore '\r' - sometimes ImGui generates it!
                if (io.InputQueueCharacters[n] == '\r') continue;

                buffer.GetMode()->AddKeyPress(io.InputQueueCharacters[n], mod);
                m_typed = true;
            }
        }
    }
}

void PCSX::Widgets::ZepEditor::updateCompletion() {
    auto* window = m_editor->GetActiveTabWindow()->GetActiveWindow();
    const long cursor = window->GetBufferCursor().Index();
    const long size = window->GetBuffer().GetWorkingBuffer().size();
    const long moved = cursor - m_completionCursor;
    if (m_completionBuffer != &window->GetBuffer()) {
        m_completionBuffer = &window->GetBuffer();
        m_completionCursor = cursor;
        m_completionSize = size;
        m_completion.reset();
        m_typed = false;
        return;
    }
    if (moved != 0 || size != m_completionSize) {
        // Follows what is typed, and what is erased with the popup open. After anything else, the cursor is
        // elsewhere in the text.
        const bool follow = moved == size - m_completionSize && (moved > 0 ? m_typed : m_completion.has_value());
        m_completionCursor = cursor;
        m_completionSize = size;
        m_completion.reset();
        if (follow) openCompletion(false);
    }
    m_typed = false;
    if (!ImGui::IsWindowFocused()) m_completion.reset();
    if (m_completion) drawCompletion();
}

void PCSX::Widgets::ZepEditor::openCompletion(bool forced) {
    m_completion.reset();
    auto* window = m_editor->GetActiveTabWindow()->GetActiveWindow();
    auto& buffer = window->GetBuffer();
    if (buffer.GetMode()->GetEditorMode() != Zep::EditorMode::Insert) return;
    const auto& bytes = buffer.GetWorkingBuffer();
    if (!forced) {
        const auto cursor = window->GetBufferCursor().Index();
        const char last = cursor > 0 ? char(bytes[size_t(cursor - 1)]) : ' ';
        if (!std::isalnum(static_cast<unsigned char>(last)) && last != '_' && last != '.' && last != ':') return;
    }
    // The buffer ends with a null character of its own.
    std::string text(bytes.begin(), bytes.end());
    while (!text.empty() && text.back() == '\0') text.pop_back();
    const auto cursor = std::min(size_t(window->GetBufferCursor().Index()), text.size());
    auto completion = m_completer(std::string_view(text).substr(0, cursor), text);
    if (completion.candidates.empty()) return;
    if (completion.candidates.size() == 1 && completion.candidates[0] == completion.word) return;
    // A single letter starts too many names.
    if (!forced && !completion.isField && completion.word.size() < 2) return;
    m_completion.emplace();
    m_completion->completion = std::move(completion);
}

void PCSX::Widgets::ZepEditor::acceptCompletion() {
    auto* window = m_editor->GetActiveTabWindow()->GetActiveWindow();
    auto& buffer = window->GetBuffer();
    const auto& completion = m_completion->completion;
    const auto& name = completion.candidates[m_completion->selected];
    const auto end = window->GetBufferCursor();
    const long start = end.Index() - long(completion.word.size());
    const auto startIterator = Zep::GlyphIterator(&buffer, start);
    if (completion.word != name) {
        if (!completion.word.empty()) {
            buffer.GetMode()->AddCommand(
                std::make_shared<Zep::ZepCommand_DeleteRange>(buffer, startIterator, end, end, startIterator));
        }
        buffer.GetMode()->AddCommand(
            std::make_shared<Zep::ZepCommand_Insert>(buffer, startIterator, name, startIterator));
    }
    m_completionCursor = start + long(name.size());
    window->SetBufferCursor(Zep::GlyphIterator(&buffer, m_completionCursor));
    m_completionSize = buffer.GetWorkingBuffer().size();
    m_completion.reset();
}

bool PCSX::Widgets::ZepEditor::completionKeys() {
    const auto mods = ImGui::GetIO().KeyMods;
    if (mods == ImGuiMod_Ctrl && ImGui::IsKeyPressed(ImGuiKey_Space)) {
        openCompletion(true);
        return true;
    }
    // With a modifier, these keys select text, switch windows, and so on.
    if (!m_completion || mods != ImGuiMod_None) return false;
    auto& popup = *m_completion;
    const auto count = popup.completion.candidates.size();
    if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
        popup.selected = (popup.selected + 1) % count;
        popup.moved = true;
    } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
        popup.selected = (popup.selected + count - 1) % count;
        popup.moved = true;
    } else if (ImGui::IsKeyPressed(ImGuiKey_Tab) || (popup.moved && ImGui::IsKeyPressed(ImGuiKey_Enter))) {
        acceptCompletion();
    } else {
        // The editor gets this one as well: it leaves the insert mode of Vim.
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) m_completion.reset();
        return false;
    }
    return true;
}

void PCSX::Widgets::ZepEditor::drawCompletion() {
    static constexpr size_t c_rows = 10;
    const auto& popup = *m_completion;
    const auto& candidates = popup.completion.candidates;

    Zep::NVec2f pos, size;
    m_editor->GetActiveTabWindow()->GetActiveWindow()->GetCursorInfo(pos, size);
    // The cursor can be scrolled out of the editor, which is the last item.
    if (pos.y < ImGui::GetItemRectMin().y || pos.y > ImGui::GetItemRectMax().y) return;
    const auto* viewport = ImGui::GetWindowViewport();
    const bool above = pos.y > viewport->GetCenter().y;
    const float right = viewport->Pos.x + viewport->Size.x - m_completionWidth;
    const float x = std::max(viewport->Pos.x, std::min(pos.x, right));
    ImGui::SetNextWindowPos(ImVec2(x, above ? pos.y : pos.y + size.y), ImGuiCond_Always, ImVec2(0, above ? 1 : 0));
    // A tooltip goes to the viewport of the mouse otherwise.
    ImGui::SetNextWindowViewport(viewport->ID);
    static constexpr auto c_flags = ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_NoDecoration |
                                    ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoDocking |
                                    ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin(fmt::format("##Completion{}", fmt::ptr(this)).c_str(), nullptr, c_flags)) {
        const auto first = popup.selected < c_rows ? 0 : popup.selected - c_rows + 1;
        const auto last = std::min(first + c_rows, candidates.size());
        for (auto i = first; i < last; i++) {
            ImGui::PushID(int(i));
            ImGui::Selectable(candidates[i].c_str(), i == popup.selected);
            ImGui::PopID();
        }
        if (last < candidates.size()) ImGui::TextDisabled(_("%d more"), int(candidates.size() - last));
        m_completionWidth = ImGui::GetWindowWidth();
    }
    ImGui::End();
}

std::string PCSX::Widgets::ZepEditor::ReplParse(Zep::ZepBuffer& buffer, const Zep::GlyphIterator& cursorOffset,
                                                Zep::ReplParseType type) {
    ZEP_UNUSED(cursorOffset);
    ZEP_UNUSED(type);

    Zep::GlyphRange range;
    if (type == Zep::ReplParseType::OuterExpression) {
        range = buffer.GetExpression(Zep::ExpressionType::Outer, cursorOffset, {'('}, {')'});
    } else if (type == Zep::ReplParseType::SubExpression) {
        range = buffer.GetExpression(Zep::ExpressionType::Inner, cursorOffset, {'('}, {')'});
    } else {
        range = Zep::GlyphRange(buffer.Begin(), buffer.End());
    }

    if (range.first >= range.second) return "<No Expression>";

    const auto& text = buffer.GetWorkingBuffer();
    auto eval = std::string(text.begin() + range.first.Index(), text.begin() + range.second.Index());

    // Flash the evaluated expression
    Zep::FlashType flashType = Zep::FlashType::Flash;
    float time = 1.0f;
    buffer.BeginFlash(time, flashType, range);

    //    auto ret = chibi_repl(scheme, NULL, eval);
    //    ret = RTrim(ret);

    //    GetEditor().SetCommandText(ret);
    //    return ret;

    return "";
}

std::string PCSX::Widgets::ZepEditor::ReplParse(const std::string& str) {
    //    auto ret = chibi_repl(scheme, NULL, str);
    //    ret = RTrim(ret);
    //    return ret;
    return "";
}

bool PCSX::Widgets::ZepEditor::ReplIsFormComplete(const std::string& str, int& indent) {
    int count = 0;
    for (auto& ch : str) {
        if (ch == '(') count++;
        if (ch == ')') count--;
    }

    if (count < 0) {
        indent = -1;
        return false;
    } else if (count == 0) {
        return true;
    }

    int count2 = 0;
    indent = 1;
    for (auto& ch : str) {
        if (ch == '(') count2++;
        if (ch == ')') count2--;
        if (count2 == count) {
            break;
        }
        indent++;
    }
    return false;
}

void PCSX::Widgets::ZepEditor::Notify(std::shared_ptr<Zep::ZepMessage> message) {
    if (message->messageId == Zep::Msg::GetClipBoard) {
        const char* clip = ImGui::GetClipboardText();
        message->str = clip ? clip : "";
        message->handled = true;
    } else if (message->messageId == Zep::Msg::SetClipBoard) {
        ImGui::SetClipboardText(message->str.c_str());
        message->handled = true;
    } else if (message->messageId == Zep::Msg::RequestQuit) {
        // hahano.gif
    } else if (message->messageId == Zep::Msg::ToolTip) {
#if 0
        auto spTipMsg = std::static_pointer_cast<Zep::ToolTipMessage>(message);
        if (spTipMsg->location.Valid() && spTipMsg->pBuffer) {
            auto pSyntax = spTipMsg->pBuffer->GetSyntax();
            if (pSyntax) {
                if (pSyntax->GetSyntaxAt(spTipMsg->location).foreground == Zep::ThemeColor::Identifier) {
                    auto spMarker = std::make_shared<Zep::RangeMarker>(*spTipMsg->pBuffer);
                    spMarker->SetDescription("This is an identifier");
                    spMarker->SetHighlightColor(Zep::ThemeColor::Identifier);
                    spMarker->SetTextColor(Zep::ThemeColor::Text);
                    spTipMsg->spMarker = spMarker;
                    spTipMsg->handled = true;
                } else if (pSyntax->GetSyntaxAt(spTipMsg->location).foreground == Zep::ThemeColor::Keyword) {
                    auto spMarker = std::make_shared<Zep::RangeMarker>(*spTipMsg->pBuffer);
                    spMarker->SetDescription("This is a keyword");
                    spMarker->SetHighlightColor(Zep::ThemeColor::Keyword);
                    spMarker->SetTextColor(Zep::ThemeColor::Text);
                    spTipMsg->spMarker = spMarker;
                    spTipMsg->handled = true;
                }
            }
        }
#endif
    }
}
