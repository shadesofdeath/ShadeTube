#pragma once
// File and folder names made from catalog text (downloads' Artist \ Album \ Title, podcast episodes): one component
// Windows accepts and that survives the UTF-8 round trip of the records that store it.
//  - characters Windows refuses (\ / : * ? " < > |) and other control characters become "_", tabs / line breaks a
//    space, runs of spaces one space;
//  - cut to `maxChars` UTF-16 units first, never inside a surrogate pair (half an emoji would be stored as U+FFFD and
//    never found again); unpaired surrogates become "_";
//  - then leading spaces and trailing spaces / dots go (Windows drops them from a created folder, so a path that kept
//    them names a folder that does not exist);
//  - device names (CON, NUL.mp3, COM1, LPT¹, CONIN$...) get a "_" in front; an empty result is "_".
// Linux (FileName.cpp): the same rules (portable names: exFAT / NTFS / FAT drives, Samba shares, a library moved
// between the systems), the cut counted in UTF-16 units too; device names stay ordinary names there, a leading "."
// becomes "_" and a name is at most 200 UTF-8 bytes. Only names the app makes go through it: existing files are read
// by the bytes of their names.
#include <string>
#include <string_view>

namespace st {

std::wstring sanitizeFileName(std::wstring_view name, size_t maxChars = 100);
std::wstring sanitizeFileName(std::string_view utf8, size_t maxChars = 100);

} // namespace st
