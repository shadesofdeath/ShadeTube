#include "core/I18n.h"

#include "core/Log.h"
#include "core/Resources.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(ST_NATIVE_MAC)
#include <CoreFoundation/CoreFoundation.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#else
#include <glib.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#endif

#include <nlohmann/json.hpp>

#include <array>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace st {
void setCaseLocale(const wchar_t* localeName);   // core/Utf.cpp (toUpperTr / toLowerTr)
}

namespace st::i18n {

namespace {

constexpr Language kLanguages[] = {
    {"tr", L"Türkçe", L"tr-TR"},
    {"en", L"English", L"en-US"},
    {"de", L"Deutsch", L"de-DE"},
    {"es", L"Español", L"es-ES"},
    {"fr", L"Français", L"fr-FR"},
    {"pt", L"Português (Brasil)", L"pt-BR"},
    {"ru", L"Русский", L"ru-RU"},
    {"uk", L"Українська", L"uk-UA"},
    {"id", L"Bahasa Indonesia", L"id-ID"},
    {"ja", L"日本語", L"ja-JP"},
    {"ko", L"한국어", L"ko-KR"},
    {"zh", L"简体中文", L"zh-CN"},
};

// CLDR plural categories used by the shipped languages (integers only).
enum Cat { One, Few, Many, Other, kCats };

Cat category(std::string_view code, long long n) {
    const long long a = n < 0 ? -n : n;
    if (code == "ru" || code == "uk") {
        const long long m10 = a % 10, m100 = a % 100;
        if (m10 == 1 && m100 != 11) return One;
        if (m10 >= 2 && m10 <= 4 && !(m100 >= 12 && m100 <= 14)) return Few;
        return Many;
    }
    if (code == "fr" || code == "pt") return a <= 1 ? One : Other;
    if (code == "ja" || code == "ko" || code == "zh" || code == "id" || code == "tr") return Other;
    return a == 1 ? One : Other;   // en, de, es
}

struct Hash {
    using is_transparent = void;
    size_t operator()(std::wstring_view s) const noexcept { return std::hash<std::wstring_view>{}(s); }
};

struct Entry {
    std::array<std::wstring, kCats> forms;   // missing forms are filled with "other"
};

const Language* g_lang = &kLanguages[0];
// Built once by init() before any window exists, never modified afterwards: lookups need no lock.
std::unordered_map<std::wstring, Entry, Hash, std::equal_to<>> g_table;

std::mutex g_missingMutex;
std::unordered_set<std::wstring, Hash, std::equal_to<>> g_missing;

const Entry* find(std::wstring_view key) {
    if (isSource()) return nullptr;
    if (auto it = g_table.find(key); it != g_table.end()) return &it->second;
    std::lock_guard lock(g_missingMutex);
    if (g_missing.emplace(key).second) ST_LOG_WARN("i18n", "missing {} text: \"{}\"", g_lang->code, toUtf8(key));
    return nullptr;
}

const Language* byCode(std::string_view code) {
    for (const auto& l : kLanguages)
        if (code == l.code) return &l;
    return nullptr;
}

#ifdef _WIN32
// Windows' display language ("pt-PT" -> "pt"), else English for everyone else.
const Language* fromWindows() {
    ULONG count = 0, size = 0;
    if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, nullptr, &size) && size > 0) {
        std::wstring buf(size, L'\0');
        if (GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &count, buf.data(), &size)) {
            for (const wchar_t* p = buf.c_str(); *p; p += wcslen(p) + 1) {
                std::string code;
                for (const wchar_t* c = p; *c && *c != L'-'; ++c) code += static_cast<char>(std::tolower(static_cast<int>(*c & 0x7F)));
                if (const Language* l = byCode(code)) return l;
            }
        }
    }
    return byCode("en");
}

