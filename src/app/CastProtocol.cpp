#include "app/CastProtocol.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace st::app::cast {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return std::string(s.substr(a, b - a));
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}

bool icontains(std::string_view hay, std::string_view needle) {
    return lower(hay).find(lower(needle)) != std::string::npos;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string_view localName(std::string_view qname) {
    const size_t colon = qname.find(':');
    return colon == std::string_view::npos ? qname : qname.substr(colon + 1);
}

} // namespace

const char* kindName(Kind k) {
    switch (k) {
    case Kind::Cast: return "Chromecast";
    case Kind::Sonos: return "Sonos";
    case Kind::Browser: return "Web";
    case Kind::Dlna: break;
    }
    return "DLNA";
}

// ---- XML -------------------------------------------------------------------------------------------------------------

namespace xml {

const Node* Node::child(std::string_view n) const {
    for (const auto& c : children)
        if (c.name == n) return &c;
    return nullptr;
}

const Node* Node::find(std::string_view n) const {
    for (const auto& c : children) {
        if (c.name == n) return &c;
        if (const Node* d = c.find(n)) return d;
    }
    return nullptr;
}

std::string Node::childText(std::string_view n) const {
    const Node* c = child(n);
    return c ? trim(c->text) : std::string();
}

std::string Node::attr(std::string_view n) const {
    for (const auto& [k, v] : attrs)
        if (k == n) return v;
    return {};
}

std::string decodeEntities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string_view::npos || semi - i > 12) {
            out += s[i];
            continue;
        }
        const std::string_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "amp") out += '&';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent.size() > 1 && ent[0] == '#') {
            uint32_t cp = 0;
            bool ok = true;
            const bool hex = ent[1] == 'x' || ent[1] == 'X';
            for (size_t k = hex ? 2 : 1; k < ent.size() && ok; ++k) {
                const char c = ent[k];
                int d = -1;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (hex && c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (hex && c >= 'A' && c <= 'F') d = c - 'A' + 10;
                if (d < 0 || cp > 0x10FFFF) ok = false;
                else cp = cp * (hex ? 16 : 10) + static_cast<uint32_t>(d);
            }
            if (!ok || ent.size() <= (hex ? 2u : 1u)) {
                out.append(s.substr(i, semi - i + 1));
            } else {
                appendUtf8(out, cp);
            }
        } else {
            out.append(s.substr(i, semi - i + 1));
            i = semi;
            continue;
        }
        i = semi;
    }
    return out;
}

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            // Control characters other than tab / newlines are not allowed in XML 1.0: dropped.
            if (static_cast<unsigned char>(c) < 0x20 && c != '\t' && c != '\n' && c != '\r') break;
            out += c;
        }
    }
    return out;
}

namespace {

struct Parser {
    std::string_view s;
    size_t i = 0;
    int depth = 0;

    bool startsWith(std::string_view p) const { return s.substr(i, p.size()) == p; }

    // Skips the prolog / misc: declarations, processing instructions, comments, DOCTYPE, whitespace.
    bool skipMisc() {
        for (;;) {
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            if (startsWith("<?")) {
                const size_t e = s.find("?>", i + 2);
                if (e == std::string_view::npos) return false;
                i = e + 2;
            } else if (startsWith("<!--")) {
                const size_t e = s.find("-->", i + 4);
                if (e == std::string_view::npos) return false;
                i = e + 3;
            } else if (startsWith("<!") && !startsWith("<![CDATA[")) {
                const size_t e = s.find('>', i + 2);
                if (e == std::string_view::npos) return false;
                i = e + 1;
            } else {
                return true;
            }
        }
    }

