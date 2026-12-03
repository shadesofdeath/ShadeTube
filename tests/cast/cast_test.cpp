// cast_test: cast to device's standalone parts (app/CastProtocol, CastNet, CastMedia, CastDiscovery, CastRenderer) and
// audio/MediaFeed.
//
//   xml       the tolerant XML reader: namespaces, entities, CDATA, comments, a BOM, malformed documents; escaping
//   ssdp      the M-SEARCH request, answers (and what isn't one), the USN's uuid
//   mdns      the PTR query's bytes; answers with name compression (PTR / SRV / TXT / A) -> Cast devices (TV, speaker,
//             group); a compression loop and truncated messages
//   upnp      device descriptions (a TV, a Sonos with its embedded renderer, URLBase, relative URLs, no AVTransport),
//             URL resolution, SOAP envelopes (DIDL-Lite escaped twice) and answers / faults, DIDL-Lite, times, the
//             sink protocol list and its MIME aliases, protocolInfo
//   castv2    CastMessage bytes (a known message), decoding, unknown fields, framing in pieces / together, oversized and
//             malformed frames
//   server    the media server on 127.0.0.1: GET / HEAD, ranges (a-b, a-, -n, unsatisfiable), unknown paths, keep-alive,
//             unpublish, the DLNA headers
//   feed      MediaFeed from a generated WAV file: the original bytes, WAV and L16 (byte order) with seeks anywhere
//   upnpmock  UpnpRenderer against an in-process mock renderer that fetches what it is given: connect (sink list,
//             volume), load + play with metadata, the device fetching the media, SetNext + the gapless advance, seek,
//             pause / play, volume, the end, an end only a late poll sees (still an end), a stop at the device (paused,
//             not ended), a refused format, a device that goes away (lost), close
//   player    the real player::Player with a fake RemoteOutput (local WAVs; this PC's volume 0): AutoMix is off while
//             casting (the usual prefetch window, crossfadeMs 0, a gapless move at the device, no AUTOMIX badge), queue
//             switches (an empty / paused queue stops the device, a playing one moves there at its own position,
//             deleting the active queue), the device lost (paused here at the same position) and moving back to it
//
//   cast_test discover [ms]      live and read-only: the interfaces, then the devices that answer SSDP / mDNS
//   cast_test castv2 <ip:port>   drives CastRenderer against an external CASTV2 mock (TLS): connect, launch, load,
//                                pause / play, seek, volume, the end, close (the receiver app stopped)
//
// Offline (127.0.0.1 only). Runs in a per-process temp folder (SHADETUBE_DATA_DIR points there too).
#include "app/CastDiscovery.h"
#include "app/CastMedia.h"
#include "app/CastNet.h"
#include "app/CastProtocol.h"
#include "app/CastRenderer.h"
#include "audio/MediaFeed.h"
#include "core/Dispatcher.h"
#include "core/Settings.h"
#include "player/Player.h"
#include "player/RemoteOutput.h"
#include "youtube/MatchService.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
using SockLen = int;
#else
#include "app/SocketCompat_linux.h"

#include <csignal>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace st::app::cast;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_dir;

static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Waits up to `ms` for `cond`.
static bool waitFor(const std::function<bool()>& cond, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (cond()) return true;
        sleepMs(20);
    }
    return cond();
}

// ---- xml --------------------------------------------------------------------------------------------------------------

static void testXml() {
    std::printf("xml:\n");
    {
        const auto r = xml::parse("\xEF\xBB\xBF<?xml version=\"1.0\"?>\r\n<!-- c --><!DOCTYPE x>\n"
                                  "<a:root xmlns:a=\"u\" k='v &amp; w'><a:b>one &lt;two&gt; &#65;&#x42;&#x20AC;</a:b>"
                                  "<c><![CDATA[<raw & text>]]></c><d/><e x=\"1\"/><!-- inner --><b>second</b></a:root>");
        CHECK(r.has_value());
        if (r) {
            CHECK(r->name == "root");
            CHECK(r->attr("k") == "v & w");
            CHECK(r->childText("b") == "one <two> AB\xE2\x82\xAC");   // the first <b>
            CHECK(r->childText("c") == "<raw & text>");
            CHECK(r->child("d") && r->child("d")->children.empty());
            CHECK(r->child("e") && r->child("e")->attr("x") == "1");
            CHECK(r->children.size() == 5);
            CHECK(r->find("e") != nullptr && r->find("zz") == nullptr);
        }
    }
    {
        const auto r = xml::parse("<a><b><c>deep</c></b></a>");
        CHECK(r && r->find("c") && r->find("c")->text == "deep");
    }
    CHECK(!xml::parse("<a><b></a>"));            // unbalanced
    CHECK(!xml::parse("<a>"));                   // unterminated
    CHECK(!xml::parse("no xml"));
    CHECK(!xml::parse("<a x=1/>"));              // unquoted attribute
    {
        std::string deep;
        for (int i = 0; i < 80; ++i) deep += "<x>";
        for (int i = 0; i < 80; ++i) deep += "</x>";
        CHECK(!xml::parse(deep));                // too deep
    }
    CHECK(xml::escape("a&b<c>\"d'e") == "a&amp;b&lt;c&gt;&quot;d&apos;e");
    CHECK(xml::escape(std::string("x\x01y\tz")) == "xy\tz");   // control characters dropped
    CHECK(xml::decodeEntities("&lt;&gt;&amp;&quot;&apos;&#246;&#xF6;&unknown;&") == "<>&\"'\xC3\xB6\xC3\xB6&unknown;&");
    CHECK(xml::decodeEntities(xml::escape("Tom & Jerry <Live> \"x\"")) == "Tom & Jerry <Live> \"x\"");
}

// ---- ssdp -------------------------------------------------------------------------------------------------------------

static void testSsdp() {
    std::printf("ssdp:\n");
    const std::string q = ssdpSearch(kMediaRenderer, 2);
    CHECK(q.rfind("M-SEARCH * HTTP/1.1\r\n", 0) == 0);
    CHECK(q.find("HOST: 239.255.255.250:1900\r\n") != std::string::npos);
    CHECK(q.find("MAN: \"ssdp:discover\"\r\n") != std::string::npos);
    CHECK(q.find("MX: 2\r\n") != std::string::npos);
    CHECK(q.find("ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n") != std::string::npos);
    CHECK(q.size() > 4 && q.compare(q.size() - 4, 4, "\r\n\r\n") == 0);
    CHECK(ssdpSearch(kZonePlayer, 9).find("MX: 5\r\n") != std::string::npos);   // clamped

    const auto r = parseSsdpReply("HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\n"
                                  "location:  http://192.168.1.20:9197/dmr \r\nSERVER: Linux/4.1 UPnP/1.0 Samsung\r\n"
                                  "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n"
                                  "USN: uuid:1234-ABCD::urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n");
    CHECK(r.has_value());
    if (r) {
        CHECK(r->location == "http://192.168.1.20:9197/dmr");
        CHECK(r->st == kMediaRenderer);
        CHECK(r->uuid() == "uuid:1234-abcd");
        CHECK(r->server.find("Samsung") != std::string::npos);
    }
    CHECK(!parseSsdpReply("NOTIFY * HTTP/1.1\r\nLOCATION: http://x/\r\n\r\n"));
    CHECK(!parseSsdpReply("HTTP/1.1 200 OK\r\nST: x\r\n\r\n"));                       // no LOCATION
    CHECK(!parseSsdpReply("HTTP/1.1 200 OK\r\nLOCATION: https://x/d.xml\r\n\r\n"));     // not http
    CHECK(!parseSsdpReply("garbage"));
    SsdpReply noUsn;
    CHECK(noUsn.uuid().empty());
}

// ---- mdns -------------------------------------------------------------------------------------------------------------

namespace {

struct DnsBuilder {
    std::vector<uint8_t> b;
    void u16(uint16_t v) {
        b.push_back(static_cast<uint8_t>(v >> 8));
        b.push_back(static_cast<uint8_t>(v));
    }
    void u32(uint32_t v) {
        u16(static_cast<uint16_t>(v >> 16));
        u16(static_cast<uint16_t>(v));
    }
    // Labels of `name` (dot separated), then a pointer to `tail` (or the root).
    size_t name(const std::string& n, int tail = -1) {
        const size_t at = b.size();
        size_t s = 0;
        while (s < n.size()) {
            size_t d = n.find('.', s);
            if (d == std::string::npos) d = n.size();
            b.push_back(static_cast<uint8_t>(d - s));
            b.insert(b.end(), n.begin() + s, n.begin() + d);
            s = d + 1;
        }
        if (tail >= 0) {
            b.push_back(static_cast<uint8_t>(0xC0 | (tail >> 8)));
            b.push_back(static_cast<uint8_t>(tail));
        } else {
            b.push_back(0);
        }
        return at;
    }
    void ptr(size_t at) {
        b.push_back(static_cast<uint8_t>(0xC0 | (at >> 8)));
        b.push_back(static_cast<uint8_t>(at));
    }
    size_t rdStart() {   // reserves the rdlength, returns where it is
        const size_t at = b.size();
        u16(0);
        return at;
    }
    void rdEnd(size_t at) {
        const size_t len = b.size() - at - 2;
        b[at] = static_cast<uint8_t>(len >> 8);
        b[at + 1] = static_cast<uint8_t>(len);
    }
};

// One Cast instance: PTR (answer) + TXT + SRV + A (additionals).
void castInstance(DnsBuilder& d, size_t serviceAt, const std::string& label, const std::vector<std::string>& txt,
                  const std::string& host, uint16_t port, const uint8_t ip[4], size_t& instanceAt) {
    // PTR
    d.ptr(serviceAt);
    d.u16(12);
    d.u16(1);
    d.u32(120);
    size_t rd = d.rdStart();
    instanceAt = d.name(label, static_cast<int>(serviceAt));
    d.rdEnd(rd);
    // TXT
    d.ptr(instanceAt);
    d.u16(16);
    d.u16(0x8001);
    d.u32(4500);
    rd = d.rdStart();
    for (const auto& t : txt) {
        d.b.push_back(static_cast<uint8_t>(t.size()));
        d.b.insert(d.b.end(), t.begin(), t.end());
    }
    d.rdEnd(rd);
    // SRV
    d.ptr(instanceAt);
    d.u16(33);
    d.u16(0x8001);
    d.u32(120);
    rd = d.rdStart();
    d.u16(0);
    d.u16(0);
    d.u16(port);
    const size_t hostAt = d.name(host);
    d.rdEnd(rd);
    // A
    d.ptr(hostAt);
    d.u16(1);
    d.u16(0x8001);
    d.u32(120);
    rd = d.rdStart();
    d.b.insert(d.b.end(), ip, ip + 4);
    d.rdEnd(rd);
}

} // namespace

