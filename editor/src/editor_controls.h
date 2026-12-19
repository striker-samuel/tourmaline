// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_native_window.h"
#include <algorithm>
#include <string>
#include <vector>
#ifndef EDITOR_NATIVE_TOOLS
#include <imgui.h>
#endif

namespace editor::controls {
#ifdef EDITOR_NATIVE_TOOLS
inline PropertyForm& Form() {
    return *PropertyForm::Current();
}
inline bool Start(const char* label, bool* open, int width, int height, int sidebar = 0) {
    return native::Begin(label, open, width, height, sidebar);
}
inline void End() {
    native::End();
}
inline bool Focused() {
    return native::Focused();
}
inline bool RemovePressed() {
    return native::DeletePressed();
}
inline void Push(int id) {
    Form().Push(std::to_string(id));
}
inline void Push(const char* id) {
    Form().Push(id);
}
inline void Pop() {
    Form().Pop();
}
inline void Disable(bool b = true) {
    Form().Disabled(b);
}
inline void Enable() {
    Form().Enable();
}
inline bool Button(const char* label, char key = 0) {
    return Form().Action(label) || (key && native::CtrlPressed(key));
}
inline bool Check(const char* label, bool* p) {
    return Form().Check(label, p, nullptr);
}
inline bool Float(const char* label, float* p, float step = 0.1f, float low = 0, float high = 0) {
    return Form().Number(label, p, step, low, high, nullptr);
}
inline bool Vector(const char* label,
                   float* p,
                   int n,
                   float step = 0.1f,
                   float low = 0,
                   float high = 0) {
    return Form().Vector(label, p, n, step, low, high, nullptr);
}
inline bool Integer(const char* label, int* p, int low = 0, int high = 0) {
    return Form().Integer(label, p, low, high, nullptr);
}
inline bool Real(const char* label, double* p) {
    return Form().Real(label, p);
}
inline bool Edit(const char* label, char* p, size_t cap, bool multiline = false) {
    return Form().Edit(label, p, cap, nullptr, multiline);
}
inline bool Choice(const char* label, int* p, const char* values) {
    return Form().Combo(label, p, values, nullptr);
}
inline bool Choice(const char* label, int* p, const char* const* values, int n) {
    return Form().Choice(label, p, std::vector<std::string>(values, values + n));
}
inline bool Fold(const char* label, bool initial = false) {
    return Form().Group(label, initial);
}
inline bool Menu(const char* label, const char* preview) {
    return native::Menu(label, preview);
}
inline void EndMenu() {
    native::EndMenu();
}
inline bool MenuItem(const char* name, bool checked = false) {
    return native::Item(name, checked);
}
inline void Context(const char* name) {
    native::Context(name);
}
inline bool OpenContext(const char* name) {
    return native::Menu(name, nullptr, true);
}
inline void CloseContext() {
    native::EndMenu();
}
inline bool MenuCategory(const char* name) {
    native::Category(name);
    return true;
}
inline void Category(const char* name) {
    native::Category(name);
}
inline bool Activated() {
    return Form().Changed();
}
inline bool Committed() {
    return Form().Changed();
}
inline bool Edited() {
    return Form().Changed();
}
inline void Progress(float fraction) {
    Form().Progress(fraction);
}
inline void Copy(const char* text) {
    native::Clipboard(text);
}
template <typename... T> void Note(const char* format, T... args) {
    Form().Note(format, args...);
}
template <typename... T> void Hint(const char* format, T... args) {
    Form().Hint(format, args...);
}
inline void Heading(const char* label) {
    Form().Note("%s", label);
}
#else
inline bool Start(const char* label, bool* open, int width, int height, int = 0) {
    ImGui::SetNextWindowSize({float(width), float(height)}, ImGuiCond_FirstUseEver);
    if (ImGui::Begin(label, open))
        return true;
    ImGui::End();
    return false;
}
inline void End() {
    ImGui::End();
}
inline bool Focused() {
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
}
inline bool RemovePressed() {
    return !ImGui::IsAnyItemActive() &&
           (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace));
}
inline void Push(int id) {
    ImGui::PushID(id);
}
inline void Push(const char* id) {
    ImGui::PushID(id);
}
inline void Pop() {
    ImGui::PopID();
}
inline void Disable(bool b = true) {
    ImGui::BeginDisabled(b);
}
inline void Enable() {
    ImGui::EndDisabled();
}
inline bool Button(const char* label, char = 0) {
    return ImGui::Button(label);
}
inline bool Check(const char* label, bool* p) {
    return ImGui::Checkbox(label, p);
}
inline bool Float(const char* label, float* p, float step = 0.1f, float low = 0, float high = 0) {
    return ImGui::DragFloat(label, p, step, low, high, "%.4g", ImGuiSliderFlags_AlwaysClamp);
}
inline bool Vector(const char* label,
                   float* p,
                   int n,
                   float step = 0.1f,
                   float low = 0,
                   float high = 0) {
    return ImGui::DragScalarN(
        label, ImGuiDataType_Float, p, n, step, &low, &high, "%.4g", ImGuiSliderFlags_AlwaysClamp);
}
inline bool Integer(const char* label, int* p, int low = 0, int high = 0) {
    return low < high ? ImGui::SliderInt(label, p, low, high) : ImGui::InputInt(label, p);
}
inline bool Real(const char* label, double* p) {
    return ImGui::InputDouble(label, p);
}
inline bool Edit(const char* label, char* p, size_t cap, bool multiline = false) {
    return multiline ? ImGui::InputTextMultiline(
                           label, p, cap, {-1, -1}, ImGuiInputTextFlags_AllowTabInput)
                     : ImGui::InputText(label, p, cap);
}
inline bool Choice(const char* label, int* p, const char* values) {
    return ImGui::Combo(label, p, values);
}
inline bool Choice(const char* label, int* p, const char* const* values, int n) {
    return ImGui::Combo(label, p, values, n);
}
inline bool Fold(const char* label, bool initial = false) {
    return ImGui::CollapsingHeader(label, initial ? ImGuiTreeNodeFlags_DefaultOpen : 0);
}
inline bool Menu(const char* label, const char* preview) {
    return ImGui::BeginCombo(label, preview);
}
inline void EndMenu() {
    ImGui::EndCombo();
}
inline bool MenuItem(const char* name, bool checked = false) {
    return ImGui::Selectable(name, checked);
}
inline void Context(const char* name) {
    ImGui::OpenPopup(name);
}
inline bool OpenContext(const char* name) {
    return ImGui::BeginPopup(name);
}
inline void CloseContext() {
    ImGui::EndPopup();
}
inline bool MenuCategory(const char* name) {
    return ImGui::BeginMenu(name);
}
inline void Category(const char* name) {
    ImGui::SeparatorText(name);
}
inline bool Activated() {
    return ImGui::IsItemActivated();
}
inline bool Committed() {
    return ImGui::IsItemDeactivatedAfterEdit();
}
inline bool Edited() {
    return ImGui::IsItemEdited();
}
inline void Progress(float fraction) {
    ImGui::ProgressBar(fraction, ImVec2(-1, 0), "");
}
inline void Copy(const char* text) {
    ImGui::SetClipboardText(text);
}
template <typename... T> void Note(const char* format, T... args) {
    ImGui::TextWrapped(format, args...);
}
template <typename... T> void Hint(const char* format, T... args) {
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(format, args...);
}
inline void Heading(const char* label) {
    ImGui::SeparatorText(label);
}
#endif
} // namespace editor::controls
