#include "imgui_memory_editor.h"

#include <stdio.h>      // sprintf, scanf
#include <stdint.h>     // uint8_t, etc.

#include <algorithm>

#include "fmt/format.h"
#include "imgui_stdlib.h"

#if defined(_MSC_VER) && !defined(snprintf)
#define ImSnprintf  _snprintf
#else
#define ImSnprintf  snprintf
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#define _PRISizeT   "I"
#else
#define _PRISizeT   "z"
#endif

#if defined(_MSC_VER) || defined(_UCRT)
#pragma warning (push)
#pragma warning (disable: 4996) // warning C4996: 'sprintf': This function or variable may be unsafe.
#endif

MemoryEditor::MemoryEditor(bool& show, size_t base_addr, size_t &goto_addr) : Open(show), BaseAddr(base_addr), OffsetAddr(goto_addr)
{
	// Settings
	ReadOnly = false;
	Cols = 16;
	OptShowOptions = true;
	OptShowDataPreview = false;
	OptShowHexII = false;
	OptShowAscii = true;
	OptGreyOutZeroes = true;
	OptUpperCaseHex = true;
	OptMidColsCount = 8;
	OptAddrDigitsCount = 0;
	OptFooterExtraHeight = 0.0f;
	HighlightColor = IM_COL32(255, 255, 255, 50);
	HighlightFn = nullptr;
	MouseHovered = false;
	MouseHoveredAddr = 0;
	// State/Internals
	ContentsWidthChanged = false;
	DataPreviewAddr = DataEditingAddr = (size_t)-1;
	DataEditingTakeFocus = false;
	GotoAddr = (size_t)-1;
	HighlightMin = HighlightMax = (size_t)-1;
	PreviewEndianness = 0;
	PreviewDataType = ImGuiDataType_S32;
        RestoreOffset = true;
    SelAnchor = SelCursor = (size_t)-1;
    Selecting = false;
}

void MemoryEditor::GotoAddrAndHighlight(size_t addr_min, size_t addr_max)
{
	GotoAddr = addr_min;
	HighlightMin = addr_min;
	HighlightMax = addr_max;
}

void MemoryEditor::CalcSizes(Sizes& s, size_t mem_size)
{
	if (PushMonoFont) PushMonoFont();
	ImGuiStyle& style = ImGui::GetStyle();
	s.AddrDigitsCount = OptAddrDigitsCount;
	if (s.AddrDigitsCount == 0)
		for (size_t n = BaseAddr + mem_size - 1; n > 0; n >>= 4)
			s.AddrDigitsCount++;
	s.LineHeight = ImGui::GetTextLineHeight();
	s.GlyphWidth = ImGui::CalcTextSize("F").x + 1;                  // We assume the font is mono-space
	s.ByteWidth = (float)(int)(s.GlyphWidth * 2.0f);
	s.ByteSpacingWidth = (float)(int)(s.GlyphWidth * 0.5f);
	s.HexCellWidth = (float)(int)((s.ByteWidth * (float)(int)DataTypeGetSize(PreviewDataType) + s.ByteSpacingWidth));             // "FF " we include trailing space in the width to easily catch clicks everywhere
	s.SpacingBetweenMidCols = (float)(int)(s.HexCellWidth * 0.25f); // Every OptMidColsCount columns we add a bit of extra spacing
	s.OffsetHexMinX = (s.AddrDigitsCount + 2) * s.GlyphWidth;
	s.OffsetHexMaxX = s.OffsetHexMinX + (s.HexCellWidth * (float)(int)(Cols / DataTypeGetSize(PreviewDataType)));
	s.OffsetAsciiMinX = s.OffsetAsciiMaxX = s.OffsetHexMaxX;
	if (OptShowAscii)
	{
		s.OffsetAsciiMinX = s.OffsetHexMaxX + s.GlyphWidth * 1;
		if (OptMidColsCount > 0)
			s.OffsetAsciiMinX += (float)((Cols + OptMidColsCount - 1) / OptMidColsCount) * s.SpacingBetweenMidCols;
		s.OffsetAsciiMaxX = s.OffsetAsciiMinX + Cols * s.GlyphWidth;
	}
	s.WindowWidth = s.OffsetAsciiMaxX + style.ScrollbarSize + style.WindowPadding.x * 2 + s.GlyphWidth;
	if (PushMonoFont) ImGui::PopFont();
}

ImU8 MemoryEditor::ReadByte(size_t addr) const
{
	if (Cache.BulkReadFn) return Cache.read(addr);
	if (ReadFn) return ReadFn(addr);
	return 0;
}

