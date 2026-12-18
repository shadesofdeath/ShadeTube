#include "lyrics/Translate.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#include <nlohmann/json.hpp>
#if !defined(_WIN32) && !defined(ST_NATIVE_MAC)
#include <glib.h>
#endif
#if defined(ST_NATIVE_MAC)
#include <CoreFoundation/CoreFoundation.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <elscore.h>
#include <elssrvc.h>
#endif

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace st::lyrics {

using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr int kCacheVersion = 1;

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n\v\f");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n\v\f");
    return s.substr(b, e - b + 1);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// A language code reduced to what sameLanguage() compares: the primary subtag (old codes mapped to current ones), and
// for Chinese the script (zh-cn simplified / zh-tw traditional; "zh" when the code doesn't say).
std::string normalizeLanguage(std::string_view code) {
    std::string c = lower(trim(code));
    std::replace(c.begin(), c.end(), '_', '-');
    const size_t dash = c.find('-');
    std::string primary = c.substr(0, dash);
    const std::string rest = dash == std::string::npos ? std::string() : c.substr(dash + 1);
    if (primary == "iw") return "he";
    if (primary == "jw") return "jv";
    if (primary == "in") return "id";
    if (primary == "ji") return "yi";
    if (primary == "nb" || primary == "nn") return "no";
    if (primary == "fil") return "tl";
    if (primary == "zh") {
        if (rest.find("hant") != std::string::npos || rest.find("tw") != std::string::npos ||
            rest.find("hk") != std::string::npos || rest.find("mo") != std::string::npos)
            return "zh-tw";
        if (!rest.empty()) return "zh-cn";
    }
    return primary;
}

// The lines a translation is fitted to: a lyrics change (another source, an edited .lrc) makes the cache stale.
std::string fingerprint(const Lyrics& l) {
    uint64_t h = 1469598103934665603ull;   // FNV-1a 64
    for (const auto& line : l.lines) {
        for (unsigned char c : line.text) h = (h ^ c) * 1099511628211ull;
        h = (h ^ '\n') * 1099511628211ull;
    }
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::string safeName(const std::string& s) {
    std::string out;
    for (char c : s)
        out.push_back((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' ? c : '_');
    return out;
}

// cache/lyrics-translations/<key>.<lang>.json:
//   {"v":1, "fp":"<fingerprint>", "n":<lines>, "src":"tr", "provider":"google", "same":false, "lines":[text per line]}
fs::path cachePath(const std::string& key, const std::string& target) {
    if (key.empty() || target.empty()) return {};
    const auto dir = paths::cacheDir() / L"lyrics-translations";
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir / (safeName(key) + "." + safeName(lower(target)) + ".json");
}

void writeCache(const fs::path& p, const Lyrics& l, const Translation& t) {
    if (p.empty()) return;
    const json j{{"v", kCacheVersion}, {"fp", fingerprint(l)}, {"n", l.lines.size()},   {"src", t.sourceLanguage},
                 {"provider", t.provider}, {"same", t.sameLanguage}, {"lines", t.lines}};
    auto tmp = p;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return;
        const std::string s = j.dump();
        f.write(s.data(), static_cast<std::streamsize>(s.size()));
        if (!f) return;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) fs::remove(tmp, ec);
}

// Unchanged by the translator (a name, an English line in a song otherwise translated into English): nothing to show.
bool sameText(const std::string& a, const std::string& b) { return foldForSearch(toWide(a)) == foldForSearch(toWide(b)); }

std::vector<std::string> splitNewlines(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == '\n') {
            out.emplace_back(trim(std::string_view(s).substr(start, i - start)));
            start = i + 1;
        }
    }
    while (!out.empty() && out.back().empty()) out.pop_back();   // a trailing newline
    return out;
}