    std::string_view name() {
        const size_t a = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])) && s[i] != '>' && s[i] != '/' && s[i] != '=')
            ++i;
        return s.substr(a, i - a);
    }

    void ws() {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    }

    bool element(Node& out) {
        if (++depth > 64) return false;
        if (i >= s.size() || s[i] != '<') return false;
        ++i;
        const std::string_view qname = name();
        if (qname.empty()) return false;
        out.name = std::string(localName(qname));
        // Attributes.
        for (;;) {
            ws();
            if (i >= s.size()) return false;
            if (s[i] == '/') {
                if (i + 1 >= s.size() || s[i + 1] != '>') return false;
                i += 2;
                --depth;
                return true;
            }
            if (s[i] == '>') {
                ++i;
                break;
            }
            const std::string_view an = name();
            if (an.empty()) return false;
            ws();
            if (i >= s.size() || s[i] != '=') return false;
            ++i;
            ws();
            if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) return false;
            const char q = s[i++];
            const size_t e = s.find(q, i);
            if (e == std::string_view::npos) return false;
            out.attrs.emplace_back(std::string(localName(an)), decodeEntities(s.substr(i, e - i)));
            i = e + 1;
        }
        // Content.
        for (;;) {
            if (i >= s.size()) return false;
            if (s[i] != '<') {
                const size_t e = s.find('<', i);
                if (e == std::string_view::npos) return false;
                out.text += decodeEntities(s.substr(i, e - i));
                i = e;
                continue;
            }
            if (startsWith("<![CDATA[")) {
                const size_t e = s.find("]]>", i + 9);
                if (e == std::string_view::npos) return false;
                out.text.append(s.substr(i + 9, e - i - 9));
                i = e + 3;
                continue;
            }
            if (startsWith("<!--")) {
                const size_t e = s.find("-->", i + 4);
                if (e == std::string_view::npos) return false;
                i = e + 3;
                continue;
            }
            if (startsWith("<?")) {
                const size_t e = s.find("?>", i + 2);
                if (e == std::string_view::npos) return false;
                i = e + 2;
                continue;
            }
            if (startsWith("</")) {
                i += 2;
                const std::string_view closing = name();
                ws();
                if (i >= s.size() || s[i] != '>') return false;
                ++i;
                if (localName(closing) != out.name) return false;
                --depth;
                return true;
            }
            Node c;
            if (!element(c)) return false;
            out.children.push_back(std::move(c));
        }
    }
};

} // namespace

std::optional<Node> parse(std::string_view doc) {
    if (doc.size() > 2u * 1024 * 1024) return std::nullopt;
    // A UTF-8 byte order mark.
    if (doc.size() >= 3 && static_cast<unsigned char>(doc[0]) == 0xEF && static_cast<unsigned char>(doc[1]) == 0xBB &&
        static_cast<unsigned char>(doc[2]) == 0xBF)
        doc.remove_prefix(3);
    Parser p{doc};
    if (!p.skipMisc()) return std::nullopt;
    Node root;
    if (!p.element(root)) return std::nullopt;
    return root;
}

} // namespace xml

// ---- SSDP ------------------------------------------------------------------------------------------------------------

std::string ssdpSearch(std::string_view searchTarget, int mxSeconds) {
    std::string r = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: ";
    r += std::to_string(std::clamp(mxSeconds, 1, 5));
    r += "\r\nST: ";
    r += searchTarget;
    r += "\r\nUSER-AGENT: Windows/10.0 UPnP/1.1 ShadeTube/1.0\r\n\r\n";
    return r;
}

std::string SsdpReply::uuid() const {
    const std::string l = lower(usn);
    const size_t a = l.find("uuid:");
    if (a == std::string::npos) return {};
    size_t b = l.find("::", a);
    if (b == std::string::npos) b = l.size();
    return trim(std::string_view(l).substr(a, b - a));
}

std::optional<SsdpReply> parseSsdpReply(std::string_view d) {
    const size_t eol = d.find("\r\n");
    if (eol == std::string_view::npos) return std::nullopt;
    const std::string status = lower(d.substr(0, eol));
    if (status.rfind("http/1.", 0) != 0 || status.find(" 200") == std::string::npos) return std::nullopt;
    SsdpReply r;
    size_t pos = eol + 2;
    while (pos < d.size()) {
        size_t e = d.find("\r\n", pos);
        if (e == std::string_view::npos) e = d.size();
        const std::string_view line = d.substr(pos, e - pos);
        pos = e + 2;
        if (line.empty()) break;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string key = lower(trim(line.substr(0, colon)));
        const std::string value = trim(line.substr(colon + 1));
        if (key == "location") r.location = value;
        else if (key == "st") r.st = value;
        else if (key == "usn") r.usn = value;
        else if (key == "server") r.server = value;
    }
    if (r.location.rfind("http://", 0) != 0) return std::nullopt;
    return r;
}

// ---- mDNS / DNS ------------------------------------------------------------------------------------------------------