// Maps a screen position to the byte address under it, clamped to the displayed memory.
// 'origin' is the screen position of the top-left of the scrolled contents.
size_t MemoryEditor::AddrFromPoint(const Sizes& s, const ImVec2& origin, const ImVec2& point, size_t mem_size) const
{
	if (mem_size == 0) return (size_t)-1;
	const size_t lines = (mem_size + Cols - 1) / Cols;
	const float fy = (point.y - origin.y) / s.LineHeight;
	const size_t line = fy < 0.0f ? 0 : std::min((size_t)fy, lines - 1);
	const float x = point.x - origin.x;
	size_t col = 0;
	if (OptShowAscii && x >= s.OffsetAsciiMinX)
	{
		const float fx = (x - s.OffsetAsciiMinX) / s.GlyphWidth;
		col = std::min((size_t)fx, (size_t)Cols - 1);
	}
	else
	{
		const size_t group_size = DataTypeGetSize(PreviewDataType);
		for (int n = 0; n < Cols; n++)
		{
			float byte_pos_x = s.OffsetHexMinX + s.ByteWidth * n + s.ByteSpacingWidth * (n / group_size);
			if (OptMidColsCount > 0)
				byte_pos_x += (float)(n / OptMidColsCount) * s.SpacingBetweenMidCols;
			if (x < byte_pos_x) break;
			col = n;
		}
	}
	return std::min(line * Cols + col, mem_size - 1);
}

// Renders the selected bytes as hex dump lines: address, hex bytes, then |ASCII| when shown.
// Bytes of a line outside of the selection are left blank so the columns stay aligned.
std::string MemoryEditor::GetSelectionAsText(size_t mem_size) const
{
	std::string out;
	if (SelAnchor == (size_t)-1 || SelCursor == (size_t)-1 || mem_size == 0) return out;
	const size_t first = std::min(std::min(SelAnchor, SelCursor), mem_size - 1);
	const size_t last = std::min(std::max(SelAnchor, SelCursor), mem_size - 1);
	int addr_digits = OptAddrDigitsCount;
	if (addr_digits == 0)
		for (size_t n = BaseAddr + mem_size - 1; n > 0; n >>= 4)
			addr_digits++;
	const char* format_address = OptUpperCaseHex ? "{:0{}X}: " : "{:0{}x}: ";
	const char* format_byte = OptUpperCaseHex ? "{:02X} " : "{:02x} ";
	for (size_t line_start = first - (first % Cols); line_start <= last; line_start += Cols)
	{
		std::string line = fmt::format(fmt::runtime(format_address), BaseAddr + line_start, addr_digits);
		std::string ascii;
		for (int n = 0; n < Cols; n++)
		{
			const size_t addr = line_start + n;
			if (OptMidColsCount > 0 && n > 0 && (n % OptMidColsCount) == 0)
				line += ' ';
			if (addr < first || addr > last)
			{
				line += "   ";
				ascii += ' ';
				continue;
			}
			const ImU8 b = ReadByte(addr);
			line += fmt::format(fmt::runtime(format_byte), b);
			ascii += (b < 32 || b >= 128) ? '.' : (char)b;
		}
		// The ASCII column goes between bars, so that a paste can tell it apart from the hex bytes.
		if (OptShowAscii)
		{
			line += " |";
			line += ascii;
			line += '|';
		}
		while (!line.empty() && line.back() == ' ')
			line.pop_back();
		out += line;
		out += '\n';
	}
	return out;
}

void MemoryEditor::CopySelection(size_t mem_size) const
{
	const std::string text = GetSelectionAsText(mem_size);
	if (!text.empty())
		ImGui::SetClipboardText(text.c_str());
}

// Pastes hex values from the clipboard at the start of the selection, and selects the pasted bytes.
// Accepts whitespace or comma separated tokens made of an even number of hex digits, with an optional 0x prefix.
// Returns false, writing nothing, if the clipboard doesn't contain valid hex data.
bool MemoryEditor::PasteClipboard(size_t mem_size)
{
	const char* text = ImGui::GetClipboardText();
	if (!text || SelAnchor == (size_t)-1 || SelCursor == (size_t)-1) return false;

	auto hex_value = [](char c) -> int {
		if (c >= '0' && c <= '9') return c - '0';
		if (c >= 'a' && c <= 'f') return c - 'a' + 10;
		if (c >= 'A' && c <= 'F') return c - 'A' + 10;
		return -1;
	};
	auto is_separator = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ','; };

	std::vector<ImU8> bytes;
	auto parse_tokens = [&](const char* p, const char* stop) -> bool {
		while (p < stop)
		{
			if (is_separator(*p)) { p++; continue; }
			const char* end = p;
			while (end < stop && !is_separator(*end)) end++;
			if (end - p > 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
			if (p == end || ((end - p) & 1)) return false;
			for (; p < end; p += 2)
			{
				const int hi = hex_value(p[0]);
				const int lo = hex_value(p[1]);
				if (hi < 0 || lo < 0) return false;
				bytes.push_back((ImU8)((hi << 4) | lo));
			}
		}
		return true;
	};

	// A line in the format GetSelectionAsText writes ("addr: hex bytes |ascii|") contributes only what is
	// between the address and the first bar, whatever the column layout it was copied with.
	const char* line = text;
	while (*line)
	{
		const char* eol = line;
		while (*eol && *eol != '\n') eol++;
		const char* colon = line;
		while (colon < eol && hex_value(*colon) >= 0) colon++;
		if (colon > line && colon + 1 < eol && colon[0] == ':' && colon[1] == ' ')
		{
			const char* hex = colon + 2;
			const char* stop = hex;
			while (stop < eol && *stop != '|') stop++;
			if (!parse_tokens(hex, stop)) return false;
		}
		else if (!parse_tokens(line, eol))
			return false;
		line = *eol ? eol + 1 : eol;
	}

	const size_t start = std::min(SelAnchor, SelCursor);
	if (bytes.empty() || start >= mem_size) return false;
	const size_t count = std::min(bytes.size(), mem_size - start);
	for (size_t i = 0; i < count; i++)
		WriteFn(start + i, bytes[i]);
	Cache.invalidate();
	SelAnchor = start;
	SelCursor = start + count - 1;
	return true;
}

