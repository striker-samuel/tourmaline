// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace tour::brush {

// In increasing order of freedom. Preview permits repeated, side-effect-free
// calls on the editor thread. Parallel additionally permits concurrent calls
// from worker threads. Keep unannotated project callbacks on the editor thread.
enum class Evaluation { EditOnly, Preview, Parallel };

// One table per interaction contract. The host installs compiled code at
// setup. Data names an entry by its stable key and cannot supply code.
// Entries never move or get replaced. Keep the table alive for all handles
// and finish registration before using it from workers.
template <class Interaction> class Interactions {
  public:
    struct Entry {
        std::string label;
        Interaction impl;
        Evaluation evaluation;
    };
    Interactions() = default;
    Interactions(const Interactions&) = delete;
    Interactions& operator=(const Interactions&) = delete;

    bool Register(std::string key,
                  std::string label,
                  Interaction impl,
                  Evaluation evaluation = Evaluation::EditOnly) {
        if (key.empty() || label.empty() || !impl ||
            key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "0123456789._-") != std::string::npos)
            return false;
        return entries.try_emplace(std::move(key), std::move(label), std::move(impl), evaluation)
            .second;
    }
    const Entry* Find(std::string_view key) const {
        auto it = entries.find(key);
        return it == entries.end() ? nullptr : &it->second;
    }
    const auto& Entries() const {
        return entries;
    }

  private:
    std::map<std::string, Entry, std::less<>> entries;
};

// A contact is a resolved hit (surface, volume, property, etc). Stroke
// ownership stays with the backing document, including sparse undo and
// publication. A gap breaks interpolation without ending the transaction.
enum class StrokeEnd { Commit, Cancel };
template <class Document, class Contact> struct StrokeInteraction {
    void (*apply)(Document&, const Contact&);
    void (*gap)(Document&);
    void (*finish)(Document&, StrokeEnd);
    explicit operator bool() const {
        return apply && gap && finish;
    }
};

// A normalized scalar computes a destination. Flow, pressure, masks and
// quantization are applied exactly once by the caller. Palette indices and
// categorical values must never go through this interface.
using ScalarOperation = float (*)(float current, float target) noexcept;
} // namespace tour::brush