std::string googleRequest(const std::string& text, const std::string& target, const YoutubeExplode::CancellationToken& ct) {
    const std::string url = "https://translate.googleapis.com/translate_a/single?client=gtx&sl=auto&tl=" +
                            http::urlEncode(target) + "&dt=t";
    const auto r = http::postForm(url, {{"q", text}}, {{"Accept", "application/json"}}, ct);
    if (!r.isSuccessStatusCode())
        throw http::HttpError(r.statusCode, r.body, "Google Translate HTTP " + std::to_string(r.statusCode));
    return r.body;
}

#ifndef _WIN32
// Latin-script languages the app translates, told apart by their most frequent short words (lyrics are full of them).
// Words shared by several languages count for each.
struct Stopwords {
    const char* lang;
    const char* words;
};
constexpr Stopwords kStopwords[] = {
    {"en", "the and you to of in it is my me that for on with your be are was we all don can what this so but not have "
           "know just when like now will never i a love"},
    {"de", "ich du und die der das nicht ist mich mir dich dir ein eine es zu wir sie mit auf wie was nur noch den dem "
           "sind war kann mein dein nie immer auch wenn aber dass"},
    {"es", "el la de que y en no me te mi tu un una es lo se por con para yo como pero si todo quiero al del los las "
           "más sin"},
    {"fr", "je tu le la les de et un une est pas que qui ne me te moi toi mon ma dans pour sur avec nous vous il elle "
           "ce plus tout au des du"},
    {"pt", "eu você que não de e o a os as um uma é me te meu minha do da no na com para por mais mas se tudo quero "
           "vou sem"},
    {"it", "io tu che non di e il la lo gli un una è mi ti me te mio mia per con nel della del ma se come più sei "
           "sono ancora"},
    {"nl", "ik je jij de het een en niet is van dat mijn me mij jou op in met voor zijn wat ook maar nog wel als er "
           "naar zo"},
    {"tr", "bir ve ben sen bu da de ne ama için gibi çok beni seni benim senin her yok var mi mı değil kadar daha "
           "hiç şimdi bana sana"},
    {"id", "aku kau kamu yang dan di ini itu tak tidak dengan untuk akan ada cinta dia kita kami hati saja sudah "
           "bisa karena jangan dari ke"},
    {"pl", "nie i w się na to że z jest ja ty mnie cię mi ci do jak co tak ale już o po mój moja tylko czy"},
};