std::vector<uint8_t> dnsQuery(std::string_view name, uint16_t type, bool unicastResponse, uint16_t id) {
    std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    size_t start = 0;
    while (start <= name.size()) {
        size_t dot = name.find('.', start);
        if (dot == std::string_view::npos) dot = name.size();
        const size_t len = std::min<size_t>(dot - start, 63);
        if (len > 0) {
            q.push_back(static_cast<uint8_t>(len));
            q.insert(q.end(), name.begin() + start, name.begin() + start + len);
        }
        start = dot + 1;
    }
    q.push_back(0);
    q.push_back(static_cast<uint8_t>(type >> 8));
    q.push_back(static_cast<uint8_t>(type));
    q.push_back(unicastResponse ? 0x80 : 0x00);   // QU bit over class IN
    q.push_back(1);
    return q;
}

namespace {

struct DnsReader {
    const uint8_t* d;
    size_t n;

    bool u16(size_t at, uint16_t& v) const {
        if (at + 2 > n) return false;
        v = static_cast<uint16_t>((d[at] << 8) | d[at + 1]);
        return true;
    }
    bool u32(size_t at, uint32_t& v) const {
        if (at + 4 > n) return false;
        v = (uint32_t{d[at]} << 24) | (uint32_t{d[at + 1]} << 16) | (uint32_t{d[at + 2]} << 8) | d[at + 3];
        return true;
    }
    // Reads a (possibly compressed) name at `at`; `next` = the offset after it in the record.
    bool name(size_t at, std::string& out, size_t& next) const {
        out.clear();
        bool jumped = false;
        int hops = 0;
        size_t p = at;
        for (;;) {
            if (p >= n) return false;
            const uint8_t len = d[p];
            if (len == 0) {
                if (!jumped) next = p + 1;
                break;
            }
            if ((len & 0xC0) == 0xC0) {
                if (p + 1 >= n || ++hops > 32) return false;
                const size_t target = (static_cast<size_t>(len & 0x3F) << 8) | d[p + 1];
                if (!jumped) next = p + 2;
                jumped = true;
                if (target >= n) return false;
                p = target;
                continue;
            }
            if ((len & 0xC0) != 0 || p + 1 + len > n) return false;
            if (!out.empty()) out += '.';
            out.append(reinterpret_cast<const char*>(d + p + 1), len);
            if (out.size() > 255) return false;
            p += 1 + len;
        }
        out = lower(out);
        return true;
    }
};

} // namespace

std::optional<DnsMessage> parseDns(const uint8_t* data, size_t size) {
    DnsReader r{data, size};
    uint16_t id, flags, qd, an, ns, ar;
    if (!r.u16(0, id) || !r.u16(2, flags) || !r.u16(4, qd) || !r.u16(6, an) || !r.u16(8, ns) || !r.u16(10, ar))
        return std::nullopt;
    DnsMessage m;
    m.id = id;
    m.response = (flags & 0x8000) != 0;
    size_t p = 12;
    std::string name;
    for (int i = 0; i < qd; ++i) {
        size_t next = 0;
        if (!r.name(p, name, next)) return std::nullopt;
        p = next + 4;
        if (p > size) return std::nullopt;
    }
    const int total = an + ns + ar;
    for (int i = 0; i < total; ++i) {
        DnsRecord rec;
        size_t next = 0;
        if (!r.name(p, rec.name, next)) return std::nullopt;
        p = next;
        uint16_t type, cls, rdlen;
        uint32_t ttl;
        if (!r.u16(p, type) || !r.u16(p + 2, cls) || !r.u32(p + 4, ttl) || !r.u16(p + 8, rdlen)) return std::nullopt;
        p += 10;
        if (p + rdlen > size) return std::nullopt;
        rec.type = type;
        rec.ttl = ttl;
        const size_t rd = p;
        if (type == 12) {   // PTR
            if (!r.name(rd, rec.target, next)) return std::nullopt;
        } else if (type == 33) {   // SRV: priority, weight, port, target
            uint16_t port;
            if (rdlen < 7 || !r.u16(rd + 4, port)) return std::nullopt;
            rec.port = port;
            if (!r.name(rd + 6, rec.target, next)) return std::nullopt;
        } else if (type == 1) {   // A
            if (rdlen != 4) return std::nullopt;
            char ip[16];
            std::snprintf(ip, sizeof ip, "%u.%u.%u.%u", data[rd], data[rd + 1], data[rd + 2], data[rd + 3]);
            rec.ip = ip;
        } else if (type == 16) {   // TXT: length-prefixed strings
            size_t t = rd;
            while (t < rd + rdlen) {
                const size_t len = data[t];
                if (t + 1 + len > rd + rdlen) return std::nullopt;
                if (len > 0) rec.txt.emplace_back(reinterpret_cast<const char*>(data + t + 1), len);
                t += 1 + len;
            }
        }
        p += rdlen;
        m.records.push_back(std::move(rec));
    }
    return m;
}

