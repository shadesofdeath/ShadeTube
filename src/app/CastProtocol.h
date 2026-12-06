#pragma once
// Casting (app/Casting), the wire formats: pure functions, no sockets. Standalone (no app headers): cast_test compiles
// it directly.
//
//   - a small tolerant XML reader (UPnP device descriptions, SOAP answers, DIDL-Lite) and XML escaping;
//   - SSDP: the M-SEARCH request and the parsing of its answers;
//   - mDNS / DNS: the one-shot `_googlecast._tcp.local` PTR query and the parsing of answers (name compression, PTR,
//     SRV, TXT, A) into Cast devices;
//   - UPnP: device descriptions (the renderer and its AVTransport / RenderingControl / ConnectionManager services),
//     SOAP envelopes and answers (faults with their UPnP error code), DIDL-Lite metadata, H:MM:SS times, the
//     ConnectionManager's sink protocol list;
//   - CASTV2: the CastMessage protobuf (encoded and decoded by hand) and its 4-byte big-endian framing.
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace st::app::cast {

// ---- devices ---------------------------------------------------------------------------------------------------------

enum class Kind { Cast, Dlna, Sonos, Browser };   // Browser: the phone remote page as the web player
enum class Look { Tv, Speaker, Group };   // the picker's icon

struct Device {
    std::string id;            // "cast:<id>" / "upnp:<uuid>": stable across discoveries (the remembered device)
    std::string name;          // friendly name ("Salon TV", "Mutfak")
    Kind kind = Kind::Dlna;
    Look look = Look::Tv;
    std::string model;         // "Chromecast", "Sonos One", "UE43TU7000"
    std::string manufacturer;
    std::string ip;            // IPv4 of the device
    uint16_t port = 0;         // Cast: the CASTV2 port (8009, a group's own port); UPnP: the description's port
    // UPnP: the description and the control URLs (absolute).
    std::string location;
    std::string avTransportUrl;
    std::string renderingControlUrl;
    std::string connectionManagerUrl;
    // Browser: the paired remote device whose event stream carries the commands, the page's tab id and the audio
    // types its <audio> element plays.
    std::string remoteDevice;
    std::string tab;
    std::vector<std::string> accepts;
};

const char* kindName(Kind k);   // "Chromecast" / "DLNA" / "Sonos" / "Web" (brand names: not translated)

// ---- XML -------------------------------------------------------------------------------------------------------------

namespace xml {

struct Node {
    std::string name;                                         // local name (prefix dropped)
    std::string text;                                         // decoded character data directly inside, CDATA too
    std::vector<std::pair<std::string, std::string>> attrs;   // local names, decoded values
    std::vector<Node> children;

    const Node* child(std::string_view localName) const;      // first child of that name (case-sensitive)
    const Node* find(std::string_view localName) const;       // first descendant of that name, depth first
    std::string childText(std::string_view localName) const;  // trimmed text of child(), "" if none
    std::string attr(std::string_view localName) const;
};

// The root element of `doc`; nullopt when it is not well-formed enough (unbalanced tags, > 64 levels, > 2 MB).
std::optional<Node> parse(std::string_view doc);
// & < > " ' as entities.
std::string escape(std::string_view s);
// Character and the five named entity references decoded; unknown ones are kept as they are.
std::string decodeEntities(std::string_view s);

} // namespace xml

// ---- SSDP ------------------------------------------------------------------------------------------------------------

constexpr const char* kSsdpAddress = "239.255.255.250";
constexpr uint16_t kSsdpPort = 1900;
constexpr const char* kMediaRenderer = "urn:schemas-upnp-org:device:MediaRenderer:1";
constexpr const char* kZonePlayer = "urn:schemas-upnp-org:device:ZonePlayer:1";   // Sonos

std::string ssdpSearch(std::string_view searchTarget, int mxSeconds);

struct SsdpReply {
    std::string location;   // the description URL
    std::string st;         // search target answered
    std::string usn;        // "uuid:...::urn:..."
    std::string server;
    std::string uuid() const;   // the "uuid:..." part of the USN (lower case), "" if none
};
// An M-SEARCH answer ("HTTP/1.1 200 OK" + headers); nullopt for anything else (NOTIFY, garbage, no LOCATION).
std::optional<SsdpReply> parseSsdpReply(std::string_view datagram);

// ---- mDNS / DNS ------------------------------------------------------------------------------------------------------

constexpr const char* kMdnsAddress = "224.0.0.251";
constexpr uint16_t kMdnsPort = 5353;
constexpr const char* kCastService = "_googlecast._tcp.local";

// A one-question query (type PTR, class IN; `unicastResponse` sets the QU bit).
std::vector<uint8_t> dnsQuery(std::string_view name, uint16_t type = 12, bool unicastResponse = true, uint16_t id = 0);

struct DnsRecord {
    std::string name;            // owner name, lower case, no trailing dot ("salon-tv._googlecast._tcp.local")
    uint16_t type = 0;           // 1 A, 12 PTR, 16 TXT, 33 SRV
    uint32_t ttl = 0;
    std::string target;          // PTR: the instance; SRV: the host
    uint16_t port = 0;           // SRV
    std::string ip;              // A
    std::vector<std::string> txt;   // TXT: "key=value" strings
};
struct DnsMessage {
    uint16_t id = 0;
    bool response = false;
    std::vector<DnsRecord> records;   // answers, authorities and additionals in order
};
// nullopt when malformed (truncated, a compression loop, a name over 255 bytes).
std::optional<DnsMessage> parseDns(const uint8_t* data, size_t size);

// The Cast devices of one mDNS answer: every `_googlecast._tcp.local` instance with its SRV (host, port), TXT (id, fn,
// md, ca) and the host's A record; `sourceIp` stands in for a missing A record.
std::vector<Device> castDevicesFrom(const DnsMessage& m, const std::string& sourceIp);

// ---- UPnP ------------------------------------------------------------------------------------------------------------

constexpr const char* kAvTransport = "urn:schemas-upnp-org:service:AVTransport:1";
constexpr const char* kRenderingControl = "urn:schemas-upnp-org:service:RenderingControl:1";
constexpr const char* kConnectionManager = "urn:schemas-upnp-org:service:ConnectionManager:1";

// "http://192.168.1.5:1400/xml/x.xml" + "/MediaRenderer/AVTransport/Control" -> "http://192.168.1.5:1400/MediaRenderer/...";
// absolute references are kept, relative ones resolved against the base's directory.
std::string resolveUrl(std::string_view base, std::string_view ref);
// Host (IPv4 or name) and port of an http URL; false when it isn't one.
bool splitHttpUrl(std::string_view url, std::string& host, uint16_t& port, std::string& path);

// The renderer of a device description (the root device or an embedded one with an AVTransport service), with the
// control URLs resolved against URLBase / the description's own URL. nullopt without an AVTransport.
std::optional<Device> parseDescription(std::string_view xml, std::string_view location);

std::string soapEnvelope(std::string_view serviceType, std::string_view action,
                         const std::vector<std::pair<std::string, std::string>>& args);
struct SoapAnswer {
    bool ok = false;                 // an <actionResponse> came back
    int upnpError = 0;               // a fault's UPnPError errorCode (0 = none / not given)
    std::string fault;               // its errorDescription / faultstring
    std::vector<std::pair<std::string, std::string>> values;   // the response's out arguments
    std::string value(std::string_view name) const;
};
SoapAnswer parseSoapAnswer(std::string_view xml, std::string_view action);

struct TrackMeta {
    std::string title, artist, album;
    std::string coverUrl;
    int64_t durationMs = 0;          // 0 = unknown (no duration attribute)
    std::string url;                 // the res
    std::string protocolInfo;        // "http-get:*:audio/mp4:DLNA.ORG_OP=01;..."
    bool live = false;               // a radio station: audioBroadcast, no duration
};
// DIDL-Lite of one item (unescaped XML: soapEnvelope escapes it again as an argument).
std::string didlLite(const TrackMeta& m);
// The DLNA protocolInfo of a stream we serve: "http-get:*:<mime>:DLNA.ORG_PN=..;DLNA.ORG_OP=..;DLNA.ORG_CI=..;FLAGS".
// `seekable`: byte ranges work (OP=01); `transcoded`: CI=1.
std::string protocolInfoFor(std::string_view mime, bool seekable, bool transcoded);

// "1:02:03.500" / "0:00:07" -> ms; -1 for "NOT_IMPLEMENTED", "" and garbage.
int64_t parseUpnpTime(std::string_view s);
// ms -> "H:MM:SS" (fraction = with ".mmm").
std::string formatUpnpTime(int64_t ms, bool fraction = false);

// The MIME types of a GetProtocolInfo Sink list ("http-get:*:audio/mpeg:*,http-get:*:audio/mp4:DLNA.ORG_PN=..."),
// lower case, each once, parameters kept for audio/L16 ("audio/l16;rate=44100;channels=2" -> "audio/l16").
std::vector<std::string> sinkMimes(std::string_view sink);
// Whether `mime` (a stream's or a file's type) is among the renderer's sink types, with the usual aliases (audio/mp4 ~
// audio/x-m4a ~ audio/m4a, audio/mpeg ~ audio/mp3, audio/flac ~ audio/x-flac, audio/wav ~ audio/x-wav ~ audio/wave,
// audio/ogg ~ application/ogg ~ audio/x-ogg).
bool sinkAccepts(const std::vector<std::string>& sink, std::string_view mime);

// ---- CASTV2 ----------------------------------------------------------------------------------------------------------

constexpr uint16_t kCastPort = 8009;
constexpr const char* kNsConnection = "urn:x-cast:com.google.cast.tp.connection";
constexpr const char* kNsHeartbeat = "urn:x-cast:com.google.cast.tp.heartbeat";
constexpr const char* kNsReceiver = "urn:x-cast:com.google.cast.receiver";
constexpr const char* kNsMedia = "urn:x-cast:com.google.cast.media";
constexpr const char* kDefaultMediaReceiver = "CC1AD845";

struct CastMessage {
    std::string source = "sender-0";
    std::string destination = "receiver-0";
    std::string ns;
    std::string payload;      // payload_utf8 (JSON); payload_binary is kept here too with `binary` set
    bool binary = false;
};
std::string encodeCastMessage(const CastMessage& m);                  // protobuf bytes
std::optional<CastMessage> decodeCastMessage(std::string_view bytes);   // nullopt when malformed / required fields missing
std::string frameCastMessage(const CastMessage& m);                   // 4-byte big-endian length + protobuf

// Splits a byte stream into CastMessages (frames may arrive in pieces or several at once).
class CastFrameReader {
public:
    static constexpr size_t kMaxFrame = 1 << 20;
    void feed(const char* data, size_t size);
    // The next whole message; nullopt when more bytes are needed. A malformed or oversized frame sets failed().
    std::optional<CastMessage> next();
    bool failed() const { return failed_; }

private:
    std::string buf_;
    bool failed_ = false;
};

} // namespace st::app::cast