// The Latin-script language with clearly the most of its short words in `text` ("" when none stands out).
std::string latinByWords(const std::wstring& text) {
    std::vector<std::string> words;
#if defined(ST_NATIVE_MAC)
    std::wstring word;
    auto flush = [&] {
        if (!word.empty()) {
            std::vector<UniChar> u16;
            u16.reserve(word.size() * 2);
            for (wchar_t wc : word) {
                char32_t cp = static_cast<char32_t>(wc);
                if (cp <= 0xFFFF) u16.push_back(static_cast<UniChar>(cp));
                else {
                    cp -= 0x10000;
                    u16.push_back(static_cast<UniChar>(0xD800 + (cp >> 10)));
                    u16.push_back(static_cast<UniChar>(0xDC00 + (cp & 0x3FF)));
                }
            }
            CFMutableStringRef mut = CFStringCreateMutable(kCFAllocatorDefault, 0);
            CFStringAppendCharacters(mut, u16.data(), static_cast<CFIndex>(u16.size()));
            CFStringLowercase(mut, nullptr);
            CFStringNormalize(mut, kCFStringNormalizationFormC);
            const CFIndex maxLen = CFStringGetMaximumSizeForEncoding(CFStringGetLength(mut), kCFStringEncodingUTF8) + 1;
            std::string utf8(static_cast<size_t>(std::max<CFIndex>(maxLen, 1)), '\0');
            if (CFStringGetCString(mut, utf8.data(), maxLen, kCFStringEncodingUTF8)) {
                utf8.resize(std::strlen(utf8.c_str()));
                if (!utf8.empty()) words.push_back(std::move(utf8));
            }
            CFRelease(mut);
            word.clear();
        }
    };
    const CFCharacterSetRef alphaSet = CFCharacterSetGetPredefined(kCFCharacterSetLetter);
    const CFCharacterSetRef markSet = CFCharacterSetGetPredefined(kCFCharacterSetNonBase);
    for (const wchar_t c : text) {
        const UTF32Char uc = static_cast<UTF32Char>(c);
        if (CFCharacterSetIsLongCharacterMember(alphaSet, uc) || CFCharacterSetIsLongCharacterMember(markSet, uc)) {
            word.push_back(c);
        } else {
            flush();
        }
    }
    flush();
#else
    std::string word;
    auto flush = [&] {
        if (!word.empty()) words.push_back(std::move(word));
        word.clear();
    };
    for (const wchar_t c : text) {
        if (g_unichar_isalpha(static_cast<gunichar>(c)) || g_unichar_ismark(static_cast<gunichar>(c))) {
            char buf[8];
            const int n = g_unichar_to_utf8(g_unichar_tolower(static_cast<gunichar>(c)), buf);
            word.append(buf, static_cast<size_t>(n));
        } else {
            flush();
        }
    }
    flush();
    for (auto& w : words) {   // "é" typed as e + U+0301 is the same word
        if (gchar* n = g_utf8_normalize(w.c_str(), -1, G_NORMALIZE_NFC)) {
            w = n;
            g_free(n);
        }
    }
#endif
    std::string best, second;
    size_t bestHits = 0, secondHits = 0;
    for (const auto& [lang, list] : kStopwords) {
        size_t hits = 0;
        const std::string padded = " " + std::string(list) + " ";
        for (const auto& w : words)
            if (padded.find(" " + w + " ") != std::string::npos) ++hits;
        if (hits > bestHits) {
            second = best;
            secondHits = bestHits;
            best = lang;
            bestHits = hits;
        } else if (hits > secondHits) {
            second = lang;
            secondHits = hits;
        }
    }
    if (bestHits >= 3 && bestHits * 4 >= secondHits * 5) return best;   // at least 3 hits and 25 % ahead
    return {};
}

