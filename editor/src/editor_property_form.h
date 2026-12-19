// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_native_list.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace editor {
// Retained Win32 property rows. A commit is delivered only to the same
// document, node, component and property that owned the edited control.
// A page never retains pointers into a live scene or an editor stack frame.
class PropertyForm {
  public:
    enum class Kind {
        Caption,
        Action,
        Boolean,
        Choice,
        Text,
        Multiline,
        Number,
        Mask,
        Progress,
        Readonly,
        Swatch,
        Image,
        Table,
        Filter
    };
    struct Impl;
    bool Attach(void* parent);
    void Begin(const void* document, uint64_t key);
    void End();
    static PropertyForm* Current();
    void Push(std::string name);
    void Pop();
    void Disabled(bool disabled);
    void Enable();
    bool Changed() const;
#ifdef _WIN32
    void Image(const char* key,
               const uint8_t* pixels,
               int width,
               int height,
               int maxHeight,
               uint64_t version);
    native::Selection List(const char* key,
                           std::vector<native::Column> columns,
                           std::vector<native::Row> rows,
                           int lines = 0,
                           bool palette = false,
                           std::string_view selected = {});
    bool Filter(const char* key, char* text, size_t capacity, bool focus = false);
#endif
    void Swatch(const char* label, uint32_t color);
    void Progress(float fraction);
    void Readonly(const char* label, const std::string& value, bool follow = false);
    void Note(const char* fmt, ...);
    void Hint(const char* fmt, ...);
    bool Action(const char* label, const char* hint = nullptr);
    bool Group(const char* name, bool initial = false);
    bool Disabled() const;
    bool Real(const char* label, double* value);
    bool Check(const char* label, bool* value, const char* hint);
    bool Combo(const char* label, int* value, const char* choices, const char* hint);
    bool Choice(const char* label,
                int* value,
                const std::vector<std::string>& choices,
                const char* hint = nullptr);
    bool Edit(const char* label,
              char* value,
              size_t capacity,
              const char* hint,
              bool multiline = false);
    bool Mask(const char* label, uint32_t* value);
    bool Integer(const char* label, int* value, int lo, int hi, const char* hint);
    bool Number(const char* label, float* value, float speed, float lo, float hi, const char* hint);
    bool Vector(const char* label,
                float* value,
                int count,
                float speed,
                float lo,
                float hi,
                const char* hint);

  private:
    std::shared_ptr<Impl> impl;
};
} // namespace editor