std::vector<Device> castDevicesFrom(const DnsMessage& m, const std::string& sourceIp) {
    std::vector<Device> out;
    const std::string service = kCastService;
    for (const auto& ptr : m.records) {
        if (ptr.type != 12 || ptr.name != service || ptr.target.empty()) continue;
        const std::string& instance = ptr.target;
        if (std::any_of(out.begin(), out.end(), [&](const Device& d) { return d.location == instance; })) continue;
        Device d;
        d.kind = Kind::Cast;
        d.location = instance;   // the mDNS instance name (kept only to merge the records)
        d.port = kCastPort;
        std::string host;
        std::string id, fn, md, ca;
        for (const auto& rec : m.records) {
            if (rec.name != instance) continue;
            if (rec.type == 33) {
                host = rec.target;
                if (rec.port) d.port = rec.port;
            } else if (rec.type == 16) {
                for (const auto& kv : rec.txt) {
                    const size_t eq = kv.find('=');
                    if (eq == std::string::npos) continue;
                    const std::string key = lower(kv.substr(0, eq));
                    const std::string value = kv.substr(eq + 1);
                    if (key == "id") id = value;
                    else if (key == "fn") fn = value;
                    else if (key == "md") md = value;
                    else if (key == "ca") ca = value;
                }
            }
        }
        if (!host.empty())
            for (const auto& rec : m.records)
                if (rec.type == 1 && rec.name == host) {
                    d.ip = rec.ip;
                    break;
                }
        if (d.ip.empty()) d.ip = sourceIp;
        if (d.ip.empty()) continue;
        if (id.empty()) {   // the instance's first label ("Chromecast-<id>")
            id = instance.substr(0, instance.find('.'));
            if (const size_t dash = id.rfind('-'); dash != std::string::npos) id = id.substr(dash + 1);
        }
        d.id = "cast:" + lower(id);
        d.name = !fn.empty() ? fn : instance.substr(0, instance.find('.'));
        d.model = md;
        d.manufacturer = "Google";
        // ca: capability bits (1 = video out, 4 = audio out, 32 = multizone group). A group or a device without video is
        // a speaker.
        const long caps = ca.empty() ? -1 : std::strtol(ca.c_str(), nullptr, 10);
        if (icontains(md, "group") || (caps >= 0 && (caps & 32))) d.look = Look::Group;
        else if (caps >= 0) d.look = (caps & 1) ? Look::Tv : Look::Speaker;
        else d.look = icontains(md, "audio") || icontains(md, "home") || icontains(md, "nest") ? Look::Speaker : Look::Tv;
        out.push_back(std::move(d));
    }
    return out;
}

// ---- UPnP ------------------------------------------------------------------------------------------------------------

bool splitHttpUrl(std::string_view url, std::string& host, uint16_t& port, std::string& path) {
    if (url.size() < 8 || !iequals(url.substr(0, 7), "http://")) return false;
    std::string_view rest = url.substr(7);
    const size_t slash = rest.find('/');
    std::string_view authority = rest.substr(0, slash);
    path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) authority = authority.substr(at + 1);
    port = 80;
    if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
        const std::string p(authority.substr(colon + 1));
        authority = authority.substr(0, colon);
        char* end = nullptr;
        const long v = std::strtol(p.c_str(), &end, 10);
        if (p.empty() || *end || v <= 0 || v > 65535) return false;
        port = static_cast<uint16_t>(v);
    }
    host = std::string(authority);
    return !host.empty();
}