static void testMdns() {
    std::printf("mdns:\n");
    {
        const auto q = dnsQuery(kCastService);
        const uint8_t expect[] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 11, '_', 'g', 'o', 'o', 'g', 'l', 'e', 'c', 'a', 's', 't',
                                  4, '_', 't', 'c', 'p', 5, 'l', 'o', 'c', 'a', 'l', 0, 0, 12, 0x80, 1};
        CHECK(q.size() == sizeof expect && std::memcmp(q.data(), expect, sizeof expect) == 0);
        const auto m = parseDns(q.data(), q.size());
        CHECK(m && !m->response && m->records.empty());
    }
    // A response with three instances: a TV, a speaker (no A record: the sender's address), a group on its own port.
    DnsBuilder d;
    d.u16(0);
    d.u16(0x8400);
    d.u16(0);
    d.u16(3);   // answers: 3 PTR
    d.u16(0);
    d.u16(0);   // additionals counted below (patched)
    const size_t service = d.name("_googlecast._tcp.local");
    // The question section is empty, so `service` is a name inside the first answer... build it as an answer owner
    // instead: rewind and lay the records out properly.
    d.b.resize(12);
    std::vector<uint8_t> body;
    // First record: PTR owner spelled out (later ones point at it).
    DnsBuilder r;
    r.b.assign(d.b.begin(), d.b.end());
    const size_t svc = r.name("_googlecast._tcp.local");
    r.u16(12);
    r.u16(1);
    r.u32(120);
    size_t rd = r.rdStart();
    const size_t inst1 = r.name("Chromecast-abc123", static_cast<int>(svc));
    r.rdEnd(rd);
    // TXT / SRV / A of the first one
    {
        r.ptr(inst1);
        r.u16(16);
        r.u16(0x8001);
        r.u32(4500);
        rd = r.rdStart();
        for (std::string t : {"id=ABC123", "fn=Salon TV", "md=Chromecast", "ca=4101", "flag"}) {
            r.b.push_back(static_cast<uint8_t>(t.size()));
            r.b.insert(r.b.end(), t.begin(), t.end());
        }
        r.rdEnd(rd);
        r.ptr(inst1);
        r.u16(33);
        r.u16(0x8001);
        r.u32(120);
        rd = r.rdStart();
        r.u16(0);
        r.u16(0);
        r.u16(8009);
        const size_t host = r.name("abc123.local");
        r.rdEnd(rd);
        r.ptr(host);
        r.u16(1);
        r.u16(0x8001);
        r.u32(120);
        rd = r.rdStart();
        for (int v : {192, 168, 1, 50}) r.b.push_back(static_cast<uint8_t>(v));
        r.rdEnd(rd);
    }
    const uint8_t ipGroup[4] = {192, 168, 1, 51};
    size_t inst2 = 0, inst3 = 0;
    castInstance(r, svc, "Google-Nest-Mini-def456", {"id=def456", "fn=Mutfak", "md=Google Nest Mini", "ca=2052"}, "def456.local", 8009,
                 ipGroup, inst2);
    // The speaker's A record is dropped below (the sender's address stands in): rebuild without it is complex, so the
    // third instance is a group with its own port, and the second keeps its A record.
    castInstance(r, svc, "Google-Cast-Group-777", {"id=777", "fn=Ev", "md=Google Cast Group", "ca=4100"}, "ggg.local", 32187, ipGroup,
                 inst3);
    // Counts: 3 PTR answers + 1+? additionals: all records after the first are counted as answers / additionals in
    // order; parseDns reads an + ns + ar records sequentially.
    const uint16_t total = 4 + 4 + 4;
    r.b[6] = 0;
    r.b[7] = 3;
    r.b[10] = static_cast<uint8_t>((total - 3) >> 8);
    r.b[11] = static_cast<uint8_t>(total - 3);
    const auto m = parseDns(r.b.data(), r.b.size());
    CHECK(m.has_value());
    if (m) {
        CHECK(m->response);
        CHECK(m->records.size() == total);
        const auto devices = castDevicesFrom(*m, "192.168.1.99");
        CHECK(devices.size() == 3);
        if (devices.size() == 3) {
            CHECK(devices[0].id == "cast:abc123");
            CHECK(devices[0].name == "Salon TV");
            CHECK(devices[0].model == "Chromecast");
            CHECK(devices[0].ip == "192.168.1.50");
            CHECK(devices[0].port == 8009);
            CHECK(devices[0].kind == Kind::Cast);
            CHECK(devices[0].look == Look::Tv);
            CHECK(devices[1].name == "Mutfak" && devices[1].look == Look::Speaker && devices[1].ip == "192.168.1.51");
            CHECK(devices[2].name == "Ev" && devices[2].look == Look::Group && devices[2].port == 32187);
        }
    }
    // Without SRV / A: the instance name and the sender's address.
    {
        DnsBuilder s;
        s.u16(0);
        s.u16(0x8400);
        s.u16(0);
        s.u16(1);
        s.u16(0);
        s.u16(0);
        const size_t sv = s.name("_googlecast._tcp.local");
        s.u16(12);
        s.u16(1);
        s.u32(120);
        const size_t rr = s.rdStart();
        s.name("Chromecast-Ultra-99ff", static_cast<int>(sv));
        s.rdEnd(rr);
        const auto mm = parseDns(s.b.data(), s.b.size());
        CHECK(mm.has_value());
        if (mm) {
            const auto dv = castDevicesFrom(*mm, "10.0.0.7");
            CHECK(dv.size() == 1 && dv[0].ip == "10.0.0.7" && dv[0].id == "cast:99ff" && dv[0].name == "chromecast-ultra-99ff");
            CHECK(castDevicesFrom(*mm, "").empty());   // no address at all: left out
        }
    }
    // A compression loop, a pointer past the end, truncation.
    {
        std::vector<uint8_t> loop = {0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0xC0, 12, 0, 12, 0, 1, 0, 0, 0, 1, 0, 0};
        CHECK(!parseDns(loop.data(), loop.size()));
        std::vector<uint8_t> past = {0, 0, 0x84, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0xC0, 200, 0, 12, 0, 1, 0, 0, 0, 1, 0, 0};
        CHECK(!parseDns(past.data(), past.size()));
        auto cut = r.b;
        cut.resize(cut.size() - 3);
        CHECK(!parseDns(cut.data(), cut.size()));
        CHECK(!parseDns(r.b.data(), 5));
    }
    (void)service;
    (void)body;
}

// ---- upnp -------------------------------------------------------------------------------------------------------------

static const char* kTvDescription = R"(<?xml version="1.0"?>
<root xmlns="urn:schemas-upnp-org:device-1-0" xmlns:dlna="urn:schemas-dlna-org:device-1-0">
 <specVersion><major>1</major><minor>0</minor></specVersion>
 <device>
  <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>
  <friendlyName>[TV] Salon &amp; Mutfak</friendlyName>
  <manufacturer>Samsung Electronics</manufacturer>
  <modelName>UE43TU7000</modelName>
  <UDN>uuid:1234-ABCD</UDN>
  <serviceList>
   <service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>
    <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId><controlURL>/upnp/control/RenderingControl1</controlURL></service>
   <service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>
    <controlURL>upnp/control/ConnectionManager1</controlURL></service>
   <service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>
    <controlURL> /upnp/control/AVTransport1 </controlURL></service>
  </serviceList>
 </device>
</root>)";

static const char* kSonosDescription = R"(<?xml version="1.0" encoding="utf-8"?>
<root xmlns="urn:schemas-upnp-org:device-1-0">
 <device>
  <deviceType>urn:schemas-upnp-org:device:ZonePlayer:1</deviceType>
  <friendlyName>192.168.1.30 - Sonos One - RINCON_XYZ01400</friendlyName>
  <manufacturer>Sonos, Inc.</manufacturer>
  <modelName>Sonos One</modelName>
  <roomName>Mutfak</roomName>
  <UDN>uuid:RINCON_XYZ01400</UDN>
  <serviceList><service><serviceType>urn:schemas-upnp-org:service:AlarmClock:1</serviceType>
   <controlURL>/AlarmClock/Control</controlURL></service></serviceList>
  <deviceList>
   <device><deviceType>urn:schemas-upnp-org:device:MediaServer:1</deviceType>
    <serviceList><service><serviceType>urn:schemas-upnp-org:service:ContentDirectory:1</serviceType>
     <controlURL>/MediaServer/ContentDirectory/Control</controlURL></service></serviceList></device>
   <device><deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><UDN>uuid:RINCON_XYZ01400_MR</UDN>
    <serviceList>
     <service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>
      <controlURL>/MediaRenderer/RenderingControl/Control</controlURL></service>
     <service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>
      <controlURL>/MediaRenderer/ConnectionManager/Control</controlURL></service>
     <service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>
      <controlURL>/MediaRenderer/AVTransport/Control</controlURL></service>
    </serviceList></device>
  </deviceList>
 </device>
</root>)";

