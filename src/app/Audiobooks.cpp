// Sesli kitaplar: LibriVox through archive.org's search and LibriVox's API, the book model, resume points and the
// audiobooks.json store (see Audiobooks.h).
#include "app/Audiobooks.h"

#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/SafeFile.h"
#include "core/Utf.h"

#include <YoutubeExplode/Exceptions.hpp>

#include <algorithm>
#include <cctype>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace st::app::audiobook {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

namespace {

constexpr size_t kMemCacheMax = 48;
constexpr size_t kMaxHits = 2000;

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

std::string asciiLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool allDigits(std::string_view s) {
    return !s.empty() && s.size() <= 12 && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool httpUrl(std::string_view u) { return u.starts_with("https://") || u.starts_with("http://"); }

// A field that may be a string, a number or (archive.org's multi-valued fields) an array of them: its first value.
std::string str(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) return {};
    const json* v = &*it;
    if (v->is_array()) {
        if (v->empty()) return {};
        v = &v->front();
    }
    if (v->is_string()) return trim(v->get<std::string>());
    if (v->is_number_integer()) return std::to_string(v->get<int64_t>());
    if (v->is_number()) return std::to_string(static_cast<int64_t>(v->get<double>()));
    return {};
}

int64_t num(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end()) return 0;
    const json* v = &*it;
    if (v->is_array()) {
        if (v->empty()) return 0;
        v = &v->front();
    }
    if (v->is_number_integer()) return v->get<int64_t>();
    if (v->is_number()) return static_cast<int64_t>(v->get<double>());
    if (v->is_string()) {
        const std::string s = trim(v->get<std::string>());
        if (!allDigits(s)) return 0;
        return std::stoll(s);
    }
    return 0;
}

json parseJson(std::string_view body) {
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded()) throw AudiobookError("the answer is not JSON");
    return j;
}

// archive.org's item names: letters, digits, '.', '-', '_' (anything else is no identifier of ours).
bool validIdentifier(std::string_view s) {
    return !s.empty() && s.size() <= 120 &&
           std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_'; });
}

// "https://www.archive.org/details/<id>", "https://archive.org/compress/<id>/formats=...": the item.
std::string identifierOf(std::string_view url, std::string_view marker) {
    const size_t at = url.find(marker);
    if (at == std::string_view::npos) return {};
    std::string_view rest = url.substr(at + marker.size());
    rest = rest.substr(0, rest.find_first_of("/?#"));
    return validIdentifier(rest) ? std::string(rest) : std::string();
}

std::string personName(const json& p) {
    if (!p.is_object()) return {};
    std::string first = str(p, "first_name"), last = str(p, "last_name");
    std::string name = trim(first + " " + last);
    return name;
}

// Words for archive.org's query: letters, digits and apostrophes of any script; the query language's own characters
// (+ - && || ! ( ) { } [ ] ^ " ~ * ? : \ /) become spaces, so a title can't change the query.
std::string queryWords(std::string_view words) {
    std::string out;
    bool space = true;
    for (unsigned char c : words) {
        const bool special = std::string_view("+-&|!(){}[]^\"~*?:\\/,;.=<>#%@$`").find(static_cast<char>(c)) != std::string_view::npos;
        if (special || std::isspace(c)) {
            if (!space) out.push_back(' ');
            space = true;
            continue;
        }
        out.push_back(static_cast<char>(c));
        space = false;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    // Lucene's operators as words: lower case, so they are searched for, not obeyed.
    std::string res;
    size_t i = 0;
    while (i < out.size()) {
        const size_t sp = out.find(' ', i);
        std::string w = out.substr(i, sp == std::string::npos ? std::string::npos : sp - i);
        if (w == "AND" || w == "OR" || w == "NOT" || w == "TO") w = asciiLower(w);
        if (!res.empty()) res.push_back(' ');
        res += w;
        if (sp == std::string::npos) break;
        i = sp + 1;
    }
    return res;
}

// A leading article LibriVox leaves out of its titles.
std::string_view withoutArticle(std::string_view title) {
    static constexpr std::string_view kArticles[] = {"the ", "a ", "an ", "der ", "die ", "das ", "le ", "la ", "les ", "el ", "los ", "las ", "il ", "lo "};
    for (auto a : kArticles)
        if (title.size() > a.size() && iequals(title.substr(0, a.size()), a)) return title.substr(a.size());
    return title;
}

constexpr Language kLanguages[] = {
    {"English", "English", "en", {"eng", ""}},
    {"German", "Deutsch", "de", {"deu", "ger"}},
    {"Spanish", "Español", "es", {"spa", ""}},
    {"French", "Français", "fr", {"fre", "fra"}},
    {"Dutch", "Nederlands", "", {"nld", "dut"}},
    {"Portuguese", "Português", "pt", {"por", ""}},
    {"Italian", "Italiano", "", {"ita", ""}},
    {"Russian", "Русский", "ru", {"rus", ""}},
    {"Japanese", "日本語", "ja", {"jpn", ""}},
    {"Greek", "Ελληνικά", "", {"ell", "gre"}},
    {"Polish", "Polski", "", {"pol", ""}},
    {"Chinese", "中文", "zh", {"zho", "chi"}},
    {"Hebrew", "עברית", "", {"heb", ""}},
    {"Latin", "Latina", "", {"lat", ""}},
    {"Finnish", "Suomi", "", {"fin", ""}},
    {"Swedish", "Svenska", "", {"swe", ""}},
    {"Danish", "Dansk", "", {"dan", ""}},
    {"Esperanto", "Esperanto", "", {"epo", ""}},
    {"Ukrainian", "Українська", "uk", {"ukr", ""}},
    {"Bulgarian", "Български", "", {"bul", ""}},
    {"Tagalog", "Tagalog", "", {"tgl", ""}},
    {"Korean", "한국어", "ko", {"kor", ""}},
    {"Arabic", "العربية", "", {"ara", ""}},
    {"Hungarian", "Magyar", "", {"hun", ""}},
    {"Indonesian", "Bahasa Indonesia", "id", {"ind", ""}},
    {"Turkish", "Türkçe", "tr", {"tur", ""}},
    {"Czech", "Čeština", "", {"ces", "cze"}},
    {"Norwegian", "Norsk", "", {"nor", ""}},
};

constexpr std::string_view kGenres[] = {
    "Children's Fiction", "Action & Adventure Fiction", "Detective Fiction", "Science Fiction", "Fantastic Fiction",
    "Horror & Supernatural Fiction", "Romance", "Humorous Fiction", "Short Stories", "Myths, Legends & Fairy Tales",
    "Poetry", "Plays", "History", "Biography & Autobiography", "Philosophy",
};

constexpr std::string_view kSearchFields[] = {"identifier", "title", "creator", "language", "downloads", "runtime", "call_number"};

// The API's list fields (extended=1 for the archive.org item; no sections).
constexpr std::string_view kListFields = "{id,title,language,authors,url_iarchive,url_zip_file,totaltimesecs}";

} // namespace

