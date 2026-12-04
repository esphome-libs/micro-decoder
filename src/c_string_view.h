// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// @file c_string_view.h
/// @brief CStringView: a non-owning view of NUL-terminated text

#pragma once

#include <cstddef>
#include <cstdlib>
#include <string>

namespace micro_decoder {

/**
 * @brief Non-owning view of text that is guaranteed to be NUL-terminated
 *
 * Lets text be handed to C APIs that take a `const char*` without copying it first. A plain
 * std::string_view cannot do that: it may end anywhere inside a larger buffer. This view can
 * only be built from a std::string or a const character array whose last element is a NUL,
 * such as a string literal, so c_str() is always safe to pass on.
 *
 * @note The view holds a pointer, not a copy. The text it was built from must outlive every
 * use of the view and must not be modified or reallocated meanwhile. Building one from a
 * temporary std::string does not compile, which catches the most common way to break that.
 */
class CStringView {
public:
    /// @brief Constructs an empty view
    constexpr CStringView() = default;

    /// @brief Views the characters of a std::string the caller keeps alive
    /// @note Implicit, like std::string_view's conversions, so a std::string can be passed
    /// wherever a view is taken.
    /// @param str Text to view; must outlive the view and stay unchanged while it is used
    // cppcheck-suppress noExplicitConstructor  // converting is the point of a view type
    CStringView(const std::string& str) : data_(str.c_str()), size_(str.size()) {}

    /// @brief Views a string literal, or any const character array ending in a NUL
    /// @note The length is measured up to the first NUL rather than taken from N, so an
    /// array holding shorter text is viewed correctly too. An array whose last element is
    /// not a NUL fails to compile in a constant expression and aborts otherwise, rather than
    /// letting the length scan run off its end.
    /// @param literal Character array whose last element is a NUL
    template <size_t N>
    // cppcheck-suppress noExplicitConstructor  // lets a literal stand in for a view
    constexpr CStringView(const char (&literal)[N])
        : data_(literal), size_(terminated_length(literal)) {}

    /// @brief Refuses a writable array, whose text could change while the view points at it
    template <size_t N>
    CStringView(char (&)[N]) = delete;

    /// @brief Refuses a temporary, which would be destroyed while the view still points at it
    CStringView(const std::string&&) = delete;

    /// @brief Returns the text as a NUL-terminated C string
    /// @return Pointer to the first character; never nullptr
    constexpr const char* c_str() const {
        return this->data_;
    }

    /// @brief Returns the length of the text, excluding the terminating NUL
    /// @return Number of characters
    constexpr size_t size() const {
        return this->size_;
    }

    /// @brief Returns true when the text is empty
    /// @return true if size() is 0
    constexpr bool empty() const {
        return this->size_ == 0;
    }

private:
    /// @brief Returns the length of the text in a NUL-terminated array
    /// @param text Character array whose last element must be a NUL
    /// @return Characters before the first NUL
    template <size_t N>
    static constexpr size_t terminated_length(const char (&text)[N]) {
        // std::abort() is not constexpr, so reaching it in a constant expression is a
        // compile error
        return text[N - 1] == '\0' ? std::char_traits<char>::length(text)
                                   : (std::abort(), static_cast<size_t>(0));
    }

    // Pointer fields
    const char* data_{""};

    // size_t fields
    size_t size_{0};
};

}  // namespace micro_decoder
