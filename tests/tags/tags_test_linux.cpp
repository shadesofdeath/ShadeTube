// Developer test for audio/TagWriter on Linux, offline (tags_test.cpp is the Windows one: Media Foundation encoders,
// the property system). Files are made with FFmpeg's encoders in a per-process work folder ($TMPDIR/ShadeTube-tags-
// test-<pid>, deleted at the end unless --keep):
//   * MP3 (libmp3lame, ID3v2.3 + ID3v1 from the muxer), FLAC (Vorbis comments), M4A (AAC; moov after mdat, and before
//     it with faststart), a FLAC with a Turkish / non-BMP file name.
// Checks: the tags read back exactly (Turkish letters, a character outside the BMP: UTF-16 surrogate pairs in ID3),
// the audio payload's SHA-256 is unchanged, a cover set / removed, the ID3v1 fields as Latin-1 best fit, the file's
// permissions kept, a reader that has the original open keeps the original (rename(2)), a symbolic link stays a link,
// read-only / missing / fake files refused, a tampered temporary file refused - and no temporary file left behind.
//   tags_test [--keep]
#include "audio/TagWriter.h"
#include "core/Utf.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}
#include "../common/FfSampleFormats.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace st;
using namespace st::audio;
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

namespace {

fs::path g_dir;

Bytes readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool noLeftovers() {
    bool clean = true;
    for (const auto& e : fs::directory_iterator(g_dir)) {
        const std::string n = e.path().filename().string();
        if (n.find(".shadetube.") != std::string::npos) {
            std::printf("    leftover: %s\n", n.c_str());
            clean = false;
        }
    }
    return clean;
}

unsigned modeOf(const fs::path& p) {
    struct stat st {};
    return ::stat(p.c_str(), &st) == 0 ? (st.st_mode & 07777) : 0;
}

// 3 s of a two-tone signal encoded with FFmpeg (`muxer`, `codec`), with a title / artist in the container's own tags.
bool encode(const fs::path& out, const char* muxer, AVCodecID id, int bitRate, const char* muxerOptions) {
    const AVCodec* codec = avcodec_find_encoder(id);
    AVFormatContext* fmt = nullptr;
    if (!codec || avformat_alloc_output_context2(&fmt, nullptr, muxer, out.c_str()) < 0) return false;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    AVFrame* frame = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    constexpr int rate = 44100;
    c->sample_rate = rate;
    av_channel_layout_default(&c->ch_layout, 2);
    c->sample_fmt = AV_SAMPLE_FMT_NONE;
    for (const AVSampleFormat* f = encoderSampleFormats(c, codec); f && *f != AV_SAMPLE_FMT_NONE && c->sample_fmt == AV_SAMPLE_FMT_NONE; ++f)
        if (*f == AV_SAMPLE_FMT_FLTP || *f == AV_SAMPLE_FMT_S16 || *f == AV_SAMPLE_FMT_S16P) c->sample_fmt = *f;
    if (c->sample_fmt == AV_SAMPLE_FMT_NONE) c->sample_fmt = AV_SAMPLE_FMT_S16;
    if (bitRate) c->bit_rate = bitRate;
    c->time_base = {1, rate};
    if (fmt->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    av_dict_set(&fmt->metadata, "title", "Original title", 0);
    av_dict_set(&fmt->metadata, "artist", "Original artist", 0);
    bool ok = avcodec_open2(c, codec, nullptr) >= 0;
    AVStream* st = ok ? avformat_new_stream(fmt, nullptr) : nullptr;
    ok = st && avcodec_parameters_from_context(st->codecpar, c) >= 0;
    if (ok) {
        st->time_base = {1, rate};
        ok = avio_open(&fmt->pb, out.c_str(), AVIO_FLAG_WRITE) >= 0;
    }
    AVDictionary* opts = nullptr;
    if (muxerOptions) av_dict_parse_string(&opts, muxerOptions, "=", ":", 0);
    ok = ok && avformat_write_header(fmt, &opts) >= 0;
    av_dict_free(&opts);
    auto drain = [&] {
        while (avcodec_receive_packet(c, pkt) == 0) {
            av_packet_rescale_ts(pkt, c->time_base, st->time_base);
            pkt->stream_index = 0;
            if (av_interleaved_write_frame(fmt, pkt) < 0) ok = false;
        }
    };
    const int frames = 3 * rate;
    const int chunk = c->frame_size > 0 ? c->frame_size : 1024;
    const bool planar = av_sample_fmt_is_planar(c->sample_fmt);
    for (int f = 0; ok && f < frames; f += chunk) {
        const int n = std::min(chunk, frames - f);
        frame->nb_samples = n;
        frame->format = c->sample_fmt;
        frame->sample_rate = rate;
        if (av_channel_layout_copy(&frame->ch_layout, &c->ch_layout) < 0 || av_frame_get_buffer(frame, 0) < 0) {
            ok = false;
            break;
        }
        for (int ch = 0; ch < 2; ++ch)
            for (int i = 0; i < n; ++i) {
                const double tt = double(f + i) / rate;
                const double v = 0.3 * std::sin(2 * M_PI * (ch ? 660.0 : 440.0) * tt);
                const size_t at = planar ? size_t(i) : size_t(i) * 2 + size_t(ch);
                uint8_t* base = frame->data[planar ? ch : 0];
                if (c->sample_fmt == AV_SAMPLE_FMT_FLTP) reinterpret_cast<float*>(base)[at] = float(v);
                else reinterpret_cast<int16_t*>(base)[at] = int16_t(std::lround(v * 32767));
            }
        frame->pts = f;
        ok = avcodec_send_frame(c, frame) >= 0;
        av_frame_unref(frame);
        drain();
    }
    if (ok) {
        avcodec_send_frame(c, nullptr);
        drain();
        ok = av_write_trailer(fmt) >= 0;
    }
    if (fmt->pb) avio_closep(&fmt->pb);
    avformat_free_context(fmt);
    av_packet_free(&pkt);
    av_frame_free(&frame);
    avcodec_free_context(&c);
    return ok;
}

// A small PNG (2 x 3; the pixels don't matter to the tags).
Bytes png() {
    Bytes b = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 2, 0, 0, 0, 3, 8, 2, 0, 0, 0,
               0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82};
    return b;
}

const std::string kTitle = "Şarkı \xF0\x9D\x84\x9E ğüşiöç İ";   // Turkish + U+1D11E (a surrogate pair in UTF-16)

tags::Edit fullEdit() {
    tags::Edit e;
    e.title = kTitle;
    e.artist = "Ünlü Sanatçı; İkinci";
    e.album = "Albüm 日本語";
    e.albumArtist = "Çeşitli";
    e.genre = "Rock";
    e.track = 3;
    e.disc = 1;
    e.year = 2024;
    e.bpm = 128;
    e.key = "Am";
    e.cover = tags::Edit::Cover::Set;
    e.picture.data = png();
    e.picture.mime = "image/png";
    return e;
}

void roundTrip(const char* label, const fs::path& p) {
    std::printf("%s\n", label);
    const tags::ReadResult before = tags::read(p);
    CHECK(before.ok);
    if (!before.ok) {
        std::printf("    read: %s\n", before.error.c_str());
        return;
    }
    std::printf("    %s, title '%s', artist '%s'\n", tags::formatName(before.format), before.tags.title.c_str(), before.tags.artist.c_str());
    const std::string hash0 = tags::payloadHash(p);
    CHECK(!hash0.empty());
    ::chmod(p.c_str(), 0640);
    const uintmax_t size0 = fs::file_size(p);
    // The player has the original open (it keeps reading the old data after the swap).
    const int reader = ::open(p.c_str(), O_RDONLY);

    const tags::Edit e = fullEdit();
    const tags::WriteResult w = tags::write(p, e);
    std::printf("    write: %s %s (%lld bytes)\n", tags::toString(w.status), w.detail.c_str(), static_cast<long long>(w.size));
    CHECK(w.status == tags::Status::Ok);
    const tags::ReadResult after = tags::read(p);
    CHECK(after.ok && after.tags == tags::applied(before.tags, e));
    CHECK(after.tags.title == kTitle && after.tags.cover && after.tags.cover->data == png());
    CHECK(tags::imageSize(png()) == std::make_pair(2, 3));
    CHECK(tags::payloadHash(p) == hash0);
    CHECK(modeOf(p) == 0640);
    CHECK(static_cast<int64_t>(fs::file_size(p)) == w.size);
    struct stat st {};
    CHECK(reader >= 0 && ::fstat(reader, &st) == 0 && static_cast<uintmax_t>(st.st_size) == size0);
    if (reader >= 0) ::close(reader);
    // mtime: FILETIME ticks of the new file.
    CHECK(::stat(p.c_str(), &st) == 0 &&
          w.mtime == (static_cast<uint64_t>(st.st_mtim.tv_sec) + 11644473600ULL) * 10'000'000ULL + static_cast<uint64_t>(st.st_mtim.tv_nsec) / 100);

    // A second edit: the cover removed, the title plain.
    tags::Edit e2;
    e2.title = "Plain";
    e2.cover = tags::Edit::Cover::Remove;
    e2.key = "";
    const tags::WriteResult w2 = tags::write(p, e2);
    CHECK(w2.status == tags::Status::Ok);
    const tags::ReadResult again = tags::read(p);
    CHECK(again.ok && again.tags == tags::applied(after.tags, e2) && !again.tags.cover && again.tags.title == "Plain");
    CHECK(tags::payloadHash(p) == hash0);
    CHECK(noLeftovers());
}

void testId3v1(const fs::path& p) {
    std::printf("MP3: ID3v1 (Latin-1 best fit)\n");
    tags::Edit e;
    e.title = "Şarkı ü";
    CHECK(tags::write(p, e).status == tags::Status::Ok);
    const Bytes b = readAll(p);
    CHECK(b.size() > 128 && std::memcmp(&b[b.size() - 128], "TAG", 3) == 0);
    if (b.size() > 128) {
        const std::string v1(reinterpret_cast<const char*>(&b[b.size() - 125]), 7);
        std::printf("    ID3v1 title: '%s'\n", st::toUtf8(std::wstring(reinterpret_cast<const uint8_t*>(v1.data()), reinterpret_cast<const uint8_t*>(v1.data()) + v1.size())).c_str());
        CHECK(v1 == std::string("Sarki \xFC"));
    }
}

void testSafety(const fs::path& source) {
    std::printf("Safety\n");
    const auto copy = [&](const char* name) {
        const fs::path p = g_dir / name;
        fs::copy_file(source, p, fs::copy_options::overwrite_existing);
        return p;
    };
    tags::Edit e;
    e.title = "Changed";
    if (geteuid() == 0) {   // root writes into a 0444 file anyway: nothing to check (containers, chroots)
        std::printf("    read-only: skipped (running as root)\n");
    } else {   // read-only
        const fs::path p = copy("readonly.flac");
        ::chmod(p.c_str(), 0444);
        const Bytes before = readAll(p);
        const tags::WriteResult w = tags::write(p, e);
        std::printf("    read-only: %s\n", tags::toString(w.status));
        CHECK(w.status == tags::Status::ReadOnly && readAll(p) == before && modeOf(p) == 0444);
        ::chmod(p.c_str(), 0644);
    }
    {   // a symbolic link: the target is rewritten, the link stays
        const fs::path target = copy("target.flac");
        const fs::path link = g_dir / "link.flac";
        fs::create_symlink(target.filename(), link);
        const tags::WriteResult w = tags::write(link, e);
        std::printf("    symlink: %s\n", tags::toString(w.status));
        CHECK(w.status == tags::Status::Ok && fs::is_symlink(link) && tags::read(target).tags.title == "Changed");
    }
    {   // a tampered temporary file: refused, the original untouched
        const fs::path p = copy("tamper.flac");
        const Bytes before = readAll(p);
        tags::WriteOptions o;
        o.tamper = [](const fs::path& temp) {
            std::fstream f(temp, std::ios::in | std::ios::out | std::ios::binary);
            f.seekp(-100, std::ios::end);
            const char x = 0x55;
            f.write(&x, 1);
        };
        const tags::WriteResult w = tags::write(p, e, o);
        std::printf("    tampered: %s (%s)\n", tags::toString(w.status), w.detail.c_str());
        CHECK(w.status == tags::Status::VerifyFailed && readAll(p) == before);
    }
    CHECK(tags::write(g_dir / "missing.flac", e).status == tags::Status::NotFound);
    {
        const fs::path fake = g_dir / "fake.m4a";
        std::ofstream(fake) << "not an mp4 file at all, just text";
        const tags::WriteResult w = tags::write(fake, e);
        std::printf("    fake m4a: %s\n", tags::toString(w.status));
        CHECK(w.status == tags::Status::Unsupported);
    }
    CHECK(noLeftovers());
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const bool keep = argc > 1 && std::strcmp(argv[1], "--keep") == 0;
    g_dir = fs::temp_directory_path() / ("ShadeTube-tags-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);

    CHECK(tags::writableExtension("a.MP3") && tags::writableExtension("a.flac") && tags::writableExtension("a.m4a"));
    CHECK(!tags::writableExtension("a.wav") && !tags::writableExtension("a.ogg"));

    const fs::path mp3 = g_dir / "song.mp3", flac = g_dir / "song.flac", m4a = g_dir / "song.m4a", fast = g_dir / "fast.m4a";
    const fs::path named = g_dir / "Şarkı \xF0\x9D\x84\x9E.flac";
    const bool made = encode(mp3, "mp3", AV_CODEC_ID_MP3, 192000, "id3v2_version=3:write_id3v1=1") &&
                      encode(flac, "flac", AV_CODEC_ID_FLAC, 0, nullptr) && encode(m4a, "ipod", AV_CODEC_ID_AAC, 160000, nullptr) &&
                      encode(fast, "ipod", AV_CODEC_ID_AAC, 160000, "movflags=+faststart") &&
                      encode(named, "flac", AV_CODEC_ID_FLAC, 0, nullptr);
    CHECK(made);
    if (made) {
        roundTrip("MP3 (ID3v2.3 + ID3v1)", mp3);
        testId3v1(mp3);
        roundTrip("FLAC", flac);
        roundTrip("M4A (moov after mdat)", m4a);
        roundTrip("M4A (faststart: moov before mdat)", fast);
        roundTrip("FLAC with a Turkish / non-BMP file name", named);
        testSafety(flac);
    }
    if (!keep) fs::remove_all(g_dir, ec);
    std::printf(g_failures ? "%d FAILURE(S)\n" : "all tag checks passed\n", g_failures);
    return g_failures ? 1 : 0;
}
