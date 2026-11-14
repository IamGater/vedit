// UI localisation. The source strings are English (they are the lookup keys); other languages are
// tables of {English, translation} pairs in i18n.cpp. English is the default and needs no lookup.
#pragma once
#include <string>
#include <vector>

namespace ve {

struct LangInfo { const char* code; const wchar_t* name; };
const std::vector<LangInfo>& languages();  // code ("en", "ru") and the language's own name

void setLang(const std::string& code);     // unknown codes fall back to English
const std::string& lang();

// UI-thread only. Return the translation of an English literal, or the literal itself.
const wchar_t* TR(const wchar_t* en);
std::string TRU(const char* en);           // same, UTF-8
// Text coming from the core (errors, progress lines): exact match, else known fragments are replaced.
std::string TRM(const std::string& msg);

}  // namespace ve
