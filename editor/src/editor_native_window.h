// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#if defined(_WIN32) && !defined(EDITOR_PORTABLE_UI)
#define EDITOR_NATIVE_TOOLS 1
#include "editor_property_form.h"
#include "editor_workspace.h"
#include <cstdint>
#include <string>
#include <string_view>

namespace editor::native {
std::wstring Wide(std::string_view text);
void Attach(SDL_Window*);
void Detach();
void FrameStart(bool blocked);
void FrameEnd();
bool Blocking();
bool BeginModal(const char* title, bool& requested, int width, int height);

// Owned tool windows retain both the form and the optional drawing surface.
// Only value events cross the boundary between the OS and the document.
bool Begin(const char* title,
           bool* open,
           int width,
           int height,
           int sidebar = 0,
           Workspace::Rect dock = {});
void End();
bool Focused();
bool DeletePressed();
bool CtrlPressed(char key);
bool Confirm(const char* question);
void Clipboard(const char* text);
bool Menu(const char* label, const char* preview = nullptr, bool context = false);
void Context(const char* label);
void Category(const char* title);
bool Item(const char* name, bool checked = false, bool enabled = true);
void EndMenu();
void* Owner();

struct Point {
    float x = 0, y = 0;
};
struct Pointer {
    Point mouse, delta, drag;
    float wheel = 0, dragMaxSquared = 0;
    bool alt = false, rightDown = false;
    bool hover = false, click = false, right = false, twice = false, down = false, released = false,
         middle = false, shift = false, ctrl = false, escape = false;
};
class Drawing {
  public:
    struct State;
    explicit Drawing(State& s) : state(s) {}
    Point Size() const;
    float Width(const char*) const;
    bool Button(const char* name, const char* help, bool checked, bool enabled);
    Pointer Start();
    void Finish();
    void Hint(const char* format, ...);
    void MoveCursor(bool resize);
    void PushClipRect(Point a, Point b, bool);
    void PopClipRect();
    void AddRectFilled(Point p, Point q, uint32_t color, float radius = 0);
    void AddRect(Point p,
                 Point q,
                 uint32_t color,
                 float radius = 0,
                 int flags = 0,
                 float thickness = 1);
    void AddCircle(Point p, float radius, uint32_t color, int count = 0, float thickness = 1);
    void AddCircleFilled(Point p, float radius, uint32_t color);
    void AddLine(Point p, Point q, uint32_t color, float thickness = 1);
    void Raster(Point a, Point b, const uint32_t* rgba, int w, int h);
    void AddQuad(Point a, Point b, Point c, Point d, uint32_t color, float thickness);
    void AddTriangleFilled(Point p, Point q, Point r, uint32_t color);
    void AddBezierCubic(Point a, Point b, Point c, Point d, uint32_t color, float thickness);
    void AddText(Point p, uint32_t color, const char* text) {
        AddText(15.f, p, color, text);
    }
    void AddText(float size, Point p, uint32_t color, const char* text, float wrap = 0);

  private:
    State& state;
};
Drawing Surface();
// Client coordinates throughout. The OS composites this layer below child windows.
Drawing* Viewport();
bool BeginViewport(int width, int height);
bool EndViewport();
bool OwnsPointer();
bool HasKeyboard();
int PickMode(const char* const* names, int count, unsigned checked);
} // namespace editor::native
#endif