std::string resolveUrl(std::string_view base, std::string_view ref) {
    const std::string r = trim(ref);
    if (r.empty()) return std::string(base);
    if (r.find("://") != std::string::npos) return r;
    // Scheme + authority of the base.
    const size_t schemeEnd = base.find("://");
    if (schemeEnd == std::string_view::npos) return r;
    const size_t pathStart = base.find('/', schemeEnd + 3);
    const std::string origin(base.substr(0, pathStart));
    if (r[0] == '/') return origin + r;
    std::string dir = pathStart == std::string_view::npos ? "/" : std::string(base.substr(pathStart));
    if (const size_t q = dir.find_first_of("?#"); q != std::string::npos) dir.resize(q);
    dir.resize(dir.rfind('/') + 1);
    return origin + dir + r;
}

namespace {

struct ServiceUrls {
    std::string av, rc, cm;
};

ServiceUrls servicesOf(const xml::Node& device, std::string_view base) {
    ServiceUrls s;
    if (const auto* list = device.child("serviceList"))
        for (const auto& svc : list->children) {
            if (svc.name != "service") continue;
            const std::string type = svc.childText("serviceType");
            const std::string url = resolveUrl(base, svc.childText("controlURL"));
            if (type.rfind("urn:schemas-upnp-org:service:AVTransport:", 0) == 0) s.av = url;
            else if (type.rfind("urn:schemas-upnp-org:service:RenderingControl:", 0) == 0) s.rc = url;
            else if (type.rfind("urn:schemas-upnp-org:service:ConnectionManager:", 0) == 0) s.cm = url;
        }
    return s;
}

// Depth-first: the first device (this one or embedded) with an AVTransport.
const xml::Node* rendererOf(const xml::Node& device, std::string_view base, ServiceUrls& urls) {
    ServiceUrls s = servicesOf(device, base);
    if (!s.av.empty()) {
        urls = s;
        return &device;
    }
    if (const auto* list = device.child("deviceList"))
        for (const auto& d : list->children)
            if (d.name == "device")
                if (const auto* found = rendererOf(d, base, urls)) return found;
    return nullptr;
}

} // namespace

std::optional<Device> parseDescription(std::string_view text, std::string_view location) {
    const auto root = xml::parse(text);
    if (!root || root->name != "root") return std::nullopt;
    const xml::Node* top = root->child("device");
    if (!top) return std::nullopt;
    std::string base(location);
    if (const std::string ub = root->childText("URLBase"); ub.rfind("http://", 0) == 0) base = ub;
    ServiceUrls urls;
    const xml::Node* dev = rendererOf(*top, base, urls);
    if (!dev) return std::nullopt;
    Device d;
    d.location = std::string(location);
    d.avTransportUrl = urls.av;
    d.renderingControlUrl = urls.rc;
    d.connectionManagerUrl = urls.cm;
    std::string udn = lower(top->childText("UDN"));
    if (udn.empty()) udn = lower(dev->childText("UDN"));
    if (udn.rfind("uuid:", 0) == 0) udn = udn.substr(5);
    d.manufacturer = top->childText("manufacturer");
    d.model = top->childText("modelName");
    if (d.model.empty()) d.model = dev->childText("modelName");
    const bool sonos = icontains(d.manufacturer, "sonos") || icontains(top->childText("deviceType"), "ZonePlayer");
    d.kind = sonos ? Kind::Sonos : Kind::Dlna;
    d.id = "upnp:" + (udn.empty() ? d.location : udn);
    // Sonos names its rooms ("Mutfak"); its friendlyName is "192.168.1.20 - Sonos One".
    std::string name = sonos ? top->childText("roomName") : std::string();
    if (name.empty()) name = top->childText("friendlyName");
    if (name.empty()) name = dev->childText("friendlyName");
    if (name.empty()) name = d.model;
    d.name = name;
    std::string host, path;
    uint16_t port = 0;
    if (splitHttpUrl(location, host, port, path)) {
        d.ip = host;
        d.port = port;
    }
    const std::string all = lower(d.manufacturer + " " + d.model + " " + name + " " + top->childText("modelDescription"));
    static const char* kTvWords[] = {"tv", "bravia", "webos", "tizen", "android", "television", "philips", "hisense", "tcl", "vizio", "projector"};
    static const char* kAudioWords[] = {"receiver", "avr", "speaker", "audio", "denon", "marantz", "yamaha", "onkyo", "pioneer",
                                        "bose", "amp", "soundbar", "wiim", "volumio", "music"};
    bool tv = false, audio = sonos;
    for (const char* w : kTvWords) tv = tv || all.find(w) != std::string::npos;
    for (const char* w : kAudioWords) audio = audio || all.find(w) != std::string::npos;
    d.look = audio && !(tv && !sonos) ? Look::Speaker : tv ? Look::Tv : Look::Speaker;
    if (sonos) d.look = Look::Speaker;
    return d;
}