std::wstring localeString(LCTYPE type) {
    wchar_t buf[128];
    const int n = GetLocaleInfoEx(localeName(), type, buf, 128);
    return n > 1 ? std::wstring(buf, static_cast<size_t>(n - 1)) : std::wstring();
}
#elif defined(ST_NATIVE_MAC)
const Language* fromWindows() {
    if (CFArrayRef langs = CFLocaleCopyPreferredLanguages()) {
        const CFIndex count = CFArrayGetCount(langs);
        for (CFIndex i = 0; i < count; ++i) {
            auto s = static_cast<CFStringRef>(CFArrayGetValueAtIndex(langs, i));
            char buf[64]{};
            if (s && CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8)) {
                std::string code;
                for (const char* c = buf; *c && *c != '_' && *c != '.' && *c != '@' && *c != '-'; ++c)
                    code += static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));
                if (const Language* l = byCode(code)) {
                    CFRelease(langs);
                    return l;
                }
            }
        }
        CFRelease(langs);
    }
    return byCode("en");
}
#else
// The session's language (GLib reads $LANGUAGE, $LC_ALL, $LC_MESSAGES, $LANG: "pt_BR.UTF-8" -> "pt"), else English.
const Language* fromWindows() {
    for (const char* const* names = g_get_language_names(); names && *names; ++names) {
        std::string code;
        for (const char* c = *names; *c && *c != '_' && *c != '.' && *c != '@' && *c != '-'; ++c)
            code += static_cast<char>(std::tolower(static_cast<unsigned char>(*c)));
        if (code == "c" || code == "posix") continue;
        if (const Language* l = byCode(code)) return l;
    }
    return byCode("en");
}
#endif

#ifndef _WIN32
// Locale data exactly as Windows gives it for our UI locales (checked with `coreport_test locale` on Windows; month
// abbreviations without their trailing dot). Linux
// systems often have only C.UTF-8 / en_US installed, so the data travels with the app instead of coming from glibc.
struct LocaleData {
    const char* code;
    const wchar_t* monthAbbrev[12];
    const wchar_t* month[12];
    const wchar_t* weekday[7];   // Sunday first
    const wchar_t* thousand;
    wchar_t decimal;
};