// Linux has no Extended Linguistic Services: the writing system decides where it is enough (Hangul, kana, Arabic,
// Devanagari, Thai, Greek, Hebrew, Han without kana; Cyrillic with Ukrainian-only letters); Latin text by its Turkish-only
// letters, else by the short words of the Latin languages the app translates; "" when unsure (the translation is still
// offered and Google detects the source).
std::string elsDetect(const std::wstring& text) {
    size_t hangul = 0, kana = 0, han = 0, cyr = 0, ukr = 0, arabic = 0, deva = 0, thai = 0, greek = 0, hebrew = 0,
           latin = 0, turkish = 0;
    for (const wchar_t c : text) {
        if (c >= 0xAC00 && c <= 0xD7A3) ++hangul;
        else if (c >= 0x3040 && c <= 0x30FF) ++kana;
        else if (c >= 0x4E00 && c <= 0x9FFF) ++han;
        else if (c >= 0x0400 && c <= 0x04FF) {
            ++cyr;
            if (c == 0x0456 || c == 0x0457 || c == 0x0454 || c == 0x0491 || c == 0x0406 || c == 0x0407 || c == 0x0404 ||
                c == 0x0490)   // і ї є ґ І Ї Є Ґ
                ++ukr;
        } else if (c >= 0x0600 && c <= 0x06FF) ++arabic;
        else if (c >= 0x0900 && c <= 0x097F) ++deva;
        else if (c >= 0x0E00 && c <= 0x0E7F) ++thai;
        else if (c >= 0x0370 && c <= 0x03FF) ++greek;
        else if (c >= 0x0590 && c <= 0x05FF) ++hebrew;
        else if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= 0xC0 && c <= 0x24F)) {
            ++latin;
            if (c == 0x011F || c == 0x011E || c == 0x015F || c == 0x015E || c == 0x0131 || c == 0x0130) ++turkish;   // ğ Ğ ş Ş ı İ
        }
    }
    const size_t letters = hangul + kana + han + cyr + arabic + deva + thai + greek + hebrew + latin;
    if (letters == 0) return {};
    const auto most = [&](size_t n) { return n * 2 > letters; };
    if (most(hangul)) return "ko";
    if (kana > 0 && most(kana + han)) return "ja";
    if (most(han)) return "zh";
    if (most(cyr)) return ukr > 0 ? "uk" : "ru";
    if (most(arabic)) return "ar";
    if (most(deva)) return "hi";
    if (most(thai)) return "th";
    if (most(greek)) return "el";
    if (most(hebrew)) return "he";
    if (most(latin) && turkish * 50 >= latin) return "tr";
    if (most(latin)) return latinByWords(text);
    return {};
}
#else
// Windows' Extended Linguistic Services language detection (offline). Its first answer is the most likely language.
std::string elsDetect(const std::wstring& text) {
    if (text.empty()) return {};
    MAPPING_ENUM_OPTIONS opts{};
    opts.Size = sizeof opts;
    GUID guid = ELS_GUID_LANGUAGE_DETECTION;
    opts.pGuid = &guid;
    PMAPPING_SERVICE_INFO services = nullptr;
    DWORD count = 0;
    if (FAILED(MappingGetServices(&opts, &services, &count)) || !services || count == 0) return {};
    std::string out;
    MAPPING_PROPERTY_BAG bag{};
    bag.Size = sizeof bag;
    if (SUCCEEDED(MappingRecognizeText(services, text.c_str(), static_cast<DWORD>(text.size()), 0, nullptr, &bag))) {
        if (bag.dwRangesCount > 0 && bag.prgResultRanges[0].pData && bag.prgResultRanges[0].dwDataSize >= sizeof(wchar_t))
            out = toUtf8(static_cast<const wchar_t*>(bag.prgResultRanges[0].pData));
        MappingFreePropertyBag(&bag);
    }
    MappingFreeServices(services);
    return out;
}
#endif

} // namespace

// ---- Helpers ---------------------------------------------------------------------------------------------------

// The UI menu has no scrolling: the list must fit the window.
constexpr TargetLanguage kTargetLanguages[] = {
    {"tr", L"Türkçe"},     {"en", L"English"},      {"de", L"Deutsch"},          {"es", L"Español"},
    {"fr", L"Français"},   {"pt", L"Português (Brasil)"},                        {"ru", L"Русский"},
    {"uk", L"Українська"}, {"id", L"Bahasa Indonesia"},                          {"ja", L"日本語"},
    {"ko", L"한국어"},      {"it", L"Italiano"},     {"nl", L"Nederlands"},       {"pl", L"Polski"},
    {"ar", L"العربية"},    {"hi", L"हिन्दी"},         {"zh-CN", L"中文（简体）"},   {"zh-TW", L"中文（繁體）"},
};

std::span<const TargetLanguage> targetLanguages() { return kTargetLanguages; }

bool sameLanguage(std::string_view a, std::string_view b) {
    const std::string na = normalizeLanguage(a), nb = normalizeLanguage(b);
    if (na.empty() || nb.empty()) return false;
    if (na == nb) return true;
    return (na == "zh" && nb.rfind("zh", 0) == 0) || (nb == "zh" && na.rfind("zh", 0) == 0);
}

const std::vector<std::string>* ownTranslation(const Lyrics& l, const std::string& target) {
    for (const auto& [lang, lines] : l.translations)
        if (sameLanguage(lang, target) && lines.size() == l.lines.size()) return &lines;
    return nullptr;
}

