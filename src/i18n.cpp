#include "i18n.hpp"
#include "util.hpp"
#include <unordered_map>
#include <algorithm>

namespace ve {

namespace {
struct Pair { const wchar_t* en; const wchar_t* tr; };
#include "i18n_ru.inc"

struct Table {
    std::unordered_map<std::wstring, std::wstring> exact;   // all pairs
    std::vector<std::pair<std::wstring, std::wstring>> frag;  // core messages, longest first
};
std::string g_lang = "en";
Table g_tab;
std::unordered_map<const wchar_t*, const wchar_t*> g_ptr;  // literal address -> translation (cheap per-frame lookups)

void build(const Pair* a, size_t na, const Pair* b, size_t nb) {
    g_tab = Table();
    for (size_t i = 0; i < na; i++) g_tab.exact.emplace(a[i].en, a[i].tr);
    for (size_t i = 0; i < nb; i++) {
        g_tab.exact.emplace(b[i].en, b[i].tr);
        g_tab.frag.push_back({b[i].en, b[i].tr});
    }
    std::sort(g_tab.frag.begin(), g_tab.frag.end(), [](auto& x, auto& y) { return x.first.size() > y.first.size(); });
}
}  // namespace

const std::vector<LangInfo>& languages() {
    static const std::vector<LangInfo> v = {{"en", L"English"}, {"ru", L"Русский"}};
    return v;
}

void setLang(const std::string& code) {
    g_ptr.clear();
    if (code == "ru") {
        g_lang = "ru";
        build(kRuUi, sizeof(kRuUi) / sizeof(kRuUi[0]), kRuMsg, sizeof(kRuMsg) / sizeof(kRuMsg[0]));
    } else {
        g_lang = "en";
        g_tab = Table();
    }
}
const std::string& lang() { return g_lang; }

const wchar_t* TR(const wchar_t* en) {
    if (g_tab.exact.empty()) return en;
    auto c = g_ptr.find(en);
    if (c != g_ptr.end()) return c->second;
    auto it = g_tab.exact.find(en);
    const wchar_t* r = it == g_tab.exact.end() ? en : it->second.c_str();
    g_ptr.emplace(en, r);
    return r;
}

std::string TRU(const char* en) {
    if (g_tab.exact.empty()) return en;
    auto it = g_tab.exact.find(widen(en));
    return it == g_tab.exact.end() ? std::string(en) : narrow(it->second);
}

std::string TRM(const std::string& msg) {
    if (g_tab.exact.empty() || msg.empty()) return msg;
    std::wstring w = widen(msg);
    auto it = g_tab.exact.find(w);
    if (it != g_tab.exact.end()) return narrow(it->second);
    for (auto& f : g_tab.frag) {
        if (f.first.size() < 3) continue;
        size_t p = 0;
        while ((p = w.find(f.first, p)) != std::wstring::npos) { w.replace(p, f.first.size(), f.second); p += f.second.size(); }
    }
    return narrow(w);
}

}  // namespace ve