std::string soapEnvelope(std::string_view serviceType, std::string_view action,
                         const std::vector<std::pair<std::string, std::string>>& args) {
    std::string b = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n"
                    "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                    "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:";
    b += action;
    b += " xmlns:u=\"";
    b += serviceType;
    b += "\">";
    for (const auto& [k, v] : args) {
        b += '<' + k + '>';
        b += xml::escape(v);
        b += "</" + k + '>';
    }
    b += "</u:";
    b += action;
    b += "></s:Body></s:Envelope>";
    return b;
}

std::string SoapAnswer::value(std::string_view name) const {
    for (const auto& [k, v] : values)
        if (k == name) return v;
    return {};
}

SoapAnswer parseSoapAnswer(std::string_view text, std::string_view action) {
    SoapAnswer a;
    const auto root = xml::parse(text);
    if (!root) {
        a.fault = "malformed answer";
        return a;
    }
    const std::string responseName = std::string(action) + "Response";
    if (const xml::Node* resp = root->find(responseName)) {
        a.ok = true;
        for (const auto& c : resp->children) a.values.emplace_back(c.name, c.text);
        return a;
    }
    if (const xml::Node* fault = root->find("Fault")) {
        if (const xml::Node* err = fault->find("UPnPError")) {
            a.upnpError = std::atoi(err->childText("errorCode").c_str());
            a.fault = err->childText("errorDescription");
        }
        if (a.fault.empty()) a.fault = fault->childText("faultstring");
        if (a.fault.empty()) a.fault = "SOAP fault";
        return a;
    }
    a.fault = "no " + responseName;
    return a;
}

std::string didlLite(const TrackMeta& m) {
    std::string d = "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
                    "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\" "
                    "xmlns:dlna=\"urn:schemas-dlna-org:metadata-1-0/\">"
                    "<item id=\"1\" parentID=\"0\" restricted=\"1\">";
    d += "<dc:title>" + xml::escape(m.title.empty() ? std::string("ShadeTube") : m.title) + "</dc:title>";
    if (!m.artist.empty()) {
        d += "<dc:creator>" + xml::escape(m.artist) + "</dc:creator>";
        d += "<upnp:artist>" + xml::escape(m.artist) + "</upnp:artist>";
    }
    if (!m.album.empty()) d += "<upnp:album>" + xml::escape(m.album) + "</upnp:album>";
    if (!m.coverUrl.empty()) d += "<upnp:albumArtURI>" + xml::escape(m.coverUrl) + "</upnp:albumArtURI>";
    d += m.live ? "<upnp:class>object.item.audioItem.audioBroadcast</upnp:class>"
                : "<upnp:class>object.item.audioItem.musicTrack</upnp:class>";
    d += "<res protocolInfo=\"" + xml::escape(m.protocolInfo) + "\"";
    if (m.durationMs > 0 && !m.live) d += " duration=\"" + formatUpnpTime(m.durationMs, true) + "\"";
    d += ">" + xml::escape(m.url) + "</res>";
    d += "</item></DIDL-Lite>";
    return d;
}

std::string protocolInfoFor(std::string_view mime, bool seekable, bool transcoded) {
    const std::string l = lower(mime);
    std::string pn;
    if (l == "audio/mpeg") pn = "MP3";
    else if (l == "audio/mp4" || l == "audio/x-m4a") pn = "AAC_ISO";
    else if (l.rfind("audio/l16", 0) == 0 || l == "audio/wav" || l == "audio/x-wav") pn = l.rfind("audio/l16", 0) == 0 ? "LPCM" : "";
    std::string info = "http-get:*:" + std::string(mime) + ":";
    if (!pn.empty()) info += "DLNA.ORG_PN=" + pn + ";";
    info += seekable ? "DLNA.ORG_OP=01;" : "DLNA.ORG_OP=00;";
    info += transcoded ? "DLNA.ORG_CI=1;" : "DLNA.ORG_CI=0;";
    // Streaming transfer mode, background transfer, connection stalling, DLNA 1.5.
    info += "DLNA.ORG_FLAGS=01700000000000000000000000000000";
    return info;
}

