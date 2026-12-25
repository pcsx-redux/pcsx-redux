// Clip Library - wasm/emscripten backend
// Copyright (c) 2026 David Capello
//
// This source file is distributed under MIT license,
// please read LICENSE.txt for more information.

// A browser has no synchronous clipboard, and clip's interface is synchronous
// throughout. So this backend keeps a clipboard of its own, and the page
// carries text and images across: Module.pcsxCopy() gets what is copied here,
// and the page calls pcsxPaste() with the text of a paste, which it only sees
// when the user pastes.

#ifdef __EMSCRIPTEN__

#include <emscripten/emscripten.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "clip.h"
#include "clip_lock_impl.h"

namespace clip {

namespace {

struct LocalClipboard {
  std::map<format, std::vector<char>> data;
  bool has_image = false;
  image img;
  image_spec spec;
};

LocalClipboard& board() {
  static LocalClipboard b;
  return b;
}

format g_next_custom_format = 100;
std::map<std::string, format>& custom_formats() {
  static std::map<std::string, format> m;
  return m;
}

}  // anonymous namespace

lock::impl::impl(void*) : m_locked(true) {}
lock::impl::~impl() {}

bool lock::impl::clear() {
  board().data.clear();
  board().has_image = false;
  return true;
}

bool lock::impl::is_convertible(format f) const {
  if (f == image_format()) return board().has_image;
  return board().data.find(f) != board().data.end();
}

bool lock::impl::set_data(format f, const char* buf, size_t len) {
  board().data[f].assign(buf, buf + len);
  if (f == text_format()) {
    // The readers want the terminator, which the length of a text doesn't count.
    const std::string text(buf, strnlen(buf, len));
    board().data[f].assign(text.c_str(), text.c_str() + text.size() + 1);
    EM_ASM({ Module["pcsxCopy"]?.("text/plain", UTF8ToString($0)); }, text.c_str());
  }
  return true;
}

bool lock::impl::get_data(format f, char* buf, size_t len) const {
  auto it = board().data.find(f);
  if (it == board().data.end()) return false;
  const size_t n = len < it->second.size() ? len : it->second.size();
  for (size_t i = 0; i < n; ++i) buf[i] = it->second[i];
  // clip's callers size the buffer from get_data_length(), which counts the
  // terminator for text, so only pad when there is room left over.
  if (n < len) buf[n] = 0;
  return true;
}

size_t lock::impl::get_data_length(format f) const {
  auto it = board().data.find(f);
  if (it == board().data.end()) return 0;
  return it->second.size();
}

bool lock::impl::set_image(const image& image) {
  board().img = image;
  board().spec = image.spec();
  board().has_image = true;
  std::vector<uint8_t> png;
  if (image.export_to_png(png)) {
    EM_ASM({ Module["pcsxCopy"]?.("image/png", HEAPU8.slice($0, $0 + $1)); }, png.data(), png.size());
  }
  return true;
}

bool lock::impl::get_image(image& output_img) const {
  if (!board().has_image) return false;
  output_img = board().img;
  return true;
}

bool lock::impl::get_image_spec(image_spec& spec) const {
  if (!board().has_image) return false;
  spec = board().spec;
  return true;
}

format register_format(const std::string& name) {
  auto& m = custom_formats();
  auto it = m.find(name);
  if (it != m.end()) return it->second;
  return m[name] = g_next_custom_format++;
}

}  // namespace clip

extern "C" EMSCRIPTEN_KEEPALIVE void pcsxPaste(const char* text) {
  auto& data = clip::board().data;
  data.clear();
  data[clip::text_format()].assign(text, text + strlen(text) + 1);
  clip::board().has_image = false;
}

#endif
