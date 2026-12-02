#pragma once

#include <cstddef>
#include <string>
#include <string_view>

// Terminal styling with the terminal's own 16 colours, so it follows the user's theme (Noctalia
// writes it into kitty): blue as the primary accent, magenta as the second, green new, yellow
// changed, red deleted. Plain text when NO_COLOR is set or output is not a terminal.
namespace navette::term {

inline constexpr std::string_view Bold = "1";
inline constexpr std::string_view Grey = "90";
inline constexpr std::string_view Red = "31";
inline constexpr std::string_view Green = "32";
inline constexpr std::string_view Yellow = "33";
inline constexpr std::string_view Blue = "34";
inline constexpr std::string_view Magenta = "35";
inline constexpr std::string_view Cyan = "36";
inline constexpr std::string_view Soft = "37"; // secondary text

bool colour();
int columns();
std::string paint(std::string_view text, std::string_view style, std::string_view extra = {});
// "Folder/Sub/" grey, "name.md" bold: the file stands out, like eza.
std::string path(std::string_view path, int width = 0);
// A badge for a sync action: arrow and a word, coloured by what happened.
// `kind` is an event or log kind; `created` tells new files from changed ones.
std::string badge(std::string_view kind, bool created);
// mise-style bar: filled cells in blue, the rest dotted grey.
std::string bar(std::size_t done, std::size_t total, int width);
std::string duration(double seconds);
// Visible width of a string with ANSI codes and UTF-8 (one column per character).
int width(std::string_view text);
std::string cut(std::string_view text, int width);

} // namespace navette::term