static void testUpnp() {
    std::printf("upnp:\n");
    CHECK(resolveUrl("http://192.168.1.5:1400/xml/x.xml", "/MediaRenderer/AV") == "http://192.168.1.5:1400/MediaRenderer/AV");
    CHECK(resolveUrl("http://192.168.1.5:1400/xml/x.xml", "ctl/av") == "http://192.168.1.5:1400/xml/ctl/av");
    CHECK(resolveUrl("http://192.168.1.5:1400/xml/x.xml?a=/b", "ctl") == "http://192.168.1.5:1400/xml/ctl");
    CHECK(resolveUrl("http://192.168.1.5:1400", "ctl") == "http://192.168.1.5:1400/ctl");
    CHECK(resolveUrl("http://a/b", "http://c:9/d") == "http://c:9/d");
    {
        std::string host, path;
        uint16_t port = 0;
        CHECK(splitHttpUrl("http://192.168.1.5:1400/a/b?c", host, port, path) && host == "192.168.1.5" && port == 1400 && path == "/a/b?c");
        CHECK(splitHttpUrl("HTTP://tv.local", host, port, path) && host == "tv.local" && port == 80 && path == "/");
        CHECK(!splitHttpUrl("https://x/", host, port, path));
        CHECK(!splitHttpUrl("http://x:99999/", host, port, path));
        CHECK(!splitHttpUrl("http://:80/", host, port, path));
    }
    {
        const auto d = parseDescription(kTvDescription, "http://192.168.1.20:9197/dmr");
        CHECK(d.has_value());
        if (d) {
            CHECK(d->id == "upnp:1234-abcd");
            CHECK(d->name == "[TV] Salon & Mutfak");
            CHECK(d->kind == Kind::Dlna && d->look == Look::Tv);
            CHECK(d->manufacturer == "Samsung Electronics" && d->model == "UE43TU7000");
            CHECK(d->ip == "192.168.1.20" && d->port == 9197);
            CHECK(d->avTransportUrl == "http://192.168.1.20:9197/upnp/control/AVTransport1");
            CHECK(d->renderingControlUrl == "http://192.168.1.20:9197/upnp/control/RenderingControl1");
            CHECK(d->connectionManagerUrl == "http://192.168.1.20:9197/upnp/control/ConnectionManager1");
        }
    }
    {
        const auto d = parseDescription(kSonosDescription, "http://192.168.1.30:1400/xml/device_description.xml");
        CHECK(d.has_value());
        if (d) {
            CHECK(d->kind == Kind::Sonos && d->look == Look::Speaker);
            CHECK(d->name == "Mutfak");
            CHECK(d->id == "upnp:rincon_xyz01400");
            CHECK(d->avTransportUrl == "http://192.168.1.30:1400/MediaRenderer/AVTransport/Control");
            CHECK(d->renderingControlUrl == "http://192.168.1.30:1400/MediaRenderer/RenderingControl/Control");
        }
    }
    {
        const std::string withBase = R"(<root><URLBase>http://10.0.0.5:8080/base/</URLBase><device><friendlyName>Receiver</friendlyName>
            <manufacturer>Denon</manufacturer><modelName>AVR-X1700H</modelName><UDN>uuid:d</UDN><serviceList><service>
            <serviceType>urn:schemas-upnp-org:service:AVTransport:3</serviceType><controlURL>ctl/av</controlURL></service>
            </serviceList></device></root>)";
        const auto d = parseDescription(withBase, "http://10.0.0.5:60006/desc.xml");
        CHECK(d && d->avTransportUrl == "http://10.0.0.5:8080/base/ctl/av" && d->look == Look::Speaker);
        CHECK(d && d->renderingControlUrl.empty() && d->connectionManagerUrl.empty());
    }
    CHECK(!parseDescription(R"(<root><device><friendlyName>NAS</friendlyName><serviceList><service><serviceType>urn:schemas-upnp-org:service:ContentDirectory:1</serviceType><controlURL>/cd</controlURL></service></serviceList></device></root>)",
                            "http://10.0.0.9/d.xml"));
    CHECK(!parseDescription("<html>nope</html>", "http://x/"));

    // DIDL-Lite inside a SOAP argument: escaped twice on the wire, once after the envelope is read.
    TrackMeta meta;
    meta.title = "Tom & Jerry <Live>";
    meta.artist = "A \"quoted\" artist";
    meta.album = "Ç ğ ş ü";
    meta.coverUrl = "http://192.168.1.2:5000/tok/3.jpg?a=1&b=2";
    meta.durationMs = 205'000;
    meta.url = "http://192.168.1.2:5000/tok/2.m4a";
    meta.protocolInfo = protocolInfoFor("audio/mp4", true, false);
    CHECK(meta.protocolInfo == "http-get:*:audio/mp4:DLNA.ORG_PN=AAC_ISO;DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000");
    CHECK(protocolInfoFor("audio/L16;rate=44100;channels=2", true, true).find(":DLNA.ORG_PN=LPCM;DLNA.ORG_OP=01;DLNA.ORG_CI=1;") != std::string::npos);
    CHECK(protocolInfoFor("audio/mpeg", false, false).find("DLNA.ORG_PN=MP3;DLNA.ORG_OP=00;") != std::string::npos);
    const std::string didl = didlLite(meta);
    const std::string env = soapEnvelope(kAvTransport, "SetAVTransportURI",
                                         {{"InstanceID", "0"}, {"CurrentURI", meta.url}, {"CurrentURIMetaData", didl}});
    CHECK(env.find("<u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">") != std::string::npos);
    CHECK(env.find("&lt;DIDL-Lite") != std::string::npos);
    CHECK(env.find("Tom &amp;amp; Jerry &amp;lt;Live&amp;gt;") != std::string::npos);
    CHECK(env.find("<DIDL-Lite") == std::string::npos);
    {
        const auto e = xml::parse(env);
        CHECK(e.has_value());
        const xml::Node* call = e ? e->find("SetAVTransportURI") : nullptr;
        CHECK(call && call->childText("CurrentURIMetaData") == didl);
        CHECK(call && call->childText("InstanceID") == "0");
        const auto dl = xml::parse(didl);
        CHECK(dl.has_value());
        const xml::Node* item = dl ? dl->child("item") : nullptr;
        CHECK(item != nullptr);
        if (item) {
            CHECK(item->childText("title") == "Tom & Jerry <Live>");
            CHECK(item->childText("creator") == "A \"quoted\" artist");
            CHECK(item->childText("artist") == "A \"quoted\" artist");
            CHECK(item->childText("album") == "Ç ğ ş ü");
            CHECK(item->childText("albumArtURI") == meta.coverUrl);
            CHECK(item->childText("class") == "object.item.audioItem.musicTrack");
            const xml::Node* res = item->child("res");
            CHECK(res && res->text == meta.url && res->attr("duration") == "0:03:25.000" && res->attr("protocolInfo") == meta.protocolInfo);
        }
        TrackMeta live = meta;
        live.live = true;
        const std::string ld = didlLite(live);
        CHECK(ld.find("audioBroadcast") != std::string::npos && ld.find("duration=") == std::string::npos);
    }
    {
        const auto a = parseSoapAnswer(R"(<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>
            <u:GetPositionInfoResponse xmlns:u="urn:schemas-upnp-org:service:AVTransport:1"><Track>1</Track>
            <TrackDuration>0:03:25</TrackDuration><TrackMetaData>&lt;DIDL-Lite/&gt;</TrackMetaData>
            <TrackURI>http://x/1.mp3?a=1&amp;b=2</TrackURI><RelTime>0:01:02</RelTime></u:GetPositionInfoResponse></s:Body></s:Envelope>)",
                                       "GetPositionInfo");
        CHECK(a.ok && a.upnpError == 0);
        CHECK(a.value("TrackDuration") == "0:03:25" && a.value("RelTime") == "0:01:02");
        CHECK(a.value("TrackURI") == "http://x/1.mp3?a=1&b=2" && a.value("TrackMetaData") == "<DIDL-Lite/>");
        CHECK(a.value("Missing").empty());
    }
    {
        const auto a = parseSoapAnswer(R"(<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body><s:Fault>
            <faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns="urn:schemas-upnp-org:control-1-0">
            <errorCode>714</errorCode><errorDescription>Illegal MIME-type</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>)",
                                       "SetAVTransportURI");
        CHECK(!a.ok && a.upnpError == 714 && a.fault == "Illegal MIME-type");
        const auto b = parseSoapAnswer("<s:Envelope><s:Body><s:Fault><faultstring>Bad</faultstring></s:Fault></s:Body></s:Envelope>", "Play");
        CHECK(!b.ok && b.upnpError == 0 && b.fault == "Bad");
        CHECK(!parseSoapAnswer("", "Play").ok);
        CHECK(!parseSoapAnswer("<a><b/></a>", "Play").ok);
    }
    CHECK(parseUpnpTime("0:03:25") == 205'000);
    CHECK(parseUpnpTime("1:02:03.500") == 3'723'500);
    CHECK(parseUpnpTime("00:00:07.05") == 7'050);
    CHECK(parseUpnpTime("3:25") == 205'000);
    CHECK(parseUpnpTime(" 12 ") == 12'000);
    CHECK(parseUpnpTime("NOT_IMPLEMENTED") == -1);
    CHECK(parseUpnpTime("") == -1);
    CHECK(parseUpnpTime("1:2:3:4") == -1);
    CHECK(parseUpnpTime("-1:00") == -1);
    CHECK(formatUpnpTime(3'723'500) == "1:02:03");
    CHECK(formatUpnpTime(3'723'500, true) == "1:02:03.500");
    CHECK(formatUpnpTime(-5) == "0:00:00");
    for (int64_t ms : {0LL, 999LL, 61'000LL, 3'600'000LL, 7'322'000LL}) CHECK(parseUpnpTime(formatUpnpTime(ms)) == ms / 1000 * 1000);

    const auto sink = sinkMimes("http-get:*:audio/mpeg:*,http-get:*:audio/mp4:DLNA.ORG_PN=AAC_ISO,http-get:*:audio/L16;rate=44100;channels=2:*,"
                                "rtsp-rtp-udp:*:audio/x-ms-wma:*,  http-get:*:AUDIO/X-FLAC:* ,http-get:*:audio/mpeg:DLNA.ORG_PN=MP3,"
                                "http-get:*:*:*,garbage,http-get:*:application/ogg:*");
    CHECK((sink == std::vector<std::string>{"audio/mpeg", "audio/mp4", "audio/l16", "audio/x-flac", "application/ogg"}));
    CHECK(sinkAccepts(sink, "audio/x-m4a"));
    CHECK(sinkAccepts(sink, "audio/mp4; codecs=\"mp4a.40.2\""));
    CHECK(sinkAccepts(sink, "audio/mp3"));
    CHECK(sinkAccepts(sink, "audio/flac"));
    CHECK(sinkAccepts(sink, "audio/ogg"));
    CHECK(!sinkAccepts(sink, "audio/webm"));
    CHECK(!sinkAccepts(sink, "audio/wav"));
    CHECK(sinkAccepts({"audio/x-wav"}, "audio/wav"));
    CHECK(!sinkAccepts({}, "audio/mpeg"));
}

// ---- castv2 -----------------------------------------------------------------------------------------------------------

static void testCastV2() {
    std::printf("castv2:\n");
    CastMessage ping;
    ping.ns = kNsHeartbeat;
    ping.payload = "{\"type\":\"PING\"}";
    const std::string bytes = encodeCastMessage(ping);
    std::string expect;
    expect += std::string("\x08\x00", 2);   // protocol_version CASTV2_1_0
    expect += "\x12\x08sender-0";
    expect += "\x1a\x0areceiver-0";
    expect += "\x22\x27";
    expect += kNsHeartbeat;
    expect += std::string("\x28\x00", 2);   // payload_type STRING
    expect += "\x32\x0f{\"type\":\"PING\"}";
    CHECK(bytes == expect);
    {
        const auto m = decodeCastMessage(bytes);
        CHECK(m && m->source == "sender-0" && m->destination == "receiver-0" && m->ns == kNsHeartbeat && m->payload == ping.payload && !m->binary);
    }
    {   // a long payload (two-byte varint length), a binary one, unknown fields skipped
        CastMessage big;
        big.source = "client-17";
        big.destination = "web-5";
        big.ns = kNsMedia;
        big.payload = std::string(300, 'x');
        auto m = decodeCastMessage(encodeCastMessage(big));
        CHECK(m && m->payload.size() == 300 && m->source == "client-17" && m->destination == "web-5");
        CastMessage bin = big;
        bin.binary = true;
        bin.payload = std::string("\x00\x01\x02", 3);
        m = decodeCastMessage(encodeCastMessage(bin));
        CHECK(m && m->binary && m->payload == bin.payload);
        std::string extra = encodeCastMessage(ping) + std::string("\x48\x96\x01", 3) + std::string("\x55\x01\x02\x03\x04", 5);
        m = decodeCastMessage(extra);
        CHECK(m && m->payload == ping.payload);
    }
    CHECK(!decodeCastMessage(bytes.substr(0, bytes.size() - 3)));     // truncated payload
    CHECK(!decodeCastMessage(std::string("\x08\x00\x12\x08sender-0", 11)));   // required fields missing
    CHECK(!decodeCastMessage(std::string("\x0b", 1)));                // wire type 3
    {
        CastFrameReader r;
        const std::string f = frameCastMessage(ping);
        CHECK(f.size() == bytes.size() + 4 && static_cast<uint8_t>(f[3]) == bytes.size() && f[0] == 0);
        for (size_t i = 0; i + 1 < f.size(); ++i) {
            r.feed(&f[i], 1);
            CHECK(!r.next());
        }
        r.feed(&f[f.size() - 1], 1);
        auto m = r.next();
        CHECK(m && m->payload == ping.payload);
        CHECK(!r.next() && !r.failed());
        CastMessage second = ping;
        second.payload = "{\"type\":\"PONG\"}";
        const std::string two = frameCastMessage(ping) + frameCastMessage(second);
        r.feed(two.data(), two.size());
        m = r.next();
        CHECK(m && m->payload == ping.payload);
        m = r.next();
        CHECK(m && m->payload == second.payload);
        CHECK(!r.next());
    }
    {
        CastFrameReader r;
        const char huge[4] = {0, 0x20, 0, 0};
        r.feed(huge, 4);
        CHECK(!r.next() && r.failed());
        CastFrameReader bad;
        const std::string junk = std::string("\x00\x00\x00\x03", 4) + "\x0b\x0b\x0b";
        bad.feed(junk.data(), junk.size());
        CHECK(!bad.next() && bad.failed());
    }
}

// ---- media server -----------------------------------------------------------------------------------------------------

// A raw request on an open socket; returns the whole response (head + body of Content-Length).
static std::string rawExchange(SOCKET s, const std::string& req) {
    send(s, req.data(), static_cast<int>(req.size()), 0);
    std::string in;
    char buf[8192];
    size_t headEnd = std::string::npos;
    size_t want = 0;
    for (;;) {
        if (headEnd == std::string::npos && (headEnd = in.find("\r\n\r\n")) != std::string::npos) {
            const size_t cl = in.find("Content-Length: ");
            want = headEnd + 4 + (cl != std::string::npos && cl < headEnd ? std::strtoull(in.c_str() + cl + 16, nullptr, 10) : 0);
            if (req.rfind("HEAD", 0) == 0) want = headEnd + 4;
        }
        if (headEnd != std::string::npos && in.size() >= want) break;
        const int n = recv(s, buf, sizeof buf, 0);
        if (n <= 0) break;
        in.append(buf, static_cast<size_t>(n));
    }
    return in;
}

static void testServer() {
    std::printf("server:\n");
    WinsockScope wsa;
    MediaServer server;
    std::vector<MediaServer::Request> log;
    std::mutex logMu;
    server.onRequest = [&](const MediaServer::Request& r) {
        std::lock_guard lock(logMu);
        log.push_back(r);
    };
    std::string err;
    CHECK(server.start("127.0.0.1", 0, {}, &err));
    CHECK(server.running() && server.port() > 0 && server.host() == "127.0.0.1");
    std::string data;
    for (int i = 0; i < 100'000; ++i) data += static_cast<char>('a' + i % 26);
    const std::string url = server.publish(std::make_shared<BytesResource>(data, "audio/mpeg"), "mp3");
    CHECK(url.rfind("http://127.0.0.1:" + std::to_string(server.port()) + "/", 0) == 0);
    CHECK(url.size() > 40 && url.substr(url.size() - 6) == "/1.mp3");
    CHECK(server.published() == 1);

    auto r = httpRequest("GET", url);
    CHECK(r.status == 200 && r.body == data);
    CHECK(r.header("content-type") == "audio/mpeg");
    CHECK(r.header("accept-ranges") == "bytes");
    CHECK(r.header("transfermode.dlna.org") == "Streaming");
    CHECK(r.header("contentfeatures.dlna.org") == "DLNA.ORG_PN=MP3;DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000");
    CHECK(r.header("access-control-allow-origin") == "*");
    r = httpRequest("GET", url, {{"Range", "bytes=10-19"}});
    CHECK(r.status == 206 && r.body == data.substr(10, 10) && r.header("content-range") == "bytes 10-19/100000");
    r = httpRequest("GET", url, {{"Range", "bytes=99990-"}});
    CHECK(r.status == 206 && r.body == data.substr(99990) && r.header("content-range") == "bytes 99990-99999/100000");
    r = httpRequest("GET", url, {{"Range", "bytes=-5"}});
    CHECK(r.status == 206 && r.body == data.substr(99995));
    r = httpRequest("GET", url, {{"Range", "bytes=50-200000"}});
    CHECK(r.status == 206 && r.body == data.substr(50) && r.header("content-range") == "bytes 50-99999/100000");
    r = httpRequest("GET", url, {{"Range", "bytes=100000-"}});
    CHECK(r.status == 416 && r.header("content-range") == "bytes */100000");
    r = httpRequest("GET", url, {{"Range", "items=0-5"}});   // unknown unit: everything
    CHECK(r.status == 200 && r.body.size() == data.size());
    r = httpRequest("HEAD", url);
    CHECK(r.status == 200 && r.header("content-length") == "100000" && r.body.empty());
    r = httpRequest("GET", url.substr(0, url.size() - 5) + "2.mp3");
    CHECK(r.status == 404);
    r = httpRequest("GET", "http://127.0.0.1:" + std::to_string(server.port()) + "/1.mp3");
    CHECK(r.status == 404);   // no token, no file
    r = httpRequest("POST", url, {}, "x");
    CHECK(r.status == 405);
    // Keep-alive: two requests on one connection, the second with a range.
    {
        SOCKET s = static_cast<SOCKET>(tcpConnect("127.0.0.1", server.port(), 2000));
        CHECK(s != INVALID_SOCKET);
        const std::string path = url.substr(url.find('/', 8));
        std::string a = rawExchange(s, "GET " + path + " HTTP/1.1\r\nHost: x\r\nRange: bytes=0-3\r\n\r\n");
        CHECK(a.rfind("HTTP/1.1 206", 0) == 0 && a.find("Connection: keep-alive") != std::string::npos && a.substr(a.size() - 4) == "abcd");
        std::string b = rawExchange(s, "HEAD " + path + " HTTP/1.1\r\nHost: x\r\ngetcontentFeatures.dlna.org: 1\r\n\r\n");
        CHECK(b.rfind("HTTP/1.1 200", 0) == 0 && b.find("Content-Length: 100000") != std::string::npos);
        std::string c = rawExchange(s, "OPTIONS " + path + " HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(c.rfind("HTTP/1.1 204", 0) == 0 && c.find("Access-Control-Allow-Headers: Range") != std::string::npos);
        closesocket(s);
    }
    // A second item; retainOnly drops the first.
    const std::string url2 = server.publish(std::make_shared<BytesResource>("PNGDATA", "image/png"), "png");
    CHECK(url2.substr(url2.size() - 6) == "/2.png");
    server.retainOnly({url2});
    CHECK(server.published() == 1);
    CHECK(httpRequest("GET", url).status == 404);
    r = httpRequest("GET", url2);
    CHECK(r.status == 200 && r.body == "PNGDATA" && r.header("content-type") == "image/png");
    server.unpublish(url2);
    CHECK(server.published() == 0 && httpRequest("GET", url2).status == 404);
    {
        std::lock_guard lock(logMu);
        CHECK(log.size() >= 12);
        CHECK(!log.empty() && log.front().peer == "127.0.0.1" && log.front().status == 200 && log.front().bytes == 100'000);
    }
    server.stop();
    CHECK(!server.running());
    CHECK(httpRequest("GET", url2, {}, {}, 800).status == 0);
    // A second server: another token, the same paths are not served.
    MediaServer other;
    CHECK(other.start("127.0.0.1"));
    const std::string url3 = other.publish(std::make_shared<BytesResource>("x", "audio/mpeg"), "mp3");
    CHECK(url3.substr(url3.find('/', 8)) != url.substr(url.find('/', 8)));
    other.stop();
    // A bad address.
    MediaServer bad;
    CHECK(!bad.start("300.1.1.1", 0, {}, &err) && !err.empty());
}

// ---- media feed --------------------------------------------------------------------------------------------------------

static int16_t sineAt(int64_t frame, int ch) {
    const double t = static_cast<double>(frame) / 44100.0;
    const double v = ch == 0 ? 0.5 * std::sin(2 * 3.14159265358979 * 440 * t) : 0.25 * std::sin(2 * 3.14159265358979 * 660 * t);
    return static_cast<int16_t>(std::lround(v * 32767));
}

static fs::path writeSineWav(int seconds) {
    const int64_t frames = 44100LL * seconds;
    std::string bytes = st::audio::MediaFeed::wavHeader(44100, frames);
    for (int64_t f = 0; f < frames; ++f)
        for (int ch = 0; ch < 2; ++ch) {
            const int16_t v = sineAt(f, ch);
            bytes += static_cast<char>(v & 0xFF);
            bytes += static_cast<char>((v >> 8) & 0xFF);
        }
    const fs::path p = g_dir / L"sine.wav";
    std::ofstream(p, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return p;
}

static void testFeed() {
    std::printf("feed:\n");
    {
        const std::string h = st::audio::MediaFeed::wavHeader(48000, 1000);
        CHECK(h.size() == 44 && h.substr(0, 4) == "RIFF" && h.substr(8, 8) == "WAVEfmt " && h.substr(36, 4) == "data");
        auto u32 = [&](size_t at) {
            return static_cast<uint32_t>(static_cast<uint8_t>(h[at]) | (static_cast<uint8_t>(h[at + 1]) << 8) |
                                         (static_cast<uint8_t>(h[at + 2]) << 16) | (static_cast<uint8_t>(h[at + 3]) << 24));
        };
        CHECK(u32(4) == 36 + 4000 && u32(16) == 16 && u32(24) == 48000 && u32(28) == 192000 && u32(40) == 4000);
        CHECK(static_cast<uint8_t>(h[22]) == 2 && static_cast<uint8_t>(h[32]) == 4 && static_cast<uint8_t>(h[34]) == 16);
    }
    const fs::path wav = writeSineWav(3);
    std::string file;
    {
        std::ifstream f(wav, std::ios::binary);
        file.assign(std::istreambuf_iterator<char>(f), {});
    }
    using Feed = st::audio::MediaFeed;
    {   // the original: the file's own bytes
        Feed::Source src;
        src.localPath = wav.wstring();
        src.mimeType = "audio/wav";
        Feed feed(src, Feed::Shape::Original);
        CHECK(feed.length() == static_cast<int64_t>(file.size()));
        CHECK(feed.contentType() == "audio/wav");
        std::vector<uint8_t> buf(1000);
        CHECK(feed.read(200'000, buf.data(), buf.size()) == 1000 && std::memcmp(buf.data(), file.data() + 200'000, 1000) == 0);
        CHECK(feed.read(static_cast<int64_t>(file.size()) - 10, buf.data(), buf.size()) == 10);
        CHECK(feed.read(static_cast<int64_t>(file.size()), buf.data(), buf.size()) == 0);
    }
    auto sampleOk = [](const uint8_t* p, int64_t frame, bool bigEndian, int count) {
        int bad = 0;
        for (int k = 0; k < count; ++k)
            for (int ch = 0; ch < 2; ++ch) {
                const uint8_t* s = p + (k * 4 + ch * 2);
                const int16_t v = bigEndian ? static_cast<int16_t>((s[0] << 8) | s[1]) : static_cast<int16_t>(s[0] | (s[1] << 8));
                if (std::abs(v - sineAt(frame + k, ch)) > 3) ++bad;
            }
        return bad == 0;
    };
    {   // decoded to WAV: the header, then reads anywhere (forward, back, the end)
        Feed::Source src;
        src.localPath = wav.wstring();
        src.mimeType = "audio/wav";
        Feed feed(src, Feed::Shape::Wav);
        const int64_t len = feed.length();
        CHECK(len == 44 + 44100LL * 3 * 4);
        CHECK(feed.contentType() == "audio/wav" && feed.sampleRate() == 44100);
        std::vector<uint8_t> buf(4096);
        CHECK(feed.read(0, buf.data(), 44) == 44 && std::memcmp(buf.data(), Feed::wavHeader(44100, 44100LL * 3).data(), 44) == 0);
        CHECK(feed.read(44, buf.data(), 4096) == 4096 && sampleOk(buf.data(), 0, false, 1024));
        const int64_t at2 = 44 + 88'200LL * 4;   // 2 s
        CHECK(feed.read(at2, buf.data(), 4096) == 4096 && sampleOk(buf.data(), 88'200, false, 1024));
        const int64_t at05 = 44 + 22'050LL * 4;  // back to 0.5 s
        CHECK(feed.read(at05, buf.data(), 4096) == 4096 && sampleOk(buf.data(), 22'050, false, 1024));
        CHECK(feed.read(at05 + 2, buf.data(), 4) == 4);   // mid-frame
        CHECK(feed.read(len - 100, buf.data(), 4096) == 100);
        CHECK(feed.read(len, buf.data(), 4096) == 0);
        // Header + data in one read.
        CHECK(feed.read(40, buf.data(), 12) == 12);
    }
    {   // decoded to L16: no header, big-endian
        Feed::Source src;
        src.localPath = wav.wstring();
        src.mimeType = "audio/wav";
        Feed feed(src, Feed::Shape::L16);
        CHECK(feed.length() == 44100LL * 3 * 4);
        CHECK(feed.contentType() == "audio/L16;rate=44100;channels=2");
        std::vector<uint8_t> buf(4096);
        CHECK(feed.read(44'100LL * 4, buf.data(), 4096) == 4096 && sampleOk(buf.data(), 44'100, true, 1024));
        feed.cancel();
        CHECK(feed.read(0, buf.data(), 16) == -1);
    }
    {   // a file that isn't audio
        const fs::path junk = g_dir / L"junk.mp3";
        std::ofstream(junk, std::ios::binary) << std::string(5000, 'z');
        Feed::Source src;
        src.localPath = junk.wstring();
        src.mimeType = "audio/mpeg";
        Feed feed(src, Feed::Shape::Wav);
        CHECK(feed.length() == -1 && feed.failed() && !feed.error().empty());
    }
}

// ---- upnp renderer against a mock -------------------------------------------------------------------------------------

namespace {

// A small UPnP media renderer on 127.0.0.1: the description, AVTransport / RenderingControl / ConnectionManager SOAP,
// a clock that runs `speed` times real time, and a fetch of every URI it is given (as a real renderer would).
class MockRenderer {
public:
    double speed = 3.0;
    bool supportNext = true;
    std::string sink = "http-get:*:audio/mpeg:*,http-get:*:audio/mp4:*,http-get:*:audio/wav:*";
    std::string refuseMime;   // SetAVTransportURI with this type in its protocolInfo fails (714)
    std::atomic<int> answerDelayMs{0};   // GetTransportInfo answers this late (a slow device, a busy PC)

    std::mutex mu;
    std::string state = "NO_MEDIA_PRESENT";
    std::string uri, nextUri, title;
    int64_t durMs = 0, nextDurMs = 0;
    double posMs = 0;
    int volume = 30;
    std::vector<std::string> actions;
    std::map<std::string, int> fetched;           // URL -> HTTP status of the mock's fetch
    std::map<std::string, std::string> fetchedType;

    bool start() {
        ls_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (bind(ls_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls_, 8) != 0) return false;
        SockLen len = sizeof a;
        getsockname(ls_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        last_ = std::chrono::steady_clock::now();
        th_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        if (ls_ == INVALID_SOCKET) return;
#ifndef _WIN32
        shutdown(ls_, SHUT_RDWR);   // Linux: ends the accept() blocked in loop()
#endif
        closesocket(ls_);
        ls_ = INVALID_SOCKET;
        if (th_.joinable()) th_.join();
        for (auto& t : fetchers_) t.join();
        fetchers_.clear();
    }
    ~MockRenderer() { stop(); }
    std::string location() const { return "http://127.0.0.1:" + std::to_string(port_) + "/desc.xml"; }
    bool did(const std::string& action) {
        std::lock_guard lock(mu);
        return std::find(actions.begin(), actions.end(), action) != actions.end();
    }
    int count(const std::string& action) {
        std::lock_guard lock(mu);
        return static_cast<int>(std::count(actions.begin(), actions.end(), action));
    }
    // The device's own remote: stop where it is.
    void externalStop() {
        std::lock_guard lock(mu);
        tick();
        state = "STOPPED";
    }

private:
    SOCKET ls_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::thread th_;
    std::vector<std::thread> fetchers_;
    std::chrono::steady_clock::time_point last_;

    void tick() {   // mu held
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double, std::milli>(now - last_).count();
        last_ = now;
        if (state != "PLAYING") return;
        posMs += dt * speed;
        if (durMs > 0 && posMs >= durMs) {
            if (!nextUri.empty()) {
                uri = nextUri;
                durMs = nextDurMs;
                nextUri.clear();
                posMs = 0;
                actions.push_back("(advanced)");
            } else {
                state = "STOPPED";
                posMs = 0;
                actions.push_back("(ended)");
            }
        }
    }

    void fetch(const std::string& url) {
        fetchers_.emplace_back([this, url] {
            const HttpResult r = httpRequest("GET", url, {{"Range", "bytes=0-65535"}, {"getcontentFeatures.dlna.org", "1"}}, {}, 4000, 1 << 17);
            std::lock_guard lock(mu);
            fetched[url] = r.status;
            fetchedType[url] = r.header("content-type");
        });
    }

    static std::string envelope(const std::string& action, const std::string& service, const std::string& inner) {
        return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><u:" + action +
               "Response xmlns:u=\"" + service + "\">" + inner + "</u:" + action + "Response></s:Body></s:Envelope>";
    }
    static std::string fault(int code, const std::string& text) {
        return "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body><s:Fault>"
               "<faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail><UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">"
               "<errorCode>" + std::to_string(code) + "</errorCode><errorDescription>" + text +
               "</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>";
    }

    std::pair<int, std::string> handle(const std::string& method, const std::string& path, const std::string& soapAction,
                                       const std::string& body) {
        if (method == "GET" && path == "/desc.xml")
            return {200, "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device>"
                         "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><friendlyName>Mock TV</friendlyName>"
                         "<manufacturer>ShadeTube tests</manufacturer><modelName>MockRenderer</modelName><UDN>uuid:mock-1</UDN><serviceList>"
                         "<service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType><controlURL>/av</controlURL></service>"
                         "<service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType><controlURL>/rc</controlURL></service>"
                         "<service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType><controlURL>/cm</controlURL></service>"
                         "</serviceList></device></root>"};
        if (method != "POST") return {404, ""};
        const size_t hash = soapAction.find('#');
        std::string action = hash == std::string::npos ? std::string() : soapAction.substr(hash + 1);
        if (!action.empty() && action.back() == '"') action.pop_back();
        const std::string service = soapAction.substr(soapAction.find('"') == 0 ? 1 : 0, hash == std::string::npos ? 0 : hash - (soapAction.find('"') == 0 ? 1 : 0));
        const auto doc = xml::parse(body);
        const xml::Node* call = doc ? doc->find(action) : nullptr;
        if (!call) return {500, fault(401, "Invalid Action")};
        auto arg = [&](const char* n) { return call->childText(n); };
        if (const int delay = answerDelayMs.load(); delay > 0 && action == "GetTransportInfo") sleepMs(delay);
        std::lock_guard lock(mu);
        tick();
        actions.push_back(action);
        if (action == "GetTransportInfo")
            return {200, envelope(action, service, "<CurrentTransportState>" + state +
                                                       "</CurrentTransportState><CurrentTransportStatus>OK</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>")};
        if (action == "GetPositionInfo")
            return {200, envelope(action, service, "<Track>1</Track><TrackDuration>" + formatUpnpTime(durMs) + "</TrackDuration><TrackURI>" +
                                                       xml::escape(uri) + "</TrackURI><RelTime>" + formatUpnpTime(static_cast<int64_t>(posMs)) + "</RelTime>")};
        if (action == "GetVolume") return {200, envelope(action, service, "<CurrentVolume>" + std::to_string(volume) + "</CurrentVolume>")};
        if (action == "SetVolume") {
            volume = std::atoi(arg("DesiredVolume").c_str());
            return {200, envelope(action, service, "")};
        }
        if (action == "GetProtocolInfo") return {200, envelope(action, service, "<Source></Source><Sink>" + xml::escape(sink) + "</Sink>")};
        if (action == "SetAVTransportURI" || action == "SetNextAVTransportURI") {
            const bool next = action == "SetNextAVTransportURI";
            if (next && !supportNext) return {500, fault(401, "Invalid Action")};
            const std::string u = arg(next ? "NextURI" : "CurrentURI");
            const std::string meta = arg(next ? "NextURIMetaData" : "CurrentURIMetaData");
            int64_t dur = 0;
            std::string t;
            if (const auto didl = xml::parse(meta))
                if (const xml::Node* item = didl->child("item")) {
                    t = item->childText("title");
                    if (const xml::Node* res = item->child("res")) {
                        dur = parseUpnpTime(res->attr("duration"));
                        if (!refuseMime.empty() && res->attr("protocolInfo").find(refuseMime) != std::string::npos)
                            return {500, fault(714, "Illegal MIME-type")};
                    }
                }
            if (next) {
                nextUri = u;
                nextDurMs = dur;
            } else {
                uri = u;
                durMs = dur;
                title = t;
                nextUri.clear();
                state = "STOPPED";
                posMs = 0;
            }
            if (!u.empty()) fetch(u);
            return {200, envelope(action, service, "")};
        }
        if (action == "Play") {
            if (uri.empty()) return {500, fault(701, "Transition not available")};
            state = "PLAYING";
            return {200, envelope(action, service, "")};
        }
        if (action == "Pause") {
            state = "PAUSED_PLAYBACK";
            return {200, envelope(action, service, "")};
        }
        if (action == "Stop") {
            state = "STOPPED";
            posMs = 0;
            return {200, envelope(action, service, "")};
        }
        if (action == "Seek") {
            posMs = static_cast<double>(parseUpnpTime(arg("Target")));
            return {200, envelope(action, service, "")};
        }
        return {500, fault(401, "Invalid Action")};
    }

    void loop() {
        for (;;) {
            SOCKET s = accept(ls_, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            std::string in;
            char buf[8192];
            size_t headEnd = std::string::npos;
            size_t want = 0;
            while (true) {
                if (headEnd == std::string::npos && (headEnd = in.find("\r\n\r\n")) != std::string::npos) {
                    const std::string head = in.substr(0, headEnd);
                    std::string lowerHead = head;
                    for (auto& c : lowerHead) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    const size_t cl = lowerHead.find("content-length:");
                    want = headEnd + 4 + (cl == std::string::npos ? 0 : std::strtoull(head.c_str() + cl + 15, nullptr, 10));
                }
                if (headEnd != std::string::npos && in.size() >= want) break;
                const int n = recv(s, buf, sizeof buf, 0);
                if (n <= 0) break;
                in.append(buf, static_cast<size_t>(n));
            }
            if (headEnd == std::string::npos) {
                closesocket(s);
                continue;
            }
            const std::string head = in.substr(0, headEnd);
            const std::string line = head.substr(0, head.find("\r\n"));
            const std::string method = line.substr(0, line.find(' '));
            const std::string path = line.substr(line.find(' ') + 1, line.rfind(' ') - line.find(' ') - 1);
            std::string soapAction;
            {
                std::string lowerHead = head;
                for (auto& c : lowerHead) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                const size_t sa = lowerHead.find("soapaction:");
                if (sa != std::string::npos) {
                    const size_t e = head.find("\r\n", sa);
                    soapAction = head.substr(sa + 11, e - sa - 11);
                    soapAction.erase(0, soapAction.find_first_not_of(' '));
                }
            }
            const auto [status, body] = handle(method, path, soapAction, in.substr(headEnd + 4));
            const std::string resp = "HTTP/1.1 " + std::to_string(status) + (status == 200 ? " OK" : " Error") +
                                     "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nContent-Length: " + std::to_string(body.size()) +
                                     "\r\nConnection: close\r\n\r\n" + body;
            send(s, resp.data(), static_cast<int>(resp.size()), 0);
            shutdown(s, SD_SEND);
            closesocket(s);
        }
    }
};

struct Recorder {
    std::mutex mu;
    std::vector<std::string> events;
    RendererEvents events_() {
        RendererEvents e;
        e.ended = [this](uint64_t tag) { add("ended " + std::to_string(tag)); };
        e.advanced = [this](uint64_t a, uint64_t b) { add("advanced " + std::to_string(a) + ">" + std::to_string(b)); };
        e.failed = [this](uint64_t tag, const std::string& m, bool format) {
            add("failed " + std::to_string(tag) + (format ? " format" : " other"));
            (void)m;
        };
        e.lost = [this](const std::string& why) { add("lost " + why); };
        e.log = [](const std::string& line) { std::printf("    [renderer] %s\n", line.c_str()); };
        return e;
    }
    void add(std::string s) {
        std::lock_guard lock(mu);
        events.push_back(std::move(s));
    }
    bool has(const std::string& prefix) {
        std::lock_guard lock(mu);
        for (const auto& e : events)
            if (e.rfind(prefix, 0) == 0) return true;
        return false;
    }
};

} // namespace

static void testUpnpMock() {
    std::printf("upnpmock:\n");
    WinsockScope wsa;
    MockRenderer mock;
    CHECK(mock.start());
    MediaServer server;
    CHECK(server.start("127.0.0.1"));
    std::string err;
    const auto dev = describe(mock.location(), &err);
    CHECK(dev.has_value());
    if (!dev) return;
    CHECK(dev->name == "Mock TV" && dev->kind == Kind::Dlna && dev->id == "upnp:mock-1");
    CHECK(!describe("http://127.0.0.1:" + std::to_string(server.port()) + "/nothing.xml"));

    Recorder rec;
    auto r = Renderer::create(*dev, rec.events_());
    r->connect();
    CHECK(waitFor([&] { return r->status().connected; }, 5000));
    CHECK(r->acceptsMime("audio/mpeg") && r->acceptsMime("audio/x-m4a") && !r->acceptsMime("audio/webm"));
    CHECK(r->pcmMime() == "audio/wav");
    CHECK(waitFor([&] { return r->status().volume == 30; }, 3000));

    std::string audio(300'000, '\x55');
    const std::string url1 = server.publish(std::make_shared<BytesResource>(audio, "audio/mpeg"), "mp3");
    const std::string url2 = server.publish(std::make_shared<BytesResource>(audio, "audio/mpeg"), "mp3");
    MediaItem one;
    one.tag = 1;
    one.url = url1;
    one.mime = "audio/mpeg";
    one.meta.title = "Tom & Jerry <Live>";
    one.meta.artist = "Artist";
    one.meta.durationMs = 9000;
    MediaItem two = one;
    two.tag = 2;
    two.url = url2;
    two.meta.title = "Second";
    two.meta.durationMs = 6000;

    r->load(one, 0, true);
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing && r->status().tag == 1; }, 5000));
    CHECK(waitFor([&] {
        std::lock_guard lock(mock.mu);
        return mock.fetched.count(url1) > 0;
    }, 3000));
    {
        std::lock_guard lock(mock.mu);
        CHECK(mock.title == "Tom & Jerry <Live>");
        CHECK(mock.fetched[url1] == 206 && mock.fetchedType[url1] == "audio/mpeg");
    }
    CHECK(r->status().durationMs == 9000);
    r->setNext(two);
    CHECK(waitFor([&] {
        std::lock_guard lock(mock.mu);
        return mock.nextUri == url2;
    }, 3000));
    CHECK(waitFor([&] { return r->queuesNext(); }, 1000));
    // Seek, pause, play, volume on the way.
    r->seek(4000);
    CHECK(waitFor([&] {
        std::lock_guard lock(mock.mu);
        return mock.posMs >= 4000;
    }, 3000));
    r->pause();
    CHECK(waitFor([&] { return r->status().state == PlayState::Paused; }, 3000));
    const int64_t pausedAt = r->status().positionAt(steadyMs());
    sleepMs(1200);
    CHECK(std::llabs(r->status().positionAt(steadyMs()) - pausedAt) < 300);   // paused: no extrapolation
    r->setVolume(55);
    CHECK(waitFor([&] {
        std::lock_guard lock(mock.mu);
        return mock.volume == 55;
    }, 3000));
    r->play();
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing; }, 3000));
    // The gapless move onto the queued item. The mock plays in real time (5 s left of one, then two's 6 s) and the
    // renderer sees it only at its polls: generous bounds, a busy CI runner missed 8 s.
    CHECK(waitFor([&] { return rec.has("advanced 1>2"); }, 15000));
    CHECK(r->status().tag == 2);
    // ... and its end (nothing queued after it).
    CHECK(waitFor([&] { return rec.has("ended 2"); }, 15000));
    CHECK(r->status().state == PlayState::Ended);
    CHECK(!rec.has("ended 1"));

    // A poll that comes late (a slow device, a busy PC): the song ended between two polls and the last one saw it more
    // than 5 s from its end. Still its end (the time it played on since counts), not a stop at the device.
    MediaItem five = one;
    five.tag = 5;
    five.meta.durationMs = 6000;
    {
        std::lock_guard lock(mock.mu);
        mock.speed = 2.0;
    }
    r->load(five, 0, true);
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing && r->status().tag == 5; }, 5000));
    mock.answerDelayMs = 2500;   // the next sample comes after the end
    CHECK(waitFor([&] { return rec.has("ended 5"); }, 15'000));
    CHECK(r->status().state == PlayState::Ended);
    mock.answerDelayMs = 0;

    // Stopped at the device half way: paused (not ended); play starts it again where it was.
    MediaItem three = one;
    three.tag = 3;
    three.meta.durationMs = 30'000;
    mock.speed = 1.0;
    r->load(three, 0, true);
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing && r->status().tag == 3; }, 5000));
    sleepMs(2500);
    mock.externalStop();
    CHECK(waitFor([&] { return r->status().state == PlayState::Paused; }, 7000));
    CHECK(!rec.has("ended 3"));
    const int seeksBefore = mock.count("Seek");
    r->play();
    CHECK(waitFor([&] { return mock.count("Seek") > seeksBefore; }, 5000));   // back to where it was stopped

    // A refused format: SetAVTransportURI fails with 714 -> failed(format).
    mock.refuseMime = "audio/webm";
    MediaItem webm = one;
    webm.tag = 4;
    webm.mime = "audio/webm";
    r->load(webm, 0, true);
    CHECK(waitFor([&] { return rec.has("failed 4 format"); }, 5000));

    // A device without SetNextAVTransportURI: tried once, then not again.
    mock.supportNext = false;
    mock.refuseMime.clear();
    r->load(one, 0, true);
    r->setNext(two);
    CHECK(waitFor([&] { return mock.count("SetNextAVTransportURI") >= 2; }, 4000));
    sleepMs(300);
    CHECK(!r->queuesNext());

    // close(true) stops the device.
    const int stops = mock.count("Stop");
    r->close(true);
    CHECK(waitFor([&] { return mock.count("Stop") > stops; }, 4000));
    r.reset();
    CHECK(!rec.has("lost"));   // a close is not a loss

    // A device that goes away: lost.
    Recorder rec2;
    auto r2 = Renderer::create(*dev, rec2.events_());
    r2->connect();
    CHECK(waitFor([&] { return r2->status().connected; }, 5000));
    mock.stop();
    CHECK(waitFor([&] { return rec2.has("lost"); }, 12'000));
    CHECK(!r2->status().connected);
    r2.reset();

    // A device that isn't there at all.
    Device gone = *dev;
    gone.avTransportUrl = "http://127.0.0.1:9/av";
    Recorder rec3;
    auto r3 = Renderer::create(gone, rec3.events_());
    r3->connect();
    CHECK(waitFor([&] { return rec3.has("lost"); }, 10'000));
    server.stop();
}

// ---- castv2 against an external mock -----------------------------------------------------------------------------------

static void testCastV2Mock(const std::string& target) {
    std::printf("castv2 mock at %s:\n", target.c_str());
    WinsockScope wsa;
    MediaServer server;
    CHECK(server.start("127.0.0.1"));
    Device d;
    d.kind = Kind::Cast;
    d.name = "Mock Chromecast";
    d.ip = target.substr(0, target.rfind(':'));
    d.port = static_cast<uint16_t>(std::atoi(target.c_str() + target.rfind(':') + 1));
    Recorder rec;
    auto r = Renderer::create(d, rec.events_());
    r->connect();
    CHECK(waitFor([&] { return r->status().connected; }, 6000));
    CHECK(r->acceptsMime("audio/webm") && r->acceptsMime("audio/mp4") && r->pcmMime() == "audio/wav");
    CHECK(waitFor([&] { return r->status().volume >= 0; }, 3000));
    std::string audio(300'000, '\x55');
    MediaItem one;
    one.tag = 1;
    one.url = server.publish(std::make_shared<BytesResource>(audio, "audio/mp4"), "m4a");
    one.mime = "audio/mp4";
    one.meta.title = "Tom & Jerry <Live>";
    one.meta.artist = "Artist";
    one.meta.album = "Album";
    one.meta.coverUrl = "http://127.0.0.1:1/cover.jpg";
    one.meta.durationMs = 12'000;
    r->load(one, 2000, true);
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing && r->status().tag == 1; }, 8000));
    CHECK(r->status().positionAt(steadyMs()) >= 1500);
    r->pause();
    CHECK(waitFor([&] { return r->status().state == PlayState::Paused; }, 3000));
    r->seek(6000);
    sleepMs(500);
    r->play();
    CHECK(waitFor([&] { return r->status().state == PlayState::Playing; }, 3000));
    CHECK(r->status().positionAt(steadyMs()) >= 5500);
    r->setVolume(40);
    CHECK(waitFor([&] { return r->status().volume == 40; }, 3000));
    CHECK(waitFor([&] { return rec.has("ended 1"); }, 20'000));
    MediaItem two = one;
    two.tag = 2;
    two.mime = "audio/x-unknown";   // the mock refuses it: LOAD_FAILED
    r->load(two, 0, true);
    CHECK(waitFor([&] { return rec.has("failed 2 format"); }, 6000));
    r->close(true);
    sleepMs(800);
    r.reset();
    CHECK(!rec.has("lost"));
    server.stop();
}

// ---- player: the Player's cast output -----------------------------------------------------------------------------------
// A cast device as the player sees it (player/RemoteOutput): it records what it is told and answers like a device that
// starts at once. The test moves its position and ends its songs.
struct FakeRemote : st::player::RemoteOutput {
    struct Item {
        uint64_t tag = 0;
        std::string id;
        int64_t startMs = 0;
        bool autoplay = false;
        int crossfadeMs = 0;
    };
    st::audio::EngineEvents ev;
    std::vector<Item> opens, preloads;
    int eventSets = 0, stops = 0, clears = 0;
    uint64_t tag = 0;
    int64_t pos = 0, dur = 200'000;
    bool playing = false;
    float vol = 0.4f;

    void setEvents(st::audio::EngineEvents e) override {
        ev = std::move(e);
        ++eventSets;
    }
    void open(const st::audio::StreamSource& s, const st::catalog::Track& t, int64_t startMs, bool autoplay) override {
        opens.push_back({s.tag, t.id, startMs, autoplay, s.crossfadeMs});
        tag = s.tag;
        pos = startMs;
        playing = autoplay;
        ev.onState(st::audio::State::Loading, tag);
        ev.onState(autoplay ? st::audio::State::Playing : st::audio::State::Paused, tag);
    }
    void preload(const st::audio::StreamSource& s, const st::catalog::Track& t) override {
        preloads.push_back({s.tag, t.id, 0, false, s.crossfadeMs});
    }
    void clearPreload() override { ++clears; }
    void play() override {
        playing = true;
        ev.onState(st::audio::State::Playing, tag);
    }
    void pause() override {
        playing = false;
        ev.onState(st::audio::State::Paused, tag);
    }
    void stop() override {
        ++stops;
        tag = 0;
        playing = false;
    }
    void seek(int64_t ms) override { pos = ms; }
    void setVolume(float v) override { vol = v; }
    float volume() const override { return vol; }
    uint64_t currentTag() const override { return tag; }
    int64_t positionMs() const override { return pos; }
    int64_t durationMs() const override { return tag ? dur : 0; }
    st::audio::AudioEngine::Clock clock() const override {
        st::audio::AudioEngine::Clock c;
        c.tag = tag;
        c.posMs = static_cast<double>(pos);
        c.atMs = st::audio::AudioEngine::qpcNowMs();
        c.rate = playing ? 1.0 : 0.0;
        return c;
    }
    bool acceptsWebm() const override { return false; }
    // The song ends at the device: gapless into `next` (the preloaded tag) or 0.
    void end(uint64_t next) {
        const uint64_t finished = tag;
        tag = next;
        pos = 0;
        ev.onEnded(finished, next);
    }
};

// Waits up to `ms` for `cond`, running the UI thread's messages (the player's posted events and its prefetch timer).
static bool pumpUntil(const std::function<bool()>& cond, int ms) {
    const auto start = std::chrono::steady_clock::now();
    while (!cond()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(ms)) return false;
#ifdef _WIN32
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 20, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
#else
        st::Dispatcher::pump(std::chrono::milliseconds(20));   // GLib's default context: posted events and timers
#endif
    }
    return true;
}

static void testPlayer() {
    std::printf("player:\n");
    using st::player::Status;
    st::Dispatcher::init();
    auto& set = st::Settings::get();
    set.transition = "automix";   // AutoMix on: here it would mix (and prepare the next song 75 s before the end)
    set.crossfadeSec = 6;
    set.preloadNext = false;
    const fs::path wav = writeSineWav(10);
    auto songs = [](const std::string& prefix, int n) {
        std::vector<st::catalog::Track> out;
        for (int i = 0; i < n; ++i) {
            st::catalog::Track t;
            t.id = prefix + std::to_string(i);
            t.name = "Song " + t.id;
            t.artists = {{"", "X"}};
            t.durationMs = 200'000;
            out.push_back(std::move(t));
        }
        return out;
    };
    st::youtube::MatchService matcher{YoutubeExplode::YoutubeClient()};
    {
        st::player::Player p(matcher);
        p.setVolume(0.f);   // this PC stays silent
        p.setShuffle(false);
        p.setRepeat(st::RepeatMode::Off);
        p.localFileFor = [&](const std::string&) { return wav.wstring(); };
        auto fake = std::make_shared<FakeRemote>();
        FakeRemote& f = *fake;
        auto is = [&](Status s) { return [&p, s] { return p.status() == s; }; };
        auto currentId = [&] { return p.current() ? p.current()->id : std::string{}; };

        // Connected with nothing playing: nothing opens.
        p.setRemoteOutput(fake);
        CHECK(p.remoteOutput() == fake.get() && f.eventSets == 1 && f.opens.empty());
        CHECK(p.volume() == f.vol);   // the knob shows the device's volume

        // AutoMix is off on a device: the next song is prepared in the usual 25 s, without a crossfade, and the move is
        // the device's own gapless one.
        p.playContext(songs("a", 5), 0, {"album:a", L"A"});
        CHECK(f.opens.size() == 1 && f.opens[0].id == "a0" && f.opens[0].startMs == 0 && f.opens[0].autoplay);
        CHECK(f.opens[0].crossfadeMs == 0);
        CHECK(pumpUntil(is(Status::Playing), 3000));
        f.pos = 140'000;   // 60 s left: inside AutoMix's 75 s window, outside the usual 25 s
        pumpUntil([] { return false; }, 1600);
        CHECK(f.preloads.empty());
        f.pos = 180'000;   // 20 s left
        CHECK(pumpUntil([&] { return !f.preloads.empty(); }, 3000));
        CHECK(f.preloads.size() == 1 && f.preloads[0].id == "a1" && f.preloads[0].crossfadeMs == 0);
        CHECK(!p.automixing() && p.speed() == 1.f);
        f.end(f.preloads[0].tag);
        CHECK(pumpUntil([&] { return currentId() == "a1"; }, 3000));
        CHECK(f.opens.size() == 1 && p.clockTag() == f.tag && p.status() == Status::Playing);

        // Queue switches. A new (empty) queue: the device stops, it doesn't play the old queue's song on.
        f.pos = 5000;
        const int stops0 = f.stops;
        CHECK(p.newQueue(L"Parti") == 1);
        CHECK(f.stops > stops0 && f.tag == 0);
        CHECK(p.current() == nullptr && p.status() == Status::Idle);
        CHECK(p.queues().at(0).state.positionMs == 5000);
        p.playContext(songs("b", 3), 0, {"playlist:b", L"B"});
        CHECK(f.opens.back().id == "b0" && f.opens.back().autoplay);
        CHECK(pumpUntil(is(Status::Playing), 3000));
        // Back while playing: the other queue's song plays on, on the device, from where it was.
        f.pos = 7000;
        CHECK(p.switchQueue(0));
        CHECK(f.opens.back().id == "a1" && f.opens.back().startMs == 5000 && f.opens.back().autoplay);
        CHECK(pumpUntil(is(Status::Playing), 3000) && p.remoteOutput() == fake.get());
        // A switch while paused: the device stops and loads nothing; play starts that queue's song there, at its place.
        p.pause();
        CHECK(pumpUntil(is(Status::Paused), 3000));
        f.pos = 6000;
        const size_t opens1 = f.opens.size();
        const int stops1 = f.stops;
        CHECK(p.switchQueue(1));
        CHECK(f.opens.size() == opens1 && f.stops > stops1 && f.tag == 0);
        CHECK(p.status() == Status::Paused && currentId() == "b0" && p.positionMs() == 7000);
        pumpUntil([] { return false; }, 300);
        CHECK(f.opens.size() == opens1 && p.status() == Status::Paused);
        p.play();
        CHECK(f.opens.size() == opens1 + 1 && f.opens.back().id == "b0" && f.opens.back().startMs == 7000 && f.opens.back().autoplay);
        CHECK(pumpUntil(is(Status::Playing), 3000));
        // Deleting the active queue: its neighbour plays on, on the device.
        CHECK(p.deleteQueue(1));
        CHECK(f.opens.back().id == "a1" && f.opens.back().startMs == 6000 && f.opens.back().autoplay);
        CHECK(pumpUntil(is(Status::Playing), 3000) && p.queues().size() == 1);
        CHECK(f.preloads.size() == 1);   // nothing prepared over a queue switch

        // The device is lost (app/Casting): the song comes back to this PC paused, at the same position. (Here the
        // crossfade is off from now on: with AutoMix, 6 s before the end of the 10 s file, the player would prepare the
        // next song and the engine mix into it at once.) The engine's first output device open may take a while.
        set.crossfadeSec = 0;
        f.pos = 4000;
        const int stops2 = f.stops;
        p.setRemoteOutput(nullptr, false);
        CHECK(p.remoteOutput() == nullptr && f.stops > stops2);
        CHECK(pumpUntil(is(Status::Paused), 15'000) && currentId() == "a1");
        CHECK(p.positionMs() == 4000 && p.volume() == 0.f);
        // Played here, then moved to the device again: it goes on there where it was.
        p.play();
        CHECK(pumpUntil(is(Status::Playing), 10'000));
        pumpUntil([] { return false; }, 400);
        const int64_t here = p.positionMs();
        p.setRemoteOutput(fake);
        CHECK(f.eventSets == 2 && f.opens.back().id == "a1" && f.opens.back().autoplay && f.opens.back().startMs >= here);
        CHECK(pumpUntil(is(Status::Playing), 3000) && !p.automixing());
        p.setRemoteOutput(nullptr, false);
        pumpUntil([] { return false; }, 300);
    }
    st::Dispatcher::shutdown();
}

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    g_dir = fs::path(tmp) / (L"shadetube_cast_test_" + std::to_wstring(GetCurrentProcessId()));   // runs may overlap
#else
    std::signal(SIGPIPE, SIG_IGN);   // the mocks hang up on purpose
    g_dir = fs::temp_directory_path() / ("shadetube_cast_test_" + std::to_string(getpid()));
#endif
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
#ifdef _WIN32
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", g_dir.c_str());   // logs never reach the real profile
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#else
    setenv("SHADETUBE_DATA_DIR", g_dir.c_str(), 1);
#endif

    const std::string only = argc > 1 ? argv[1] : "";
    if (only == "discover") {   // live, read-only: what answers on this network (nothing is connected to or played)
        WinsockScope wsa;
        for (const auto& ip : interfaceAddresses()) std::printf("interface %s\n", ip.c_str());
        ScanOptions o;
        o.durationMs = argc > 2 ? std::atoi(argv[2]) : 4000;
        const auto found = discover(o, [](const Device& d) {
            std::printf("  found %-8s %-28s %s %s at %s:%u%s%s\n", kindName(d.kind), d.name.c_str(), d.manufacturer.c_str(),
                        d.model.c_str(), d.ip.c_str(), d.port, d.look == Look::Tv ? " (tv)" : d.look == Look::Group ? " (group)" : "",
                        d.kind != Kind::Cast && d.avTransportUrl.empty() ? " (no AVTransport)" : "");
        });
        std::printf("%zu device(s)\n", found.size());
        return 0;
    }
    if (only == "castv2") {
        if (argc < 3) {
            std::printf("usage: cast_test castv2 <ip:port>\n");
            return 2;
        }
        testCastV2Mock(argv[2]);
    } else {
        if (only.empty() || only == "xml") testXml();
        if (only.empty() || only == "ssdp") testSsdp();
        if (only.empty() || only == "mdns") testMdns();
        if (only.empty() || only == "upnp") testUpnp();
        if (only.empty() || only == "castv2frames") testCastV2();
        if (only.empty() || only == "server") testServer();
        if (only.empty() || only == "feed") testFeed();
        if (only.empty() || only == "upnpmock") testUpnpMock();
        if (only.empty() || only == "player") testPlayer();
    }

#ifdef _WIN32
    CoUninitialize();
#endif
    fs::remove_all(g_dir, ec);
    if (g_failures) {
        std::printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    std::printf("\nall cast checks passed\n");
    return 0;
}