bool translatable(std::string_view line) {
    const std::wstring w = toWide(trim(line));
    if (w.empty()) return false;
#if defined(_WIN32)
    std::vector<WORD> types(w.size());
    if (!GetStringTypeW(CT_CTYPE1, w.c_str(), static_cast<int>(w.size()), types.data())) return true;
    return std::any_of(types.begin(), types.end(), [](WORD t) { return (t & C1_ALPHA) != 0; });
#elif defined(ST_NATIVE_MAC)
    const CFCharacterSetRef alphaSet = CFCharacterSetGetPredefined(kCFCharacterSetLetter);
    return std::any_of(w.begin(), w.end(), [alphaSet](wchar_t c) {
        return CFCharacterSetIsLongCharacterMember(alphaSet, static_cast<UTF32Char>(c));
    });
#else
    return std::any_of(w.begin(), w.end(), [](wchar_t c) { return g_unichar_isalpha(static_cast<gunichar>(c)) != 0; });
#endif
}

std::optional<std::pair<std::string, std::string>> parseGoogle(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_array() || j.empty() || !j[0].is_array()) return std::nullopt;
    std::string text;
    for (const auto& seg : j[0])
        if (seg.is_array() && !seg.empty() && seg[0].is_string()) text += seg[0].get<std::string>();
    const std::string lang = j.size() > 2 && j[2].is_string() ? j[2].get<std::string>() : std::string();
    return std::pair{std::move(text), lang};
}

std::vector<std::pair<size_t, size_t>> chunkLines(const std::vector<std::string>& texts, size_t maxBytes) {
    std::vector<std::pair<size_t, size_t>> out;
    size_t begin = 0, bytes = 0;
    for (size_t i = 0; i < texts.size(); ++i) {
        const size_t add = texts[i].size() + (i > begin ? 1 : 0);
        if (i > begin && bytes + add > maxBytes) {
            out.push_back({begin, i});
            begin = i;
            bytes = texts[i].size();
        } else {
            bytes += add;
        }
    }
    if (begin < texts.size()) out.push_back({begin, texts.size()});
    return out;
}

std::string detectLanguage(const Lyrics& l) {
    if (!l.language.empty()) return l.language;
    std::string text;
    for (const auto& line : l.lines) {
        if (!translatable(line.text)) continue;
        if (text.size() + line.text.size() > 6000) break;   // plenty for a confident answer
        text += line.text;
        text += '\n';
    }
    return elsDetect(toWide(text));
}

// ---- Google ----------------------------------------------------------------------------------------------------

GoogleTranslator::GoogleTranslator(Transport transport) : transport_(transport ? std::move(transport) : googleRequest) {}

bool GoogleTranslator::translateRange(const std::vector<std::string>& texts, size_t begin, size_t end,
                                      const std::string& target, const YoutubeExplode::CancellationToken& ct, Result& out) {
    std::string joined;
    for (size_t i = begin; i < end; ++i) {
        if (i > begin) joined += '\n';
        joined += texts[i];
    }
    const auto parsed = parseGoogle(transport_(joined, target, ct));
    if (!parsed) return false;
    if (out.sourceLanguage.empty()) out.sourceLanguage = parsed->second;
    auto parts = splitNewlines(parsed->first);
    if (parts.size() == end - begin) {
        for (size_t i = begin; i < end; ++i) out.lines[i] = std::move(parts[i - begin]);
        return true;
    }
    if (end - begin == 1) {   // one line came back as several: keep it as one
        std::string merged;
        for (const auto& p : parts) {
            if (p.empty()) continue;
            if (!merged.empty()) merged += ' ';
            merged += p;
        }
        out.lines[begin] = std::move(merged);
        return true;
    }
    const size_t mid = begin + (end - begin) / 2;
    return translateRange(texts, begin, mid, target, ct, out) && translateRange(texts, mid, end, target, ct, out);
}