// Standalone Memory Editor window
void MemoryEditor::DrawWindow(const char* title, size_t mem_size)
{
	Sizes s;
	CalcSizes(s, mem_size);
	ImGui::SetNextWindowSize(ImVec2(s.WindowWidth, s.WindowWidth * 0.60f), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(s.WindowWidth, FLT_MAX));

	if (ImGui::Begin(title, &Open, ImGuiWindowFlags_NoScrollbar))
	{
		if (ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
			ImGui::OpenPopup("context");
		DrawContents(mem_size);
		if (ContentsWidthChanged)
		{
			CalcSizes(s, mem_size);
			ImGui::SetWindowSize(ImVec2(s.WindowWidth, ImGui::GetWindowSize().y));
		}
	}
	ImGui::End();
}

// Memory Editor contents only
void MemoryEditor::DrawContents(size_t mem_size)
{
	if (Cols < 1)
		Cols = 1;

	// Invalidate cache at the start of each frame
	Cache.setSize(mem_size);
	Cache.invalidate();

	Sizes s;
	CalcSizes(s, mem_size);
	if (PushMonoFont) PushMonoFont();
	ImGuiStyle& style = ImGui::GetStyle();

	// We begin into our scrolling region with the 'ImGuiWindowFlags_NoMove' in order to prevent click from moving the window.
	// This is used as a facility since our main click detection code doesn't assign an ActiveId so the click would normally be caught as a window-move.
	const float height_separator = style.ItemSpacing.y;
	float footer_height = OptFooterExtraHeight;
	if (OptShowOptions)
		footer_height += height_separator + ImGui::GetFrameHeightWithSpacing() * 1;
	if (OptShowDataPreview)
		footer_height += height_separator + ImGui::GetFrameHeightWithSpacing() * 1 + ImGui::GetTextLineHeightWithSpacing() * 3;
	ImGui::BeginChild("##scrolling", ImVec2(0, -footer_height), false, ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav);
	ImDrawList* draw_list = ImGui::GetWindowDrawList();

	// Draw vertical separator
	ImVec2 window_pos = ImGui::GetWindowPos();
	if (OptShowAscii)
		draw_list->AddLine(ImVec2(window_pos.x + s.OffsetAsciiMinX - s.GlyphWidth, window_pos.y), ImVec2(window_pos.x + s.OffsetAsciiMinX - s.GlyphWidth, window_pos.y + 9999), ImGui::GetColorU32(ImGuiCol_Border));

	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0, 0));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));

	// We are not really using the clipper API correctly here, because we rely on visible_start_addr/visible_end_addr for our scrolling function.
	const ImVec2 avail_size = ImGui::GetContentRegionAvail();
	const int line_total_count = (int)((mem_size + Cols - 1) / Cols);
	ImGuiListClipper clipper;
	clipper.Begin(line_total_count, s.LineHeight);

	bool data_next = false;

	// Without a WriteFn, behave as ReadOnly: bytes can still be selected and previewed, but not written.
	const bool read_only = ReadOnly || !WriteFn;
	if (DataEditingAddr >= mem_size)
		DataEditingAddr = (size_t)-1;
	if (DataPreviewAddr >= mem_size)
		DataPreviewAddr = (size_t)-1;

	size_t preview_data_type_size = DataTypeGetSize(PreviewDataType);

	// Byte selection: a click selects a byte, dragging extends the selection to a range. A single selected byte is
	// edited in place, while a range has no active text input so that CTRL-C / CTRL-V operate on the whole range.
	if (SelAnchor >= mem_size || SelCursor >= mem_size)
		SelAnchor = SelCursor = (size_t)-1;
	const ImVec2 content_origin = ImGui::GetCursorScreenPos();
	if (Selecting)
	{
		if (ImGui::IsMouseDown(ImGuiMouseButton_Left))
		{
			const ImVec2 mouse_pos = ImGui::GetIO().MousePos;
			const size_t addr = AddrFromPoint(s, content_origin, mouse_pos, mem_size);
			if (addr != (size_t)-1)
				SelCursor = addr;
			// Scroll while dragging outside of the view
			const ImVec2 child_pos = ImGui::GetWindowPos();
			const float scroll_step = s.LineHeight * 20.0f * ImGui::GetIO().DeltaTime;
			if (mouse_pos.y < child_pos.y)
				ImGui::SetScrollY(ImGui::GetScrollY() - scroll_step);
			else if (mouse_pos.y > child_pos.y + ImGui::GetWindowSize().y)
				ImGui::SetScrollY(ImGui::GetScrollY() + scroll_step);
		}
		else
		{
			Selecting = false;
			if (SelAnchor == SelCursor && SelAnchor != (size_t)-1)
			{
				DataEditingAddr = SelAnchor;
				DataEditingTakeFocus = true;
			}
		}
	}
	if (SelAnchor != SelCursor)
	{
		DataEditingAddr = (size_t)-1;
		DataEditingTakeFocus = false;
	}

	size_t paste_edit_addr = (size_t)-1;
	if (ImGui::IsWindowFocused() && !Selecting && SelAnchor != (size_t)-1)
	{
		// While a byte is being edited, its text input handles CTRL-C itself.
		if (DataEditingAddr == (size_t)-1 && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C))
			CopySelection(mem_size);
		if (!read_only && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_V) && PasteClipboard(mem_size))
		{
			// The text input is skipped this frame so that it doesn't paste on its own.
			DataEditingAddr = (size_t)-1;
			DataEditingTakeFocus = false;
			if (SelAnchor == SelCursor)
				paste_edit_addr = SelAnchor;
			DataPreviewAddr = SelAnchor;
		}
	}
	const bool has_selection_range = SelAnchor != SelCursor;
	const size_t sel_min = std::min(SelAnchor, SelCursor);
	const size_t sel_max = std::max(SelAnchor, SelCursor);
	const ImU32 color_selection = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);

	size_t data_editing_addr_next = (size_t)-1;
	auto begin_selection = [&](size_t addr) {
		Selecting = true;
		// The byte input or an arrow key may have asked to move the edit in the same frame; the click wins.
		data_next = false;
		data_editing_addr_next = (size_t)-1;
		// Shift+click extends from the current anchor, which is the edited byte when there is no range yet.
		if (!ImGui::GetIO().KeyShift || SelAnchor == (size_t)-1)
			SelAnchor = addr;
		SelCursor = addr;
		DataEditingAddr = (size_t)-1;
		DataEditingTakeFocus = false;
		// User clicked away from any pattern search address, set them to -1
		if (addr < HighlightMin || addr >= HighlightMax) {
			DataPreviewAddr = addr;
			HighlightMin = HighlightMax = (size_t)-1;
		}
	};

	if (DataEditingAddr != (size_t)-1)
	{
		// Move cursor but only apply on next frame so scrolling with be synchronized (because currently we can't change the scrolling while the window is being rendered)
		if (ImGui::IsKeyPressed(ImGuiKey_UpArrow) && (ptrdiff_t)DataEditingAddr >= (ptrdiff_t)Cols) { data_editing_addr_next = DataEditingAddr - Cols; }
		else if (ImGui::IsKeyPressed(ImGuiKey_DownArrow) && (ptrdiff_t)DataEditingAddr < (ptrdiff_t)mem_size - Cols) { data_editing_addr_next = DataEditingAddr + Cols; }
		else if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) && (ptrdiff_t)DataEditingAddr > (ptrdiff_t)0) { data_editing_addr_next = DataEditingAddr - 1; }
		else if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) && (ptrdiff_t)DataEditingAddr < (ptrdiff_t)mem_size - 1) { data_editing_addr_next = DataEditingAddr + 1; }
	}

	const ImU32 color_text = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 color_disabled = OptGreyOutZeroes ? ImGui::GetColorU32(ImGuiCol_TextDisabled) : color_text;

	const char* format_address = OptUpperCaseHex ? "%0*" _PRISizeT "X: " : "%0*" _PRISizeT "x: ";
	const char* format_byte = OptUpperCaseHex ? "%02X" : "%02x";
	const char* format_byte_space = OptUpperCaseHex ? "%02X " : "%02x ";

	auto formatter_variable_hex = [this](size_t count, size_t addr) {
		return fmt::format(fmt::runtime(OptUpperCaseHex ? "{0:0{1}X}" : "{0:0{1}x}"), addr, count);
	};

	auto formatter_byte = [this](ImU8 byte) {
		return fmt::format(fmt::runtime(OptUpperCaseHex ? "{:02X}" : "{:02x}"), byte);
	};

	MouseHovered = false;
	MouseHoveredAddr = 0;

	while (clipper.Step())
		for (int line_i = clipper.DisplayStart; line_i < clipper.DisplayEnd; line_i++) // display only visible lines
		{
			size_t addr = (size_t)line_i * Cols;
			ImGui::Text(format_address, s.AddrDigitsCount, BaseAddr + addr);

			// Draw Hexadecimal
			for (int n = 0; n < Cols && addr < mem_size; n++, addr++)
			{
				float byte_pos_x = s.OffsetHexMinX + s.ByteWidth * n + s.ByteSpacingWidth * (n / preview_data_type_size);
				if (OptMidColsCount > 0)
					byte_pos_x += (float)(n / OptMidColsCount) * s.SpacingBetweenMidCols;
				ImGui::SameLine(byte_pos_x);

				// Draw highlight or custom background color
				size_t DataPreviewHighlightBase = DataPreviewAddr & ~(preview_data_type_size - 1);
				bool is_highlight_from_user_range = (HighlightMin && addr >= HighlightMin && addr < HighlightMax);
				bool is_highlight_from_user_func = (HighlightFn && HighlightFn(addr));
				bool is_highlight_from_preview = (addr >= DataPreviewHighlightBase && addr < DataPreviewHighlightBase + preview_data_type_size);

				ImU32 bg_color = 0;
				if (has_selection_range && addr >= sel_min && addr <= sel_max)
					bg_color = color_selection;
				else if (is_highlight_from_user_range || is_highlight_from_user_func || is_highlight_from_preview)
					bg_color = HighlightColor;
				else if (BgColorFn)
					bg_color = BgColorFn(addr);
				if (bg_color != 0)
				{
					ImVec2 pos = ImGui::GetCursorScreenPos();
					float bg_width = s.ByteWidth;
					draw_list->AddRectFilled(pos, ImVec2(pos.x + bg_width, pos.y + s.LineHeight), bg_color);
				}

				if (DataEditingAddr == addr)
				{
					// Display text input on current byte
					bool data_write = false;
					ImGui::PushID((void*)addr);
					if (DataEditingTakeFocus)
					{
						ImGui::SetKeyboardFocusHere(0);
						AddrInputBuf = formatter_variable_hex(s.AddrDigitsCount, BaseAddr + addr);
						auto byte = ReadByte(addr);
						DataInputBuf = formatter_byte(byte);
					}
					struct UserData
					{
						// FIXME: We should have a way to retrieve the text edit cursor position more easily in the API, this is rather tedious. This is such a ugly mess we may be better off not using InputText() at all here.
						static int Callback(ImGuiInputTextCallbackData* data)
						{
							UserData* user_data = (UserData*)data->UserData;
							if (!data->HasSelection())
								user_data->CursorPos = data->CursorPos;
							if (data->SelectionStart == 0 && data->SelectionEnd == data->BufTextLen)
							{
								// When not editing a byte, always refresh its InputText content pulled from underlying memory data
								// (this is a bit tricky, since InputText technically "owns" the master copy of the buffer we edit it in there)
								data->DeleteChars(0, data->BufTextLen);
								data->InsertChars(0, user_data->CurrentBufOverwrite);
								data->SelectionStart = 0;
								data->SelectionEnd = 2;
								data->CursorPos = 0;
							}
							return 0;
						}
						char   CurrentBufOverwrite[3];  // Input
						int    CursorPos;               // Output
					};
					UserData user_data;
					user_data.CursorPos = -1;
					ImSnprintf(user_data.CurrentBufOverwrite, 3, format_byte, ReadByte(addr));
					ImGuiInputTextFlags flags = ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_NoHorizontalScroll | ImGuiInputTextFlags_CallbackAlways;
					if (read_only)
						flags |= ImGuiInputTextFlags_ReadOnly;
#if IMGUI_VERSION_NUM >= 18104
					flags |= ImGuiInputTextFlags_AlwaysOverwrite;
#else
					flags |= ImGuiInputTextFlags_AlwaysInsertMode;
#endif
					ImGui::SetNextItemWidth(s.GlyphWidth * 2);
					if (ImGui::InputText("##data", &DataInputBuf, flags, UserData::Callback, &user_data))
						data_write = data_next = true;
					else if (!DataEditingTakeFocus && !ImGui::IsItemActive())
						DataEditingAddr = data_editing_addr_next = (size_t)-1;
					DataEditingTakeFocus = false;
					if (user_data.CursorPos >= 2)
						data_write = data_next = true;
					if (data_editing_addr_next != (size_t)-1)
						data_write = data_next = false;
					unsigned int data_input_value = 0;
					if (!read_only && data_write && sscanf(DataInputBuf.c_str(), "%X", &data_input_value) == 1)
					{
						WriteFn(addr, (ImU8)data_input_value);
						Cache.invalidate();
					}
					if (ImGui::IsItemHovered())
					{
						MouseHovered = true;
						MouseHoveredAddr = addr;
					}
					// A press on the byte being edited starts a range too, so a drag can begin from it.
					if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseClicked(0))
						begin_selection(addr);
					ImGui::PopID();
				}
				else
				{
					// NB: The trailing space is not visible but ensure there's no gap that the mouse cannot click on.
					ImU8 b = ReadByte(addr);

					if (OptShowHexII)
					{
						if ((b >= 32 && b < 128))
							ImGui::Text(".%c ", b);
						else if (b == 0xFF && OptGreyOutZeroes)
							ImGui::TextDisabled("## ");
						else if (b == 0x00)
							ImGui::Text("   ");
						else
							ImGui::Text(format_byte_space, b);
					}
					else
					{
						if (b == 0 && OptGreyOutZeroes)
							ImGui::TextDisabled("00 ");
						else
							ImGui::Text(format_byte_space, b);
					}
					if (ImGui::IsItemHovered())
					{
						MouseHovered = true;
						MouseHoveredAddr = addr;
					}
					// The byte input being edited holds the active id, so look past it for the click.
					if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseClicked(0))
						begin_selection(addr);
				}
			}

			if (OptShowAscii)
			{
				// Draw ASCII values
				ImGui::SameLine(s.OffsetAsciiMinX);
				ImVec2 pos = ImGui::GetCursorScreenPos();
				addr = (size_t)line_i * Cols;

				const float mouse_off_x = ImGui::GetIO().MousePos.x - pos.x;
				const size_t mouse_addr = (mouse_off_x >= 0.0f && mouse_off_x < s.OffsetAsciiMaxX - s.OffsetAsciiMinX) ? addr + (size_t)(mouse_off_x / s.GlyphWidth) : (size_t)-1;

				ImGui::PushID(line_i);
				ImGui::InvisibleButton("ascii", ImVec2(s.OffsetAsciiMaxX - s.OffsetAsciiMinX, s.LineHeight));
				if (ImGui::IsItemActivated() && mouse_addr < mem_size)
					begin_selection(mouse_addr);
				if (ImGui::IsItemHovered())
				{
					MouseHovered = true;
					MouseHoveredAddr = mouse_addr;
				}
				ImGui::PopID();
				for (int n = 0; n < Cols && addr < mem_size; n++, addr++)
				{
					if (addr == DataEditingAddr)
					{
						draw_list->AddRectFilled(pos, ImVec2(pos.x + s.GlyphWidth, pos.y + s.LineHeight), ImGui::GetColorU32(ImGuiCol_FrameBg));
						draw_list->AddRectFilled(pos, ImVec2(pos.x + s.GlyphWidth, pos.y + s.LineHeight), ImGui::GetColorU32(ImGuiCol_TextSelectedBg));
					}
					else if (has_selection_range && addr >= sel_min && addr <= sel_max)
					{
						draw_list->AddRectFilled(pos, ImVec2(pos.x + s.GlyphWidth, pos.y + s.LineHeight), color_selection);
					}
					else if (BgColorFn)
					{
						draw_list->AddRectFilled(pos, ImVec2(pos.x + s.GlyphWidth, pos.y + s.LineHeight), BgColorFn(addr));
					}
					unsigned char c = ReadByte(addr);
					char display_c = (c < 32 || c >= 128) ? '.' : c;
					draw_list->AddText(pos, (display_c == c) ? color_text : color_disabled, &display_c, &display_c + 1);
					pos.x += s.GlyphWidth;
				}
			}
		}
	if (PushMonoFont) ImGui::PopFont();
	ImGui::PopStyleVar(2);
	ImGui::EndChild();

	// Notify the main window of our ideal child content size (FIXME: we are missing an API to get the contents size from the child)
	ImVec2 backup_pos = ImGui::GetCursorScreenPos();
	ImGui::SetCursorPosX(s.WindowWidth);
	ImGui::Dummy(ImVec2(0.0f, 0.0f));
	ImGui::SetCursorScreenPos(backup_pos);

	if (paste_edit_addr != (size_t)-1 && data_editing_addr_next == (size_t)-1)
		data_editing_addr_next = paste_edit_addr;

	if (data_next && DataEditingAddr != (size_t)-1 && DataEditingAddr + 1 < mem_size)
	{
		DataEditingAddr = DataPreviewAddr = DataEditingAddr + 1;
		DataEditingTakeFocus = true;
	}
	else if (data_editing_addr_next != (size_t)-1)
	{
		DataEditingAddr = data_editing_addr_next;
		DataEditingTakeFocus = true;
		// User clicked away from any pattern search address, set them to -1
		if (data_editing_addr_next < HighlightMin || data_editing_addr_next >= HighlightMax) {
			DataPreviewAddr = data_editing_addr_next;
			HighlightMin = HighlightMax = (size_t)-1;
		}
	}

	const bool lock_show_data_preview = OptShowDataPreview;
	if (OptShowOptions)
	{
		ImGui::Separator();
		DrawOptionsLine(s, mem_size);
	}

	if (lock_show_data_preview)
	{
		ImGui::Separator();
		DrawPreviewLine(s, mem_size);
	}

	if (GotoAddr != (size_t)-1)
	{
		if (GotoAddr < mem_size)
		{
			// s.LineHeight is measured with the mono font (see CalcSizes), matching the clipper's line height.
			ImGui::BeginChild("##scrolling");
			ImGui::SetScrollY((GotoAddr / Cols) * s.LineHeight - avail_size.y * 0.5f);
			ImGui::EndChild();
			DataEditingAddr = DataPreviewAddr = GotoAddr;
			DataEditingTakeFocus = true;
		}
		GotoAddr = (size_t)-1;
	}

	// Keyboard navigation and goto move the edited byte, which becomes the current selection.
	if (DataEditingAddr != (size_t)-1)
		SelAnchor = SelCursor = DataEditingAddr;
}

