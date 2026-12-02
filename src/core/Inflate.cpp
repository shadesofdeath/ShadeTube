#include "core/Inflate.h"

#include <cstdint>
#include <utility>

namespace st {

namespace {

constexpr int kMaxBits = 15, kMaxLCodes = 286, kMaxDCodes = 30, kFixLCodes = 288;

struct Huffman {
    short count[kMaxBits + 1];   // number of codes of each length
    short symbol[kFixLCodes];    // symbols ordered by code
};

// Builds a canonical Huffman table from code lengths. Returns 0 for a complete code, > 0 for an incomplete one and
// < 0 for an over-subscribed (invalid) one.
int construct(Huffman& h, const short* length, int n) {
    for (short& c : h.count) c = 0;
    for (int s = 0; s < n; ++s) ++h.count[length[s]];
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= kMaxBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left;
    }
    short offs[kMaxBits + 1]{};
    for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = static_cast<short>(offs[len] + h.count[len]);
    for (int s = 0; s < n; ++s)
        if (length[s] != 0) h.symbol[offs[length[s]]++] = static_cast<short>(s);
    return left;
}

class Inflater {
public:
    Inflater(std::string_view in, std::string& out, size_t limit) : in_(in), out_(out), limit_(limit) {}

    void run() {
        int last = 0;
        do {
            last = bits(1);
            switch (bits(2)) {
            case 0: stored(); break;
            case 1: fixed(); break;
            case 2: dynamic(); break;
            default: bad();
            }
        } while (!last);
    }
    size_t consumed() const { return pos_; }   // input bytes read (the last one maybe in part)

private:
    [[noreturn]] static void bad() { throw InflateError("damaged deflate data"); }

    int bits(int need) {
        uint32_t val = bitBuf_;
        while (bitCnt_ < need) {
            if (pos_ >= in_.size()) bad();
            val |= static_cast<uint32_t>(static_cast<uint8_t>(in_[pos_++])) << bitCnt_;
            bitCnt_ += 8;
        }
        bitBuf_ = val >> need;
        bitCnt_ -= need;
        return static_cast<int>(val & ((1u << need) - 1));
    }

    void stored() {
        bitBuf_ = 0;   // to a byte boundary
        bitCnt_ = 0;
        if (pos_ + 4 > in_.size()) bad();
        auto byte = [&](size_t i) { return static_cast<unsigned>(static_cast<uint8_t>(in_[i])); };
        const unsigned len = byte(pos_) | byte(pos_ + 1) << 8;
        const unsigned nlen = byte(pos_ + 2) | byte(pos_ + 3) << 8;
        pos_ += 4;
        if (len != (~nlen & 0xffffu) || pos_ + len > in_.size() || out_.size() + len > limit_) bad();
        out_.append(in_.data() + pos_, len);
        pos_ += len;
    }

    int decode(const Huffman& h) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            code |= bits(1);
            const int count = h.count[len];
            if (code - count < first) return h.symbol[index + (code - first)];
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        bad();
    }