int64_t parseUpnpTime(std::string_view s) {
    const std::string t = trim(s);
    if (t.empty()) return -1;
    int64_t parts[3] = {0, 0, 0};
    int count = 0;
    size_t i = 0;
    int64_t fracMs = 0;
    while (i < t.size()) {
        if (!std::isdigit(static_cast<unsigned char>(t[i]))) return -1;
        int64_t v = 0;
        int digits = 0;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
            v = v * 10 + (t[i] - '0');
            if (++digits > 9) return -1;
            ++i;
        }
        if (count >= 3) return -1;
        parts[count++] = v;
        if (i < t.size() && t[i] == ':') {
            ++i;
            continue;
        }
        if (i < t.size() && t[i] == '.') {   // fraction: ".5" = 500 ms; "F0/F1" forms are not used by renderers
            ++i;
            int64_t scale = 100;
            while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) {
                fracMs += (t[i] - '0') * scale;
                scale /= 10;
                ++i;
            }
        }
        if (i != t.size()) return -1;
    }
    if (count == 0) return -1;
    int64_t sec = 0;
    if (count == 3) sec = parts[0] * 3600 + parts[1] * 60 + parts[2];
    else if (count == 2) sec = parts[0] * 60 + parts[1];
    else sec = parts[0];
    return sec * 1000 + fracMs;
}

std::string formatUpnpTime(int64_t ms, bool fraction) {
    if (ms < 0) ms = 0;
    const int64_t s = ms / 1000;
    char buf[40];
    if (fraction)
        std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld.%03lld", static_cast<long long>(s / 3600),
                      static_cast<long long>(s / 60 % 60), static_cast<long long>(s % 60), static_cast<long long>(ms % 1000));
    else
        std::snprintf(buf, sizeof buf, "%lld:%02lld:%02lld", static_cast<long long>(s / 3600), static_cast<long long>(s / 60 % 60),
                      static_cast<long long>(s % 60));
    return buf;
}

std::vector<std::string> sinkMimes(std::string_view sink) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start < sink.size()) {
        size_t comma = sink.find(',', start);
        if (comma == std::string_view::npos) comma = sink.size();
        const std::string entry = trim(sink.substr(start, comma - start));
        start = comma + 1;
        // protocol:network:contentFormat:additionalInfo
        const size_t a = entry.find(':');
        if (a == std::string::npos || lower(entry.substr(0, a)) != "http-get") continue;
        const size_t b = entry.find(':', a + 1);
        if (b == std::string::npos) continue;
        const size_t c = entry.find(':', b + 1);
        std::string mime = lower(entry.substr(b + 1, c == std::string::npos ? std::string::npos : c - b - 1));
        if (const size_t semi = mime.find(';'); semi != std::string::npos) mime.resize(semi);
        mime = trim(mime);
        if (mime.empty() || mime == "*") continue;
        if (std::find(out.begin(), out.end(), mime) == out.end()) out.push_back(mime);
    }
    return out;
}

bool sinkAccepts(const std::vector<std::string>& sink, std::string_view mime) {
    std::string m = lower(mime);
    if (const size_t semi = m.find(';'); semi != std::string::npos) m.resize(semi);
    m = trim(m);
    static const std::vector<std::vector<const char*>> kAliases = {
        {"audio/mp4", "audio/x-m4a", "audio/m4a", "audio/mp4a-latm", "audio/x-mp4"},
        {"audio/mpeg", "audio/mp3", "audio/x-mp3", "audio/mpeg3", "audio/x-mpeg"},
        {"audio/flac", "audio/x-flac"},
        {"audio/wav", "audio/x-wav", "audio/wave", "audio/vnd.wave"},
        {"audio/ogg", "application/ogg", "audio/x-ogg", "audio/vorbis"},
        {"audio/webm"},
        {"audio/aac", "audio/x-aac", "audio/aacp"},
        {"audio/x-ms-wma", "audio/wma"},
    };
    std::vector<std::string> names{m};
    for (const auto& group : kAliases)
        if (std::any_of(group.begin(), group.end(), [&](const char* a) { return m == a; }))
            for (const char* a : group) names.emplace_back(a);
    for (const auto& s : sink)
        for (const auto& n : names)
            if (s == n) return true;
    return false;
}