void MemoryEditor::DrawOptionsLine(const Sizes& s, size_t mem_size)
{
	ImGuiStyle& style = ImGui::GetStyle();
	const char* format_range = OptUpperCaseHex ? "Range %0*" _PRISizeT "X..%0*" _PRISizeT "X" : "Range %0*" _PRISizeT "x..%0*" _PRISizeT "x";

	// Options menu
	if (ImGui::Button("Options"))
		ImGui::OpenPopup("context");
	if (ImGui::BeginPopup("context"))
	{
		ImGui::SetNextItemWidth(s.GlyphWidth * 7 + style.FramePadding.x * 2.0f);
		if (ImGui::DragInt("##cols", &Cols, 0.2f, 4, 32, "%d cols")) { ContentsWidthChanged = true; if (Cols < 1) Cols = 1; }
		ImGui::Checkbox("Show Data Preview", &OptShowDataPreview);
		ImGui::Checkbox("Show HexII", &OptShowHexII);
		if (ImGui::Checkbox("Show Ascii", &OptShowAscii)) { ContentsWidthChanged = true; }
		ImGui::Checkbox("Grey out zeroes", &OptGreyOutZeroes);
		ImGui::Checkbox("Uppercase Hex", &OptUpperCaseHex);
		ImGui::Separator();
		if (ImGui::MenuItem("Copy selection as text", "Ctrl+C", false, SelAnchor != (size_t)-1 && SelCursor != (size_t)-1))
			CopySelection(mem_size);

		ImGui::EndPopup();
	}

	ImGui::SameLine();
	ImGui::Text(format_range, s.AddrDigitsCount, BaseAddr, s.AddrDigitsCount, BaseAddr + mem_size - 1);
	ImGui::SameLine();
	ImGui::SetNextItemWidth((s.AddrDigitsCount + 1) * s.GlyphWidth + style.FramePadding.x * 2.0f);

    if (RestoreOffset && OffsetAddr > 0) {
        GotoAddr = OffsetAddr;
        HighlightMin = HighlightMax = (size_t)-1;
        RestoreOffset = false;
    }

    if (ImGui::InputText("##addr", &AddrInputBuf, ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_EnterReturnsTrue)) {
          size_t goto_addr;
          if (sscanf(AddrInputBuf.c_str(), "%" _PRISizeT "X", &goto_addr) == 1) {
                  GotoAddr = goto_addr - BaseAddr;
                  OffsetAddr = GotoAddr; // Back up the offset since it gets trashed later down the line
                  HighlightMin = HighlightMax = (size_t)-1;
          }
    }

    // Clear Input Address and reset to beginning of address space
    ImGui::SameLine();
    if (ImGui::Button("Clear Input")) {
                AddrInputBuf.clear();
                GotoAddr = 0;
                OffsetAddr = 0;
    }

    // Export memory via a function, if available
    if (ExportFn) {
        ImGui::SameLine();
        if (ImGui::Button("Export Memory")) {
            ExportFn(mem_size, BaseAddr);
        }
    }
}