// ---- Models -----------------------------------------------------------------------------------------------------------

std::string Summary::thumb() const {
    return validIdentifier(identifier) ? "https://archive.org/services/img/" + identifier : std::string();
}

std::string Summary::image() const { return cover.empty() ? thumb() : cover; }

std::vector<std::string> Book::readers() const {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    for (const auto& s : sections)
        for (const auto& r : s.readers)
            if (!r.empty() && seen.insert(r).second) out.push_back(r);
    return out;
}

std::string Book::feedUrl() const { return audiobook::feedUrl(id); }

// ---- Languages --------------------------------------------------------------------------------------------------------

std::span<const Language> languages() { return kLanguages; }

const Language* languageNamed(std::string_view name) {
    for (const auto& l : kLanguages)
        if (iequals(l.name, name)) return &l;
    return nullptr;
}

std::string languageOfCode(std::string_view code) {
    const std::string c = asciiLower(trim(code));
    if (c.empty()) return {};
    for (const auto& l : kLanguages)
        for (auto k : l.codes)
            if (!k.empty() && k == c) return std::string(l.name);
    return {};
}

std::string languageOfUi(std::string_view uiCode) {
    std::string c = asciiLower(std::string(uiCode.substr(0, uiCode.find_first_of("-_"))));
    for (const auto& l : kLanguages)
        if (!l.ui.empty() && l.ui == c) return std::string(l.name);
    return {};
}

std::wstring nativeLanguageName(std::string_view name) {
    if (const auto* l = languageNamed(name)) return toWide(l->native);
    return toWide(name);
}

std::string defaultLanguage(std::string_view uiCode) {
    // archive.org's LibriVox items per language (2026): English ~19 000, German ~850, Spanish ~570, French ~310,
    // Portuguese ~110, Russian ~75, Japanese ~37; Ukrainian 4, Korean 3, Indonesian 1, Turkish none.
    static constexpr std::string_view kEnough[] = {"English", "German", "Spanish", "French", "Portuguese", "Russian", "Japanese"};
    const std::string lang = languageOfUi(uiCode);
    return std::find(std::begin(kEnough), std::end(kEnough), lang) != std::end(kEnough) ? lang : std::string("English");
}

std::vector<Summary> preferLanguage(std::vector<Summary> books, std::string_view language) {
    if (language.empty() || language == kAnyLanguage) return books;
    std::stable_partition(books.begin(), books.end(), [&](const Summary& s) { return iequals(s.language, language); });
    return books;
}

std::vector<Summary> onlyLanguage(const std::vector<Summary>& books, std::string_view language) {
    std::vector<Summary> out;
    for (const auto& b : books)
        if (language.empty() || language == kAnyLanguage || iequals(b.language, language)) out.push_back(b);
    return out;
}