std::optional<Translator::Result> GoogleTranslator::translate(const std::vector<std::string>& texts, const std::string& target,
                                                              const YoutubeExplode::CancellationToken& ct) {
    Result out;
    out.lines.resize(texts.size());
    if (texts.empty()) return out;
    // Lines carry no newlines of their own: those separate them in the request.
    std::vector<std::string> clean;
    clean.reserve(texts.size());
    for (const auto& t : texts) {
        std::string s = t;
        std::replace(s.begin(), s.end(), '\n', ' ');
        std::replace(s.begin(), s.end(), '\r', ' ');
        clean.push_back(std::move(s));
    }
    try {
        for (const auto& [b, e] : chunkLines(clean, kMaxChunkBytes))
            if (!translateRange(clean, b, e, target, ct, out)) return std::nullopt;
    } catch (const std::exception& e) {
        ST_LOG_WARN("lyrics", "translation failed: {}", e.what());
        return std::nullopt;
    }
    return out;
}

// ---- Translating lyrics ----------------------------------------------------------------------------------------

std::optional<Translation> cachedTranslation(const Lyrics& l, const std::string& cacheKey, const std::string& target) {
    const fs::path p = cachePath(cacheKey, target);
    if (p.empty()) return std::nullopt;
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    const std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const json j = json::parse(data, nullptr, false);
    if (!j.is_object() || j.value("v", 0) != kCacheVersion || j.value("fp", std::string()) != fingerprint(l) ||
        j.value("n", size_t{0}) != l.lines.size())
        return std::nullopt;
    Translation t;
    t.target = target;
    t.sourceLanguage = j.value("src", std::string());
    t.provider = j.value("provider", std::string());
    t.sameLanguage = j.value("same", false);
    if (auto it = j.find("lines"); it != j.end() && it->is_array())
        for (const auto& x : *it) t.lines.push_back(x.is_string() ? x.get<std::string>() : std::string());
    if (!t.sameLanguage && t.lines.size() != l.lines.size()) return std::nullopt;
    return t;
}

std::optional<Translation> translate(const Lyrics& l, const std::string& cacheKey, const std::string& target,
                                     Translator& translator, const YoutubeExplode::CancellationToken& ct) {
    Translation t;
    t.target = target;
    t.sourceLanguage = l.language;
    // The source's own word on the language and its own translation need no request (nor a cache entry: the lyrics
    // cache keeps them).
    if (!l.language.empty() && sameLanguage(l.language, target)) {
        t.sameLanguage = true;
        return t;
    }
    if (const auto* own = ownTranslation(l, target)) {
        t.provider = l.source;
        t.lines = *own;
        for (size_t i = 0; i < t.lines.size(); ++i)
            if (!translatable(l.lines[i].text) || sameText(t.lines[i], l.lines[i].text)) t.lines[i].clear();
        return t;
    }
    if (auto cached = cachedTranslation(l, cacheKey, target)) return cached;

    std::vector<size_t> index;
    std::vector<std::string> texts;
    for (size_t i = 0; i < l.lines.size(); ++i) {
        if (!translatable(l.lines[i].text)) continue;
        index.push_back(i);
        texts.emplace_back(trim(l.lines[i].text));
    }
    t.lines.assign(l.lines.size(), {});
    if (texts.empty()) return t;
    auto r = translator.translate(texts, target, ct);
    if (!r || r->lines.size() != texts.size()) return std::nullopt;
    t.provider = translator.name();
    if (!r->sourceLanguage.empty()) t.sourceLanguage = r->sourceLanguage;
    if (sameLanguage(t.sourceLanguage, target)) {
        t.sameLanguage = true;
        t.lines.clear();
    } else {
        for (size_t k = 0; k < texts.size(); ++k)
            if (!r->lines[k].empty() && !sameText(r->lines[k], texts[k])) t.lines[index[k]] = std::move(r->lines[k]);
    }
    writeCache(cachePath(cacheKey, target), l, t);
    return t;
}

} // namespace st::lyrics