constexpr LocaleData kLocaleData[] = {
    {"tr",
     {L"Oca", L"Şub", L"Mar", L"Nis", L"May", L"Haz", L"Tem", L"Ağu", L"Eyl", L"Eki", L"Kas", L"Ara"},
     {L"Ocak", L"Şubat", L"Mart", L"Nisan", L"Mayıs", L"Haziran", L"Temmuz", L"Ağustos", L"Eylül", L"Ekim", L"Kasım", L"Aralık"},
     {L"Pazar", L"Pazartesi", L"Salı", L"Çarşamba", L"Perşembe", L"Cuma", L"Cumartesi"},
     L".", L','},
    {"en",
     {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"},
     {L"January", L"February", L"March", L"April", L"May", L"June", L"July", L"August", L"September", L"October",
      L"November", L"December"},
     {L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"},
     L",", L'.'},
    {"de",
     {L"Jan", L"Feb", L"Mrz", L"Apr", L"Mai", L"Jun", L"Jul", L"Aug", L"Sep", L"Okt", L"Nov", L"Dez"},
     {L"Januar", L"Februar", L"März", L"April", L"Mai", L"Juni", L"Juli", L"August", L"September", L"Oktober",
      L"November", L"Dezember"},
     {L"Sonntag", L"Montag", L"Dienstag", L"Mittwoch", L"Donnerstag", L"Freitag", L"Samstag"},
     L".", L','},
    {"es",
     {L"ene", L"feb", L"mar", L"abr", L"may", L"jun", L"jul", L"ago", L"sep", L"oct", L"nov", L"dic"},
     {L"enero", L"febrero", L"marzo", L"abril", L"mayo", L"junio", L"julio", L"agosto", L"septiembre", L"octubre",
      L"noviembre", L"diciembre"},
     {L"domingo", L"lunes", L"martes", L"miércoles", L"jueves", L"viernes", L"sábado"},
     L".", L','},
    {"fr",
     {L"janv", L"févr", L"mars", L"avr", L"mai", L"juin", L"juil", L"août", L"sept", L"oct", L"nov", L"déc"},
     {L"janvier", L"février", L"mars", L"avril", L"mai", L"juin", L"juillet", L"août", L"septembre", L"octobre",
      L"novembre", L"décembre"},
     {L"dimanche", L"lundi", L"mardi", L"mercredi", L"jeudi", L"vendredi", L"samedi"},
     L" ", L','},
    {"pt",
     {L"jan", L"fev", L"mar", L"abr", L"mai", L"jun", L"jul", L"ago", L"set", L"out", L"nov", L"dez"},
     {L"janeiro", L"fevereiro", L"março", L"abril", L"maio", L"junho", L"julho", L"agosto", L"setembro", L"outubro",
      L"novembro", L"dezembro"},
     {L"domingo", L"segunda-feira", L"terça-feira", L"quarta-feira", L"quinta-feira", L"sexta-feira", L"sábado"},
     L".", L','},
    {"ru",
     {L"янв", L"фев", L"мар", L"апр", L"май", L"июн", L"июл", L"авг", L"сен", L"окт", L"ноя", L"дек"},
     {L"Январь", L"Февраль", L"Март", L"Апрель", L"Май", L"Июнь", L"Июль", L"Август", L"Сентябрь", L"Октябрь",
      L"Ноябрь", L"Декабрь"},
     {L"воскресенье", L"понедельник", L"вторник", L"среда", L"четверг", L"пятница", L"суббота"},
     L" ", L','},
    {"uk",
     {L"Січ", L"Лют", L"Бер", L"Кві", L"Тра", L"Чер", L"Лип", L"Сер", L"Вер", L"Жов", L"Лис", L"Гру"},
     {L"січень", L"лютий", L"березень", L"квітень", L"травень", L"червень", L"липень", L"серпень", L"вересень",
      L"жовтень", L"листопад", L"грудень"},
     {L"неділя", L"понеділок", L"вівторок", L"середа", L"четвер", L"п'ятниця", L"субота"},
     L" ", L','},
    {"id",
     {L"Jan", L"Feb", L"Mar", L"Apr", L"Mei", L"Jun", L"Jul", L"Agu", L"Sep", L"Okt", L"Nov", L"Des"},
     {L"Januari", L"Februari", L"Maret", L"April", L"Mei", L"Juni", L"Juli", L"Agustus", L"September", L"Oktober",
      L"November", L"Desember"},
     {L"Minggu", L"Senin", L"Selasa", L"Rabu", L"Kamis", L"Jumat", L"Sabtu"},
     L".", L','},
    {"ja",
     {L"1", L"2", L"3", L"4", L"5", L"6", L"7", L"8", L"9", L"10", L"11", L"12"},
     {L"1月", L"2月", L"3月", L"4月", L"5月", L"6月", L"7月", L"8月", L"9月", L"10月", L"11月", L"12月"},
     {L"日曜日", L"月曜日", L"火曜日", L"水曜日", L"木曜日", L"金曜日", L"土曜日"},
     L",", L'.'},
    {"ko",
     {L"1", L"2", L"3", L"4", L"5", L"6", L"7", L"8", L"9", L"10", L"11", L"12"},
     {L"1월", L"2월", L"3월", L"4월", L"5월", L"6월", L"7월", L"8월", L"9월", L"10월", L"11월", L"12월"},
     {L"일요일", L"월요일", L"화요일", L"수요일", L"목요일", L"금요일", L"토요일"},
     L",", L'.'},
    {"zh",
     {L"1月", L"2月", L"3月", L"4月", L"5月", L"6月", L"7月", L"8月", L"9月", L"10月", L"11月", L"12月"},
     {L"一月", L"二月", L"三月", L"四月", L"五月", L"六月", L"七月", L"八月", L"九月", L"十月", L"十一月", L"十二月"},
     {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"},
     L",", L'.'},
};

const LocaleData& localeData() {
    for (const auto& d : kLocaleData)
        if (std::string_view(d.code) == g_lang->code) return d;
    return kLocaleData[0];
}

// Dates: Windows' data for the same locales (`coreport_test locale` on Windows, the "dates" line of each language).
struct DateData {
    const char* code;
    const wchar_t* dayAbbrev[7];        // Sunday first
    const wchar_t* monthGenitive[12];   // MMMM next to a day ("d MMMM": "сентября"); = the month name elsewhere
    const wchar_t* monthDay;            // LOCALE_SMONTHDAY
    const wchar_t* longDate;            // LOCALE_SLONGDATE
};

#include "I18nDates.inc"

const DateData& dateData() {
    for (const auto& d : kDateData)
        if (std::string_view(d.code) == g_lang->code) return d;
    return kDateData[0];
}

// Days since 1970-01-01 of a proleptic Gregorian date (H. Hinnant's days_from_civil).
int64_t civilDays(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

int daysInMonth(int y, int m) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : kDays[m - 1];
}

std::wstring padded(int n, int width) {
    std::wstring s = std::to_wstring(n);
    while (static_cast<int>(s.size()) < width) s.insert(s.begin(), L'0');
    return s;
}

// GetDateFormatEx's picture language: d dd ddd dddd, M MM MMM MMMM, y yy yyyy, 'text' ('' = a quote); g / gg (the
// era) is dropped; anything else is copied.
std::wstring formatPicture(std::wstring_view pic, int y, int m, int d) {
    const auto& L = localeData();
    const auto& D = dateData();
    const int weekday = static_cast<int>(((civilDays(y, static_cast<unsigned>(m), static_cast<unsigned>(d)) % 7) + 11) % 7);   // 0 = Sunday
    bool hasDay = false;   // a day number in the picture: MMMM takes the genitive form
    for (size_t i = 0; i < pic.size();) {
        if (pic[i] == L'\'') {
            for (++i; i < pic.size() && pic[i] != L'\''; ++i) {
            }
            ++i;
            continue;
        }
        size_t n = 1;
        while (i + n < pic.size() && pic[i + n] == pic[i]) ++n;
        if (pic[i] == L'd' && n <= 2) hasDay = true;
        i += n;
    }
    std::wstring out;
    for (size_t i = 0; i < pic.size();) {
        const wchar_t c = pic[i];
        if (c == L'\'') {
            ++i;
            while (i < pic.size()) {
                if (pic[i] == L'\'') {
                    if (i + 1 < pic.size() && pic[i + 1] == L'\'') {
                        out += L'\'';
                        i += 2;
                        continue;
                    }
                    ++i;
                    break;
                }
                out += pic[i++];
            }
            continue;
        }
        size_t n = 1;
        while (i + n < pic.size() && pic[i + n] == c) ++n;
        switch (c) {
        case L'd':
            out += n == 1 ? std::to_wstring(d)
                   : n == 2 ? padded(d, 2)
                   : n == 3 ? std::wstring(D.dayAbbrev[weekday])
                            : std::wstring(L.weekday[weekday]);
            break;
        case L'M':
            out += n == 1 ? std::to_wstring(m)
                   : n == 2 ? padded(m, 2)
                   : n == 3 ? std::wstring(L.monthAbbrev[m - 1])
                   : hasDay ? std::wstring(D.monthGenitive[m - 1])
                            : std::wstring(L.month[m - 1]);
            break;
        case L'y': out += n == 1 ? std::to_wstring(y % 100) : n == 2 ? padded(y % 100, 2) : padded(y, 4); break;
        case L'g': break;
        default: out.append(n, c);
        }
        i += n;
    }
    return out;
}
#endif

} // namespace

std::span<const Language> languages() { return kLanguages; }
const Language& current() { return *g_lang; }
bool isSource() { return g_lang == &kLanguages[0]; }

const Language& resolve(std::string_view code) {
    const Language* l = code.empty() ? fromWindows() : byCode(code);
    return l ? *l : kLanguages[0];
}

void init(std::string_view code) {
    g_table.clear();   // the app calls this once; a test switching languages gets only the new language's texts
    {
        std::lock_guard lock(g_missingMutex);
        g_missing.clear();
    }
    g_lang = &resolve(code);
    setCaseLocale(g_lang->locale);
    if (isSource()) return;
    const std::wstring file = toWide(g_lang->code) + L".json";
    // Dev / translators: SHADETUBE_I18N_DIR=<folder with <code>.json> is read instead of the embedded copy, so a
    // translation can be checked in the app without rebuilding.
    std::string disk;
#ifdef _WIN32
    wchar_t dir[MAX_PATH];
    if (const DWORD n = GetEnvironmentVariableW(L"SHADETUBE_I18N_DIR", dir, MAX_PATH); n > 0 && n < MAX_PATH) {
        if (FILE* f = _wfopen((std::wstring(dir) + L"\\" + file).c_str(), L"rb")) {
#else
    if (const char* dir = std::getenv("SHADETUBE_I18N_DIR"); dir && *dir) {
        if (FILE* f = std::fopen((std::string(dir) + "/" + toUtf8(file)).c_str(), "rb")) {
#endif
            char buf[65536];
            for (size_t got; (got = fread(buf, 1, sizeof buf, f)) > 0;) disk.append(buf, got);
            fclose(f);
            ST_LOG_INFO("i18n", "{} read from SHADETUBE_I18N_DIR", toUtf8(file));
        }
    }
    const std::string_view raw = disk.empty() ? res::load(L"i18n/" + file) : std::string_view(disk);
    const auto j = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    if (!j.is_object()) {
        ST_LOG_ERROR("i18n", "i18n/{}.json missing or invalid: the UI stays Turkish", g_lang->code);
        return;
    }
    static constexpr const char* kCatNames[kCats] = {"one", "few", "many", "other"};
    for (const auto& [key, value] : j.items()) {
        Entry e;
        if (value.is_string()) {
            e.forms[Other] = toWide(value.get<std::string>());
        } else if (value.is_object()) {
            for (int c = 0; c < kCats; ++c)
                if (auto it = value.find(kCatNames[c]); it != value.end() && it->is_string())
                    e.forms[c] = toWide(it->get<std::string>());
        }
        // "other" is the fallback form; a file that only gives ru/uk's one/few/many still works.
        if (e.forms[Other].empty()) e.forms[Other] = !e.forms[Many].empty() ? e.forms[Many] : !e.forms[Few].empty() ? e.forms[Few] : e.forms[One];
        if (e.forms[Other].empty()) continue;
        for (auto& f : e.forms)
            if (f.empty()) f = e.forms[Other];
        g_table.emplace(toWide(key), std::move(e));
    }
    ST_LOG_INFO("i18n", "UI language {} ({} texts)", g_lang->code, g_table.size());
}

const wchar_t* tr(const wchar_t* turkish) {
    const Entry* e = find(turkish);
    return e ? e->forms[Other].c_str() : turkish;
}

std::wstring tr(const std::wstring& turkish) {
    const Entry* e = find(turkish);
    return e ? e->forms[Other] : turkish;
}

std::wstring format(std::wstring_view pattern, std::initializer_list<std::wstring_view> args) {
    std::wstring out;
    out.reserve(pattern.size() + 16);
    auto arg = args.begin();
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == L'{' && i + 1 < pattern.size() && pattern[i + 1] == L'}' && arg != args.end()) {
            out += *arg++;
            ++i;
        } else {
            out += pattern[i];
        }
    }
    return out;
}

std::wstring format(std::wstring_view pattern, long long n) {
    const std::wstring s = std::to_wstring(n);
    return format(pattern, {s});
}

static std::wstring_view pluralForm(const wchar_t* turkish, long long n) {
    const Entry* e = find(turkish);
    return e ? std::wstring_view(e->forms[category(g_lang->code, n)]) : std::wstring_view(turkish);
}

std::wstring plural(const wchar_t* turkish, long long n) {
    const std::wstring shown = number(n);
    return format(pluralForm(turkish, n), {shown});
}

std::wstring plural(const wchar_t* turkish, long long n, std::initializer_list<std::wstring_view> args) {
    return format(pluralForm(turkish, n), args);
}

std::wstring monthAbbrev(int month) {
    if (month < 1 || month > 12) return {};
#ifdef _WIN32
    std::wstring s = localeString(LOCALE_SABBREVMONTHNAME1 + static_cast<LCTYPE>(month - 1));
#else
    std::wstring s = localeData().monthAbbrev[month - 1];
#endif
    while (!s.empty() && s.back() == L'.') s.pop_back();   // "sept." -> "sept"
    return s;
}

std::wstring monthName(int month) {
    if (month < 1 || month > 12) return {};
#ifdef _WIN32
    return localeString(LOCALE_SMONTHNAME1 + static_cast<LCTYPE>(month - 1));
#else
    return localeData().month[month - 1];
#endif
}

std::wstring weekdayName(int weekday) {
    if (weekday < 0 || weekday > 6) return {};
#ifdef _WIN32
    // LOCALE_SDAYNAME1 is Monday ... LOCALE_SDAYNAME7 Sunday.
    return localeString(LOCALE_SDAYNAME1 + static_cast<LCTYPE>(weekday == 0 ? 6 : weekday - 1));
#else
    return localeData().weekday[weekday];
#endif
}

std::wstring number(int64_t n) {
#ifdef _WIN32
    std::wstring sep = localeString(LOCALE_STHOUSAND);
#else
    std::wstring sep = localeData().thousand;
#endif
    if (sep.empty()) sep = L".";
    const std::wstring digits = std::to_wstring(n < 0 ? -n : n);
    std::wstring out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out += sep;
        out += digits[i];
    }
    return n < 0 ? L"-" + out : out;
}

wchar_t decimalSeparator() {
#ifdef _WIN32
    const std::wstring s = localeString(LOCALE_SDECIMAL);
    return s.empty() ? L',' : s[0];
#else
    return localeData().decimal;
#endif
}

std::wstring dayAbbrev(int weekday) {
    if (weekday < 0 || weekday > 6) return {};
#ifdef _WIN32
    // LOCALE_SABBREVDAYNAME1 is Monday ... LOCALE_SABBREVDAYNAME7 Sunday.
    return localeString(LOCALE_SABBREVDAYNAME1 + static_cast<LCTYPE>(weekday == 0 ? 6 : weekday - 1));
#else
    return dateData().dayAbbrev[weekday];
#endif
}

std::wstring monthDayPattern() {
#ifdef _WIN32
    wchar_t picture[80] = L"d MMMM";
    GetLocaleInfoEx(localeName(), LOCALE_SMONTHDAY, picture, 80);
    return picture;
#else
    return dateData().monthDay;
#endif
}

std::wstring formatDate(std::wstring_view picture, int year, int month, int day) {
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) return {};
#ifdef _WIN32
    SYSTEMTIME t{};
    t.wYear = static_cast<WORD>(year);
    t.wMonth = static_cast<WORD>(month);
    t.wDay = static_cast<WORD>(day);
    const std::wstring pic(picture);
    wchar_t buf[128];
    if (GetDateFormatEx(localeName(), 0, &t, pic.c_str(), buf, 128, nullptr) <= 0) return {};
    return buf;
#else
    if (day > daysInMonth(year, month)) return {};
    return formatPicture(picture, year, month, day);
#endif
}

std::wstring longDate(int year, int month, int day) {
    if (year < 1601 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) return {};
#ifdef _WIN32
    SYSTEMTIME t{};
    t.wYear = static_cast<WORD>(year);
    t.wMonth = static_cast<WORD>(month);
    t.wDay = static_cast<WORD>(day);
    wchar_t buf[128];
    if (GetDateFormatEx(localeName(), DATE_LONGDATE, &t, nullptr, buf, 128, nullptr) <= 0) return {};
    return buf;
#else
    if (day > daysInMonth(year, month)) return {};
    return formatPicture(dateData().longDate, year, month, day);
#endif
}

} // namespace st::i18n