std::vector<std::pair<std::string, int>> languageCounts(const std::vector<Summary>& books, std::string_view first) {
    std::vector<std::pair<std::string, int>> out;
    for (const auto& b : books) {
        if (b.language.empty()) continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const auto& p) { return iequals(p.first, b.language); });
        if (it == out.end()) out.emplace_back(b.language, 1);
        else ++it->second;
    }
    std::stable_sort(out.begin(), out.end(), [&](const auto& a, const auto& b) {
        const bool fa = !first.empty() && iequals(a.first, first), fb = !first.empty() && iequals(b.first, first);
        if (fa != fb) return fa;
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    return out;
}

std::span<const std::string_view> genres() { return kGenres; }

bool isGenre(std::string_view name) { return std::find(std::begin(kGenres), std::end(kGenres), name) != std::end(kGenres); }

std::wstring genreLabel(std::string_view name) {
    if (name == "Children's Fiction") return tr(L"Çocuk kitapları");
    if (name == "Action & Adventure Fiction") return tr(L"Macera");
    if (name == "Detective Fiction") return tr(L"Polisiye");
    if (name == "Science Fiction") return tr(L"Bilimkurgu");
    if (name == "Fantastic Fiction") return tr(L"Fantastik");
    if (name == "Horror & Supernatural Fiction") return tr(L"Korku ve doğaüstü");
    if (name == "Romance") return tr(L"Aşk");
    if (name == "Humorous Fiction") return tr(L"Mizah");
    if (name == "Short Stories") return tr(L"Öyküler");
    if (name == "Myths, Legends & Fairy Tales") return tr(L"Masallar ve efsaneler");
    if (name == "Poetry") return tr(L"Şiir");
    if (name == "Plays") return tr(L"Tiyatro");
    if (name == "History") return tr(L"Tarih");
    if (name == "Biography & Autobiography") return tr(L"Biyografi");
    if (name == "Philosophy") return tr(L"Felsefe");
    return toWide(name);
}

// ---- Requests ---------------------------------------------------------------------------------------------------------

std::string searchUrl(const std::string& base, std::string_view words, std::string_view language, Order order, int rows, int page) {
    std::string q = "collection:librivoxaudio";
    if (const std::string w = queryWords(words); !w.empty()) q += std::format(" AND (title:({0}) OR creator:({0}))", w);
    if (const auto* l = languageNamed(language)) {
        std::string codes;
        for (auto c : l->codes)
            if (!c.empty()) codes += (codes.empty() ? "" : " OR ") + std::string(c);
        q += " AND language:(" + codes + ")";
    }
    // The newest books: only those whose cover is up. A book's item gets its cover JPEG some days after it is published;
    // until then archive.org's tile is a waveform or its logo, which would fill "Yeni eklenenler" with placeholders.
    if (order == Order::Recent) q += " AND format:JPEG";
    std::string url = base + "/advancedsearch.php?q=" + http::urlEncode(q);
    for (auto f : kSearchFields) url += "&fl%5B%5D=" + std::string(f);
    url += std::string("&sort%5B%5D=") + (order == Order::Popular ? "downloads%20desc" : "publicdate%20desc");
    url += std::format("&rows={}&page={}&output=json", std::clamp(rows, 1, 200), std::max(1, page));
    return url;
}

std::string bookUrl(const std::string& base, std::string_view id) {
    return base + "/api/feed/audiobooks/?id=" + http::urlEncode(id) + "&extended=1&format=json";
}

namespace {
std::string listQuery(const std::string& base, const std::string& filter, int limit, int offset) {
    return std::format("{}/api/feed/audiobooks/?{}&limit={}&offset={}&extended=1&format=json&fields={}", base, filter,
                       std::clamp(limit, 1, 500), std::max(0, offset), http::urlEncode(kListFields));
}
} // namespace

std::string genreUrl(const std::string& base, std::string_view genre, int limit, int offset) {
    return listQuery(base, "genre=" + http::urlEncode(genre), limit, offset);
}

std::string titleUrl(const std::string& base, std::string_view titleStart, int limit) {
    return listQuery(base, "title=" + http::urlEncode("^" + std::string(withoutArticle(trim(titleStart)))), limit, 0);
}

std::string authorUrl(const std::string& base, std::string_view lastName, int limit) {
    return listQuery(base, "author=" + http::urlEncode(trim(lastName)), limit, 0);
}

// ---- Parsing ----------------------------------------------------------------------------------------------------------

std::vector<Summary> parseSearch(std::string_view body, int64_t* found) {
    const json j = parseJson(body);
    const auto r = j.find("response");
    if (r == j.end() || !r->is_object()) throw AudiobookError("not an archive.org search answer");
    if (found) *found = num(*r, "numFound");
    std::vector<Summary> out;
    const auto docs = r->find("docs");
    if (docs == r->end() || !docs->is_array()) return out;
    std::unordered_set<std::string> seen;
    for (const auto& d : *docs) {
        if (!d.is_object()) continue;
        Summary s;
        s.id = str(d, "call_number");
        s.title = str(d, "title");
        if (!allDigits(s.id) || s.title.empty() || !seen.insert(s.id).second) continue;   // no LibriVox book
        s.identifier = str(d, "identifier");
        if (!validIdentifier(s.identifier)) s.identifier.clear();
        s.author = str(d, "creator");
        s.language = languageOfCode(str(d, "language"));
        s.downloads = std::max<int64_t>(0, num(d, "downloads"));
        s.totalMs = podcast::parseDurationMs(str(d, "runtime"));
        out.push_back(std::move(s));
    }
    return out;
}

namespace {

Summary summaryOfApi(const json& b) {
    Summary s;
    s.id = str(b, "id");
    s.title = str(b, "title");
    s.language = str(b, "language");
    if (const auto a = b.find("authors"); a != b.end() && a->is_array())
        for (const auto& p : *a)
            if (std::string n = personName(p); !n.empty()) {
                s.author = std::move(n);
                break;
            }
    s.identifier = identifierOf(str(b, "url_iarchive"), "/details/");
    if (s.identifier.empty()) s.identifier = identifierOf(str(b, "url_zip_file"), "/compress/");
    s.totalMs = std::max<int64_t>(0, num(b, "totaltimesecs")) * 1000;
    return s;
}

} // namespace

std::vector<Summary> parseBooks(std::string_view body) {
    if (trim(body).empty()) return {};
    const json j = parseJson(body);
    std::vector<Summary> out;
    const auto books = j.find("books");
    if (books == j.end() || !books->is_array()) {
        if (j.contains("error")) return out;   // {"error":"Audiobooks could not be found"}
        throw AudiobookError("not a LibriVox answer");
    }
    std::unordered_set<std::string> seen;
    for (const auto& b : *books) {
        if (!b.is_object()) continue;
        Summary s = summaryOfApi(b);
        if (!allDigits(s.id) || s.title.empty() || !seen.insert(s.id).second) continue;
        out.push_back(std::move(s));
    }
    return out;
}

Book parseBook(std::string_view body) {
    const json j = parseJson(body);
    const auto books = j.find("books");
    if (books == j.end() || !books->is_array() || books->empty() || !books->front().is_object())
        throw AudiobookError("LibriVox has no such book");
    const json& b = books->front();
    Book book;
    static_cast<Summary&>(book) = summaryOfApi(b);
    if (!allDigits(book.id) || book.title.empty()) throw AudiobookError("LibriVox has no such book");
    book.description = podcast::htmlToText(str(b, "description"));
    if (const auto a = b.find("authors"); a != b.end() && a->is_array())
        for (const auto& p : *a)
            if (std::string n = personName(p); !n.empty()) book.authors.push_back(std::move(n));
    if (const auto t = b.find("translators"); t != b.end() && t->is_array())
        for (const auto& p : *t)
            if (std::string n = personName(p); !n.empty()) book.translators.push_back(std::move(n));
    if (const auto g = b.find("genres"); g != b.end() && g->is_array())
        for (const auto& x : *g)
            if (x.is_object())
                if (std::string n = str(x, "name"); !n.empty()) book.genres.push_back(std::move(n));
    book.year = str(b, "copyright_year");
    if (!allDigits(book.year) || std::stoll(book.year) <= 0) book.year.clear();   // "0": unknown (collections)
    book.librivoxUrl = str(b, "url_librivox");
    if (!httpUrl(book.librivoxUrl)) book.librivoxUrl.clear();
    book.textUrl = str(b, "url_text_source");
    if (!httpUrl(book.textUrl)) book.textUrl.clear();
    if (const auto secs = b.find("sections"); secs != b.end() && secs->is_array()) {
        for (const auto& x : *secs) {
            if (!x.is_object()) continue;
            Section s;
            s.number = static_cast<int>(std::clamp<int64_t>(num(x, "section_number"), 0, 100000));
            s.title = str(x, "title");
            s.url = str(x, "listen_url");
            if (!httpUrl(s.url)) continue;   // not recorded / not uploaded yet
            s.durationMs = std::max<int64_t>(0, num(x, "playtime")) * 1000;
            if (const auto rs = x.find("readers"); rs != x.end() && rs->is_array())
                for (const auto& r : *rs)
                    if (r.is_object())
                        if (std::string n = str(r, "display_name"); !n.empty()) s.readers.push_back(std::move(n));
            if (s.title.empty()) s.title = std::format("{}", s.number);
            book.sections.push_back(std::move(s));
        }
        std::stable_sort(book.sections.begin(), book.sections.end(), [](const Section& a, const Section& c) { return a.number < c.number; });
    }
    if (book.totalMs <= 0)
        for (const auto& s : book.sections) book.totalMs += s.durationMs;
    return book;
}

std::string parseCover(std::string_view rss) {
    try {
        const auto doc = podcast::parseXml(rss);
        const auto* root = doc.child("rss");
        const auto* channel = root ? root->child("channel") : nullptr;
        if (!channel) return {};
        std::string url;
        if (const auto* img = channel->child("itunes:image")) url = trim(img->attr("href"));
        if (url.empty())
            if (const auto* img = channel->child("image")) url = img->childText("url");
        return httpUrl(url) ? url : std::string();
    } catch (const podcast::PodcastError&) {
        return {};
    }
}

std::string fullTitle(std::string_view apiTitle, std::string_view archiveTitle) {
    const std::string api = trim(apiTitle), archive = trim(archiveTitle);
    if (archive.empty() || api.empty()) return api.empty() ? archive : api;
    const size_t sp = archive.find(' ');
    if (sp == std::string::npos || sp > 4) return api;   // a short first word (an article) only
    return iequals(std::string_view(archive).substr(sp + 1), api) ? archive : api;
}

json toJson(const Summary& s) {
    json j = {{"id", s.id}, {"title", s.title}};
    if (!s.author.empty()) j["author"] = s.author;
    if (!s.language.empty()) j["language"] = s.language;
    if (!s.identifier.empty()) j["identifier"] = s.identifier;
    if (!s.cover.empty()) j["cover"] = s.cover;
    if (s.totalMs > 0) j["totalMs"] = s.totalMs;
    if (s.downloads > 0) j["downloads"] = s.downloads;
    return j;
}

Summary summaryFromJson(const json& j) {
    if (!j.is_object()) throw AudiobookError("not a book");
    Summary s;
    s.id = str(j, "id");
    s.title = str(j, "title");
    if (!allDigits(s.id) || s.title.empty()) throw AudiobookError("not a book");
    s.author = str(j, "author");
    s.language = str(j, "language");
    s.identifier = str(j, "identifier");
    if (!validIdentifier(s.identifier)) s.identifier.clear();
    s.cover = str(j, "cover");
    if (!httpUrl(s.cover)) s.cover.clear();
    s.totalMs = std::max<int64_t>(0, num(j, "totalMs"));
    s.downloads = std::max<int64_t>(0, num(j, "downloads"));
    return s;
}

json toJson(const Book& b) {
    json j = toJson(static_cast<const Summary&>(b));
    if (!b.description.empty()) j["description"] = b.description;
    j["authors"] = b.authors;
    if (!b.translators.empty()) j["translators"] = b.translators;
    j["genres"] = b.genres;
    if (!b.year.empty()) j["year"] = b.year;
    if (!b.librivoxUrl.empty()) j["librivox"] = b.librivoxUrl;
    if (!b.textUrl.empty()) j["text"] = b.textUrl;
    json secs = json::array();
    for (const auto& s : b.sections) {
        json o = {{"n", s.number}, {"title", s.title}, {"url", s.url}};
        if (s.durationMs > 0) o["ms"] = s.durationMs;
        if (!s.readers.empty()) o["readers"] = s.readers;
        secs.push_back(std::move(o));
    }
    j["sections"] = std::move(secs);
    return j;
}

Book bookFromJson(const json& j) {
    Book b;
    static_cast<Summary&>(b) = summaryFromJson(j);
    b.description = str(j, "description");
    auto strings = [&](const char* key) {
        std::vector<std::string> out;
        if (const auto it = j.find(key); it != j.end() && it->is_array())
            for (const auto& v : *it)
                if (v.is_string()) out.push_back(v.get<std::string>());
        return out;
    };
    b.authors = strings("authors");
    b.translators = strings("translators");
    b.genres = strings("genres");
    b.year = str(j, "year");
    b.librivoxUrl = str(j, "librivox");
    b.textUrl = str(j, "text");
    if (const auto it = j.find("sections"); it != j.end() && it->is_array())
        for (const auto& o : *it) {
            if (!o.is_object()) continue;
            Section s;
            s.number = static_cast<int>(num(o, "n"));
            s.title = str(o, "title");
            s.url = str(o, "url");
            if (!httpUrl(s.url)) continue;
            s.durationMs = std::max<int64_t>(0, num(o, "ms"));
            if (const auto rs = o.find("readers"); rs != o.end() && rs->is_array())
                for (const auto& r : *rs)
                    if (r.is_string()) s.readers.push_back(r.get<std::string>());
            b.sections.push_back(std::move(s));
        }
    return b;
}

// ---- Player model -----------------------------------------------------------------------------------------------------

std::string feedUrl(std::string_view bookId) { return std::string(kFeedPrefix) + std::string(bookId); }

std::string bookIdOfFeed(std::string_view url) {
    if (!url.starts_with(kFeedPrefix)) return {};
    const std::string_view id = url.substr(kFeedPrefix.size());
    return allDigits(id) ? std::string(id) : std::string();
}

std::vector<podcast::Episode> episodes(const Book& b) {
    std::vector<podcast::Episode> out;
    out.reserve(b.sections.size());
    std::string authors;
    for (const auto& a : b.authors) authors += (authors.empty() ? "" : ", ") + a;
    if (authors.empty()) authors = b.author;
    const std::string feed = b.feedUrl(), image = b.image();
    for (const auto& s : b.sections) {
        podcast::Episode e;
        e.guid = s.url;   // as the RSS feed's items have it (no guid: the media URL)
        e.feedUrl = feed;
        e.title = s.title;
        e.show = b.title;
        e.author = authors;
        e.description = b.description;
        e.image = image;
        e.url = s.url;
        e.mimeType = "audio/mpeg";
        e.durationMs = s.durationMs;
        e.number = s.number;
        out.push_back(std::move(e));
    }
    return out;
}

std::string bookOfEpisode(const podcast::Store& store, const std::string& episodeId) {
    if (!catalog::isPodcastId(episodeId)) return {};
    const podcast::Episode* e = store.find(episodeId);
    return e ? bookIdOfFeed(e->feedUrl) : std::string();
}

Resume resumePoint(const std::vector<podcast::Episode>& sections, const podcast::Store& store) {
    Resume r;
    // The section changed last; at the same second the one still in progress, then the later one.
    int best = -1;
    int64_t bestAt = 0;
    bool bestOpen = false;
    for (size_t i = 0; i < sections.size(); ++i) {
        const auto* st = store.state(sections[i].id());
        if (!st || (!st->played && st->positionMs <= 0)) continue;
        const bool open = !st->played;
        if (best < 0 || st->updatedAt > bestAt || (st->updatedAt == bestAt && (open || !bestOpen))) {
            best = static_cast<int>(i);
            bestAt = st->updatedAt;
            bestOpen = open;
        }
    }
    if (best < 0) return r;
    r.started = true;
    const auto& e = sections[static_cast<size_t>(best)];
    if (store.isPlayed(e.id())) {
        if (static_cast<size_t>(best) + 1 < sections.size()) {
            r.index = static_cast<size_t>(best) + 1;
            r.positionMs = store.resumePosition(sections[r.index].id());
        } else {
            r.finished = true;   // heard to the end: from the start next time
        }
        return r;
    }
    r.index = static_cast<size_t>(best);
    r.positionMs = store.resumePosition(e.id());
    return r;
}

Progress progressOf(const std::vector<podcast::Episode>& sections, const podcast::Store& store, const std::string& liveId, int64_t livePosMs) {
    Progress p;
    for (const auto& e : sections) {
        const std::string id = e.id();
        const auto* st = store.state(id);
        const int64_t dur = st && st->durationMs > 0 ? st->durationMs : e.durationMs;
        p.totalMs += dur;
        if (!liveId.empty() && id == liveId) {
            p.heardMs += std::clamp<int64_t>(livePosMs, 0, dur);
            continue;
        }
        if (st && st->played) {
            ++p.done;
            p.heardMs += dur;
        } else if (st) {
            p.heardMs += std::clamp<int64_t>(st->positionMs, 0, dur);
        }
    }
    return p;
}

// ---- Client -----------------------------------------------------------------------------------------------------------

struct Client::Impl {
    mutable std::mutex mu;
    std::string userAgent = "ShadeTube";
    std::string librivox = "https://librivox.org", archive = "https://archive.org";
    fs::path cacheDir;
    struct Entry {
        std::string body;
        Clock::time_point at;
    };
    std::unordered_map<std::string, Entry> cache;
    std::unordered_map<std::string, Summary> hits;
    std::vector<std::string> hitOrder;
    size_t requests = 0;
};

Client& Client::shared() {
    static Client c;
    return c;
}

Client::Client() : impl_(std::make_unique<Impl>()) {}
Client::~Client() = default;

void Client::setUserAgent(std::string userAgent) {
    std::lock_guard lock(impl_->mu);
    impl_->userAgent = std::move(userAgent);
}

void Client::setCacheDir(fs::path dir) {
    std::lock_guard lock(impl_->mu);
    impl_->cacheDir = std::move(dir);
}

void Client::setBaseUrls(std::string librivox, std::string archive) {
    std::lock_guard lock(impl_->mu);
    impl_->librivox = std::move(librivox);
    impl_->archive = std::move(archive);
    impl_->cache.clear();
}

void Client::clearCache() {
    std::lock_guard lock(impl_->mu);
    impl_->cache.clear();
}

size_t Client::requestCount() const {
    std::lock_guard lock(impl_->mu);
    return impl_->requests;
}

std::string Client::get(const std::string& url, const CancellationToken& ct, bool useCache, bool missingIsEmpty) {
    std::string ua;
    {
        std::lock_guard lock(impl_->mu);
        if (useCache)
            if (auto it = impl_->cache.find(url); it != impl_->cache.end() && Clock::now() - it->second.at < kListTtl) return it->second.body;
        ua = impl_->userAgent;
        ++impl_->requests;
    }
    ct.throwIfCancellationRequested();
    http::HttpRequest req;
    req.url = url;
    req.headers.emplace_back("User-Agent", ua);
    req.headers.emplace_back("Accept", "application/json, application/rss+xml;q=0.9, */*;q=0.5");
    http::HttpResponse r;
    try {
        r = http::send(std::move(req), ct);
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        throw AudiobookError(e.what());
    }
    if (r.statusCode == 404 && missingIsEmpty) return {};   // LibriVox: {"error":"Audiobooks could not be found"}
    if (!r.isSuccessStatusCode()) throw AudiobookError(std::format("HTTP {}", r.statusCode));
    if (useCache) {
        std::lock_guard lock(impl_->mu);
        if (impl_->cache.size() >= kMemCacheMax) {
            auto oldest = std::min_element(impl_->cache.begin(), impl_->cache.end(),
                                           [](const auto& a, const auto& b) { return a.second.at < b.second.at; });
            impl_->cache.erase(oldest);
        }
        impl_->cache[url] = {r.body, Clock::now()};
    }
    return std::move(r.body);
}

std::vector<Summary> Client::search(const std::string& words, int rows, const CancellationToken& ct) {
    const std::string w = trim(words);
    if (w.empty()) return {};
    std::string librivox, archive;
    {
        std::lock_guard lock(impl_->mu);
        librivox = impl_->librivox;
        archive = impl_->archive;
    }
    try {
        auto hits = parseSearch(get(searchUrl(archive, w, {}, Order::Popular, rows, 1), ct, true, false));
        rememberHits(hits);
        return hits;
    } catch (const AudiobookError& e) {
        ST_LOG_WARN("audiobooks", "archive.org search failed ({}); asking LibriVox", e.what());
    }
    // LibriVox's own search: titles from their start, authors by the last name (the query's last word).
    std::vector<Summary> out = parseBooks(get(titleUrl(librivox, w, rows), ct, true, true));
    const std::string last = w.substr(w.rfind(' ') == std::string::npos ? 0 : w.rfind(' ') + 1);
    for (auto& s : parseBooks(get(authorUrl(librivox, last, rows), ct, true, true)))
        if (std::none_of(out.begin(), out.end(), [&](const Summary& o) { return o.id == s.id; })) out.push_back(std::move(s));
    if (static_cast<int>(out.size()) > rows) out.resize(static_cast<size_t>(rows));
    return out;
}

std::vector<Summary> Client::browse(Order order, const std::string& language, int rows, int page, const CancellationToken& ct) {
    std::string archive;
    {
        std::lock_guard lock(impl_->mu);
        archive = impl_->archive;
    }
    auto hits = parseSearch(get(searchUrl(archive, {}, language, order, rows, page), ct, true, false));
    rememberHits(hits);
    return hits;
}

std::vector<Summary> Client::genre(const std::string& genre, int limit, int offset, const CancellationToken& ct) {
    std::string librivox;
    {
        std::lock_guard lock(impl_->mu);
        librivox = impl_->librivox;
    }
    return parseBooks(get(genreUrl(librivox, genre, limit, offset), ct, true, true));
}

void Client::rememberHits(const std::vector<Summary>& hits) {
    std::lock_guard lock(impl_->mu);
    for (const auto& h : hits) {
        if (!impl_->hits.contains(h.id)) impl_->hitOrder.push_back(h.id);
        impl_->hits[h.id] = h;
    }
    while (impl_->hitOrder.size() > kMaxHits) {
        impl_->hits.erase(impl_->hitOrder.front());
        impl_->hitOrder.erase(impl_->hitOrder.begin());
    }
}

std::optional<Summary> Client::hit(const std::string& id) const {
    std::lock_guard lock(impl_->mu);
    if (auto it = impl_->hits.find(id); it != impl_->hits.end()) return it->second;
    return std::nullopt;
}

fs::path Client::cacheFile(const std::string& id) const {
    std::lock_guard lock(impl_->mu);
    if (impl_->cacheDir.empty() || !allDigits(id)) return {};
    return impl_->cacheDir / (toWide(id) + L".json");
}

std::optional<Book> Client::cachedBook(const std::string& id) const {
    const fs::path file = cacheFile(id);
    if (file.empty()) return std::nullopt;
    std::ifstream f(file, std::ios::binary);
    if (!f) return std::nullopt;
    std::stringstream ss;
    ss << f.rdbuf();
    try {
        const json j = json::parse(ss.str());
        Book b = bookFromJson(j.at("book"));
        if (b.id != id) return std::nullopt;
        return b;
    } catch (const std::exception& e) {
        ST_LOG_WARN("audiobooks", "book cache unreadable ({}): dropped", e.what());
        return std::nullopt;
    }
}

Book Client::book(const std::string& id, bool refresh, const CancellationToken& ct) {
    if (!allDigits(id)) throw AudiobookError("LibriVox has no such book");
    const fs::path file = cacheFile(id);
    if (!refresh && !file.empty()) {
        std::error_code ec;
        const auto written = fs::last_write_time(file, ec);
        if (!ec && fs::file_time_type::clock::now() - written < kBookTtl)
            if (auto cached = cachedBook(id)) return std::move(*cached);
    }
    std::string librivox;
    {
        std::lock_guard lock(impl_->mu);
        librivox = impl_->librivox;
    }
    try {
        const std::string body = get(bookUrl(librivox, id), ct, false, true);
        if (body.empty()) throw AudiobookError("LibriVox has no such book");
        Book b = parseBook(body);
        if (b.id != id) throw AudiobookError("LibriVox answered with another book");
        if (auto h = hit(id)) {
            b.title = fullTitle(b.title, h->title);
            if (b.identifier.empty()) b.identifier = h->identifier;
            b.downloads = h->downloads;
        } else if (auto old = cachedBook(id)) {
            b.title = fullTitle(b.title, old->title);
            b.downloads = old->downloads;
        }
        // The cover: the feed's itunes:image (a feed that isn't published yet sends a login page: no cover then).
        try {
            b.cover = parseCover(get(librivox + "/rss/" + id, ct, false, false));
        } catch (const AudiobookError& e) {
            ST_LOG_INFO("audiobooks", "no feed cover for {} ({})", id, e.what());
        }
        if (!file.empty())
            safefile::write(file, json{{"version", 1}, {"book", toJson(b)}}.dump(-1, ' ', false, json::error_handler_t::replace),
                            {.keepOld = false});
        return b;
    } catch (const AudiobookError& e) {
        if (auto cached = cachedBook(id)) {
            ST_LOG_WARN("audiobooks", "book {} failed ({}); the copy on disk", id, e.what());
            return std::move(*cached);
        }
        throw;
    }
}

// ---- Store ------------------------------------------------------------------------------------------------------------

namespace {

json listeningJson(const Listening& l) {
    json j = {{"book", toJson(l.book)}, {"index", l.index}, {"count", l.count}, {"left", l.leftMs}, {"updated", l.updatedAt}};
    if (l.finished) j["finished"] = true;
    return j;
}

} // namespace

void Store::load(const fs::path& file) {
    file_ = file;
    library_.clear();
    listening_.clear();
    language_.clear();
    dirty_ = false;
    ++revision_;
    const auto loaded = safefile::readJson(file);
    if (!loaded) return;
    try {
        const json& j = *loaded;
        language_ = str(j, "language");
        if (!language_.empty() && language_ != kAnyLanguage && !languageNamed(language_)) language_.clear();
        if (const auto it = j.find("library"); it != j.end() && it->is_array())
            for (const auto& e : *it) {
                try {
                    Summary s = summaryFromJson(e.at("book"));
                    if (!inLibrary(s.id) && library_.size() < kMaxLibrary) library_.emplace_back(std::move(s), num(e, "added"));
                } catch (const std::exception&) {
                }
            }
        if (const auto it = j.find("listening"); it != j.end() && it->is_array())
            for (const auto& e : *it) {
                try {
                    Listening l;
                    l.book = summaryFromJson(e.at("book"));
                    l.index = static_cast<size_t>(std::max<int64_t>(0, num(e, "index")));
                    l.count = static_cast<size_t>(std::max<int64_t>(0, num(e, "count")));
                    l.leftMs = std::max<int64_t>(0, num(e, "left"));
                    l.updatedAt = num(e, "updated");
                    l.finished = e.value("finished", false);
                    if (!listeningTo(l.book.id) && listening_.size() < kMaxListening) listening_.push_back(std::move(l));
                } catch (const std::exception&) {
                }
            }
        std::stable_sort(listening_.begin(), listening_.end(), [](const Listening& a, const Listening& b) { return a.updatedAt > b.updatedAt; });
    } catch (const std::exception& e) {
        ST_LOG_WARN("audiobooks", "audiobooks.json unreadable ({})", e.what());
    }
}

bool Store::save() {
    if (file_.empty()) return false;
    json lib = json::array();
    for (const auto& [s, at] : library_) lib.push_back({{"book", toJson(s)}, {"added", at}});
    json lis = json::array();
    for (const auto& l : listening_) lis.push_back(listeningJson(l));
    json j = {{"version", 1}, {"library", std::move(lib)}, {"listening", std::move(lis)}};
    if (!language_.empty()) j["language"] = language_;
    if (!safefile::write(file_, j.dump(-1, ' ', false, json::error_handler_t::replace))) {
        ST_LOG_ERROR("audiobooks", "failed to save audiobooks.json");
        return false;
    }
    dirty_ = false;
    return true;
}

void Store::saveIfDirty() {
    if (dirty_) save();
}

bool Store::inLibrary(const std::string& id) const {
    return std::any_of(library_.begin(), library_.end(), [&](const auto& p) { return p.first.id == id; });
}

void Store::add(const Summary& book, int64_t now) {
    if (book.id.empty()) return;
    std::erase_if(library_, [&](const auto& p) { return p.first.id == book.id; });
    library_.insert(library_.begin(), {book, now});
    if (library_.size() > kMaxLibrary) library_.resize(kMaxLibrary);
    changed();
}

void Store::remove(const std::string& id) {
    if (std::erase_if(library_, [&](const auto& p) { return p.first.id == id; }) > 0) changed();
}

const Listening* Store::listeningTo(const std::string& id) const {
    for (const auto& l : listening_)
        if (l.book.id == id) return &l;
    return nullptr;
}

void Store::setListening(Summary book, size_t index, size_t count, int64_t leftMs, bool finished, int64_t now) {
    if (book.id.empty()) return;
    auto it = std::find_if(listening_.begin(), listening_.end(), [&](const Listening& l) { return l.book.id == book.id; });
    bool visible = true;   // a change the cards show
    if (it != listening_.end()) {
        visible = it->index != index || it->count != count || it->finished != finished || !(it->book == book) ||
                  it != listening_.begin();
        Listening l = std::move(*it);
        listening_.erase(it);
        listening_.insert(listening_.begin(), std::move(l));
    } else {
        listening_.insert(listening_.begin(), Listening{});
    }
    Listening& l = listening_.front();
    l.book = std::move(book);
    l.index = index;
    l.count = count;
    l.leftMs = std::max<int64_t>(0, leftMs);
    l.finished = finished;
    l.updatedAt = now;
    if (listening_.size() > kMaxListening) listening_.resize(kMaxListening);
    // The same book with a little less left: saved with the rest, no rebuild of the pages.
    dirty_ = true;
    if (visible) changed();
}

void Store::forget(const std::string& id) {
    if (std::erase_if(listening_, [&](const Listening& l) { return l.book.id == id; }) > 0) changed();
}

void Store::setLanguage(std::string language) {
    if (!language.empty() && language != kAnyLanguage && !languageNamed(language)) return;
    if (language == language_) return;
    language_ = std::move(language);
    changed();
}

void Store::changed() {
    ++revision_;
    dirty_ = true;
    std::erase_if(listeners_, [](const auto& l) { return l.first.expired(); });
    const auto snapshot = listeners_;
    for (const auto& [owner, fn] : snapshot)
        if (!owner.expired() && fn) fn();
}

void Store::subscribe(std::weak_ptr<const void> owner, std::function<void()> fn) { listeners_.emplace_back(std::move(owner), std::move(fn)); }

Store& store() {
    static Store s;
    return s;
}

} // namespace st::app::audiobook