    void codes(const Huffman& lencode, const Huffman& distcode) {
        static constexpr short kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr short kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr short kDistBase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,    65,    97,    129,
                                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        static constexpr short kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            int symbol = decode(lencode);
            if (symbol < 256) {
                if (out_.size() >= limit_) bad();
                out_.push_back(static_cast<char>(symbol));
            } else if (symbol == 256) {
                return;
            } else {
                symbol -= 257;
                if (symbol >= 29) bad();
                const size_t len = static_cast<size_t>(kLenBase[symbol] + bits(kLenExtra[symbol]));
                const int dsym = decode(distcode);
                if (dsym < 0 || dsym >= 30) bad();
                const size_t dist = static_cast<size_t>(kDistBase[dsym] + bits(kDistExtra[dsym]));
                if (dist > out_.size() || out_.size() + len > limit_) bad();
                const size_t from = out_.size() - dist;
                for (size_t i = 0; i < len; ++i) {
                    const char c = out_[from + i];   // may overlap the bytes being written
                    out_.push_back(c);
                }
            }
        }
    }

    void fixed() {
        static const auto tables = [] {
            std::pair<Huffman, Huffman> t{};
            short lengths[kFixLCodes];
            int s = 0;
            for (; s < 144; ++s) lengths[s] = 8;
            for (; s < 256; ++s) lengths[s] = 9;
            for (; s < 280; ++s) lengths[s] = 7;
            for (; s < kFixLCodes; ++s) lengths[s] = 8;
            construct(t.first, lengths, kFixLCodes);
            for (s = 0; s < kMaxDCodes; ++s) lengths[s] = 5;
            construct(t.second, lengths, kMaxDCodes);
            return t;
        }();
        codes(tables.first, tables.second);
    }

    void dynamic() {
        static constexpr short kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const int nlen = bits(5) + 257, ndist = bits(5) + 1, ncode = bits(4) + 4;
        if (nlen > kMaxLCodes || ndist > kMaxDCodes) bad();
        short lengths[kMaxLCodes + kMaxDCodes]{};
        int index = 0;
        for (; index < ncode; ++index) lengths[kOrder[index]] = static_cast<short>(bits(3));
        for (; index < 19; ++index) lengths[kOrder[index]] = 0;
        Huffman lencode{}, distcode{};
        if (construct(lencode, lengths, 19) != 0) bad();   // the code-length code must be complete
        index = 0;
        while (index < nlen + ndist) {
            int symbol = decode(lencode);
            if (symbol < 16) {
                lengths[index++] = static_cast<short>(symbol);
                continue;
            }
            short len = 0;
            if (symbol == 16) {
                if (index == 0) bad();
                len = lengths[index - 1];
                symbol = 3 + bits(2);
            } else if (symbol == 17) {
                symbol = 3 + bits(3);
            } else {
                symbol = 11 + bits(7);
            }
            if (index + symbol > nlen + ndist) bad();
            while (symbol--) lengths[index++] = len;
        }
        if (lengths[256] == 0) bad();   // no end-of-block code
        // An incomplete code is only allowed when it has a single code (RFC 1951 / zlib behaviour).
        int err = construct(lencode, lengths, nlen);
        if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) bad();
        err = construct(distcode, lengths + nlen, ndist);
        if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) bad();
        codes(lencode, distcode);
    }

    std::string_view in_;
    std::string& out_;
    size_t limit_;
    size_t pos_ = 0;
    uint32_t bitBuf_ = 0;
    int bitCnt_ = 0;
};

uint32_t adler32(std::string_view s) {
    uint32_t a = 1, b = 0;
    for (const char ch : s) {
        a = (a + static_cast<uint8_t>(ch)) % 65521;
        b = (b + a) % 65521;
    }
    return b << 16 | a;
}

} // namespace

std::string inflateRaw(std::string_view compressed, size_t limit) {
    std::string out;
    Inflater(compressed, out, limit).run();
    return out;
}

std::string inflateZlib(std::string_view compressed, size_t limit) {
    // CMF / FLG: deflate with a window up to 32 KB, the header's check bits right, no preset dictionary.
    if (compressed.size() < 6) throw InflateError("zlib stream too short");
    const auto cmf = static_cast<uint8_t>(compressed[0]), flg = static_cast<uint8_t>(compressed[1]);
    if ((cmf & 0x0f) != 8 || (cmf >> 4) > 7 || (cmf * 256u + flg) % 31 != 0 || (flg & 0x20))
        throw InflateError("not a zlib stream");
    std::string out;
    Inflater in(compressed.substr(2), out, limit);
    in.run();
    const size_t end = 2 + in.consumed();
    if (end + 4 > compressed.size()) throw InflateError("zlib stream without its checksum");
    uint32_t want = 0;
    for (size_t i = 0; i < 4; ++i) want = want << 8 | static_cast<uint8_t>(compressed[end + i]);
    if (want != adler32(out)) throw InflateError("zlib checksum mismatch");
    return out;
}

} // namespace st