void MemoryEditor::DrawPreviewLine(const Sizes& s, size_t mem_size)
{
	ImGuiStyle& style = ImGui::GetStyle();
	ImGui::AlignTextToFramePadding();
	ImGui::Text("Preview as:");
	ImGui::SameLine();
	ImGui::SetNextItemWidth((s.GlyphWidth * 10.0f) + style.FramePadding.x * 2.0f + style.ItemInnerSpacing.x);

	static const ImGuiDataType supported_data_types[] = { ImGuiDataType_S8, ImGuiDataType_U8, ImGuiDataType_S16, ImGuiDataType_U16, ImGuiDataType_S32, ImGuiDataType_U32, ImGuiDataType_S64, ImGuiDataType_U64, ImGuiDataType_Float, ImGuiDataType_Double, ImGuiDataType_Bool };
	if (ImGui::BeginCombo("##combo_type", DataTypeGetDesc(PreviewDataType), ImGuiComboFlags_HeightLargest))
	{
		for (int n = 0; n < IM_ARRAYSIZE(supported_data_types); n++)
		{
			ImGuiDataType data_type = supported_data_types[n];
			if (ImGui::Selectable(DataTypeGetDesc(data_type), PreviewDataType == data_type))
				PreviewDataType = data_type;
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine();
	ImGui::SetNextItemWidth((s.GlyphWidth * 6.0f) + style.FramePadding.x * 2.0f + style.ItemInnerSpacing.x);
	ImGui::Combo("##combo_endianness", &PreviewEndianness, "LE\0BE\0\0");

	char buf[128] = "";
	float x = s.GlyphWidth * 6.0f;
	bool has_value = DataPreviewAddr != (size_t)-1 && DataPreviewAddr < mem_size;
	if (has_value)
		DrawPreviewData(DataPreviewAddr, mem_size, PreviewDataType, DataFormat_Dec, buf, (size_t)IM_ARRAYSIZE(buf));
	ImGui::Text("Dec"); ImGui::SameLine(x); ImGui::TextUnformatted(has_value ? buf : "N/A");
	if (has_value)
		DrawPreviewData(DataPreviewAddr, mem_size, PreviewDataType, DataFormat_Hex, buf, (size_t)IM_ARRAYSIZE(buf));
	ImGui::Text("Hex"); ImGui::SameLine(x); ImGui::TextUnformatted(has_value ? buf : "N/A");
	if (has_value)
		DrawPreviewData(DataPreviewAddr, mem_size, PreviewDataType, DataFormat_Bin, buf, (size_t)IM_ARRAYSIZE(buf));
	buf[IM_ARRAYSIZE(buf) - 1] = 0;
	ImGui::Text("Bin"); ImGui::SameLine(x); ImGui::TextUnformatted(has_value ? buf : "N/A");
}

// Utilities for Data Preview (since we don't access imgui_internal.h)
// FIXME: This technically depends on ImGuiDataType order.
const char* MemoryEditor::DataTypeGetDesc(ImGuiDataType data_type) const
{
	const char* descs[] = { "Int8", "Uint8", "Int16", "Uint16", "Int32", "Uint32", "Int64", "Uint64", "Float", "Double", "Bool" };
	IM_ASSERT(data_type >= 0 && data_type < IM_ARRAYSIZE(descs));
	return descs[data_type];
}

size_t MemoryEditor::DataTypeGetSize(ImGuiDataType data_type) const
{
	const size_t sizes[] = { 1, 1, 2, 2, 4, 4, 8, 8, sizeof(float), sizeof(double), 1 };
	IM_ASSERT(data_type >= 0 && data_type < IM_ARRAYSIZE(sizes));
	return sizes[data_type];
}

const char* MemoryEditor::DataFormatGetDesc(DataFormat data_format) const
{
	const char* descs[] = { "Bin", "Dec", "Hex" };
	IM_ASSERT(data_format >= 0 && data_format < DataFormat_COUNT);
	return descs[data_format];
}

bool MemoryEditor::IsBigEndian() const
{
	ImU16 x = 1;
	char c[2];
	memcpy(c, &x, 2);
	return c[0] != 0;
}

void* MemoryEditor::EndiannessCopyBigEndian(void* _dst, void* _src, size_t s, int is_little_endian)
{
	if (is_little_endian)
	{
		ImU8* dst = (ImU8*)_dst;
		ImU8* src = (ImU8*)_src + s - 1;
		for (int i = 0, n = (int)s; i < n; ++i)
			memcpy(dst++, src--, 1);
		return _dst;
	}
	else
	{
		return memcpy(_dst, _src, s);
	}
}

void* MemoryEditor::EndiannessCopyLittleEndian(void* _dst, void* _src, size_t s, int is_little_endian)
{
	if (is_little_endian)
	{
		return memcpy(_dst, _src, s);
	}
	else
	{
		ImU8* dst = (ImU8*)_dst;
		ImU8* src = (ImU8*)_src + s - 1;
		for (int i = 0, n = (int)s; i < n; ++i)
			memcpy(dst++, src--, 1);
		return _dst;
	}
}

void* MemoryEditor::EndiannessCopy(void* dst, void* src, size_t size) const
{
	static void* (*fp)(void*, void*, size_t, int) = nullptr;
	if (fp == nullptr)
		fp = IsBigEndian() ? EndiannessCopyBigEndian : EndiannessCopyLittleEndian;
	return fp(dst, src, size, PreviewEndianness);
}

const char* MemoryEditor::FormatBinary(const ImU8* buf, int width) const
{
	IM_ASSERT(width <= 64);
	size_t out_n = 0;
	static char out_buf[64 + 8 + 1];
	int n = width / 8;
	for (int j = n - 1; j >= 0; --j)
	{
		for (int i = 0; i < 8; ++i)
			out_buf[out_n++] = (buf[j] & (1 << (7 - i))) ? '1' : '0';
		out_buf[out_n++] = ' ';
	}
	IM_ASSERT(out_n < IM_ARRAYSIZE(out_buf));
	out_buf[out_n] = 0;
	return out_buf;
}

// [Internal]
void MemoryEditor::DrawPreviewData(size_t addr, size_t mem_size, ImGuiDataType data_type, DataFormat data_format, char* out_buf, size_t out_buf_size) const
{
	if (addr >= mem_size) { out_buf[0] = 0; return; }
	ImU8 buf[8];
	size_t elem_size = DataTypeGetSize(data_type);
	size_t size = addr + elem_size > mem_size ? mem_size - addr : elem_size;
	for (int i = 0, n = (int)size; i < n; ++i)
		buf[i] = ReadByte(addr + i);

	if (data_format == DataFormat_Bin)
	{
		ImU8 binbuf[8];
		EndiannessCopy(binbuf, buf, size);
		ImSnprintf(out_buf, out_buf_size, "%s", FormatBinary(binbuf, (int)size * 8));
		return;
	}

	out_buf[0] = 0;
	switch (data_type)
	{
	case ImGuiDataType_S8:
	{
		ImS8 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%hhd", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%02x", data & 0xFF); return; }
		break;
	}
	case ImGuiDataType_U8:
	{
		ImU8 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%hhu", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%02x", data & 0XFF); return; }
		break;
	}
	case ImGuiDataType_S16:
	{
		ImS16 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%hd", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%04x", data & 0xFFFF); return; }
		break;
	}
	case ImGuiDataType_U16:
	{
		ImU16 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%hu", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%04x", data & 0xFFFF); return; }
		break;
	}
	case ImGuiDataType_S32:
	{
		ImS32 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%d", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%08x", data); return; }
		break;
	}
	case ImGuiDataType_U32:
	{
		ImU32 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%u", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%08x", data); return; }
		break;
	}
	case ImGuiDataType_S64:
	{
		ImS64 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%lld", (long long)data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%016llx", (long long)data); return; }
		break;
	}
	case ImGuiDataType_U64:
	{
		ImU64 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%llu", (long long)data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "0x%016llx", (long long)data); return; }
		break;
	}
	case ImGuiDataType_Float:
	{
		float data = 0.0f;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%f", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "%a", data); return; }
		break;
	}
	case ImGuiDataType_Double:
	{
		double data = 0.0;
		EndiannessCopy(&data, buf, size);
		if (data_format == DataFormat_Dec) { ImSnprintf(out_buf, out_buf_size, "%f", data); return; }
		if (data_format == DataFormat_Hex) { ImSnprintf(out_buf, out_buf_size, "%a", data); return; }
		break;
	}
	case ImGuiDataType_Bool:
	{
		ImS8 data = 0;
		EndiannessCopy(&data, buf, size);
		if (data == 0)
			memcpy(out_buf, "false", 6);
		else
			memcpy(out_buf, "true", 5);
		return;
	}
	default:
	case ImGuiDataType_COUNT:
		break;
	} // Switch
	IM_ASSERT(0); // Shouldn't reach
}