// ---- CASTV2 ----------------------------------------------------------------------------------------------------------

namespace {

void putVarint(std::string& out, uint64_t v) {
    while (v >= 0x80) {
        out += static_cast<char>((v & 0x7F) | 0x80);
        v >>= 7;
    }
    out += static_cast<char>(v);
}

void putString(std::string& out, int field, std::string_view s) {
    putVarint(out, (static_cast<uint64_t>(field) << 3) | 2);
    putVarint(out, s.size());
    out.append(s);
}

bool getVarint(std::string_view s, size_t& p, uint64_t& v) {
    v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (p >= s.size()) return false;
        const auto b = static_cast<uint8_t>(s[p++]);
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80)) return true;
    }
    return false;
}

} // namespace

std::string encodeCastMessage(const CastMessage& m) {
    std::string out;
    putVarint(out, (1 << 3) | 0);   // protocol_version = CASTV2_1_0
    putVarint(out, 0);
    putString(out, 2, m.source);
    putString(out, 3, m.destination);
    putString(out, 4, m.ns);
    putVarint(out, (5 << 3) | 0);   // payload_type
    putVarint(out, m.binary ? 1 : 0);
    putString(out, m.binary ? 7 : 6, m.payload);
    return out;
}

std::optional<CastMessage> decodeCastMessage(std::string_view s) {
    CastMessage m;
    m.source.clear();
    m.destination.clear();
    bool haveVersion = false, haveSource = false, haveDest = false, haveNs = false, haveType = false;
    size_t p = 0;
    while (p < s.size()) {
        uint64_t key = 0;
        if (!getVarint(s, p, key)) return std::nullopt;
        const int field = static_cast<int>(key >> 3);
        const int wire = static_cast<int>(key & 7);
        if (wire == 0) {
            uint64_t v = 0;
            if (!getVarint(s, p, v)) return std::nullopt;
            if (field == 1) haveVersion = true;
            if (field == 5) {
                haveType = true;
                m.binary = v == 1;
            }
        } else if (wire == 2) {
            uint64_t len = 0;
            if (!getVarint(s, p, len) || len > s.size() - p) return std::nullopt;
            const std::string_view v = s.substr(p, static_cast<size_t>(len));
            p += static_cast<size_t>(len);
            switch (field) {
            case 2: m.source = v; haveSource = true; break;
            case 3: m.destination = v; haveDest = true; break;
            case 4: m.ns = v; haveNs = true; break;
            case 6: if (!m.binary) m.payload = v; break;
            case 7: if (m.binary) m.payload = v; break;
            default: break;
            }
        } else if (wire == 1) {
            if (s.size() - p < 8) return std::nullopt;
            p += 8;
        } else if (wire == 5) {
            if (s.size() - p < 4) return std::nullopt;
            p += 4;
        } else {
            return std::nullopt;
        }
    }
    if (!haveVersion || !haveSource || !haveDest || !haveNs || !haveType) return std::nullopt;
    return m;
}

std::string frameCastMessage(const CastMessage& m) {
    const std::string body = encodeCastMessage(m);
    std::string out;
    const auto n = static_cast<uint32_t>(body.size());
    out += static_cast<char>(n >> 24);
    out += static_cast<char>(n >> 16);
    out += static_cast<char>(n >> 8);
    out += static_cast<char>(n);
    out += body;
    return out;
}

void CastFrameReader::feed(const char* data, size_t size) {
    if (!failed_) buf_.append(data, size);
}

std::optional<CastMessage> CastFrameReader::next() {
    if (failed_ || buf_.size() < 4) return std::nullopt;
    const uint32_t n = (uint32_t{static_cast<uint8_t>(buf_[0])} << 24) | (uint32_t{static_cast<uint8_t>(buf_[1])} << 16) |
                       (uint32_t{static_cast<uint8_t>(buf_[2])} << 8) | static_cast<uint8_t>(buf_[3]);
    if (n > kMaxFrame) {
        failed_ = true;
        return std::nullopt;
    }
    if (buf_.size() < 4 + static_cast<size_t>(n)) return std::nullopt;
    auto m = decodeCastMessage(std::string_view(buf_).substr(4, n));
    buf_.erase(0, 4 + static_cast<size_t>(n));
    if (!m) failed_ = true;
    return m;
}

} // namespace st::app::cast
