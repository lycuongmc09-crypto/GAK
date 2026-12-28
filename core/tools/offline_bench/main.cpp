// offline_bench — headless offline frame-interpolation benchmark for FgEngine.
//
// Dependencies: C++20 stdlib + fg_engine.h only (no zlib/libpng/stb).
// Image I/O: PNG read (8-bit RGB/RGBA, non-interlaced, filters 0-4, stored/fixed/dynamic
//            deflate), PNG write (RGBA8, zlib stored blocks), PPM P6 read/write.

#include "fg_engine.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ============================================================================
// Checksums
// ============================================================================

const uint32_t* crc32_table() {
    static const std::vector<uint32_t> table = [] {
        std::vector<uint32_t> t(256, 0);
        for (uint32_t n = 0; n < 256; ++n) {
            uint32_t c = n;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[n] = c;
        }
        return t;
    }();
    return table.data();
}

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    const uint32_t* table = crc32_table();
    uint32_t c = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

uint32_t adler32_calc(const uint8_t* data, size_t len) {
    constexpr uint32_t kMod = 65521u;
    uint32_t a = 1u;
    uint32_t b = 0u;
    while (len > 0) {
        size_t chunk = (len < 5552u) ? len : 5552u;
        len -= chunk;
        while (chunk-- > 0) {
            a += *data++;
            b += a;
        }
        a %= kMod;
        b %= kMod;
    }
    return (b << 16) | a;
}

void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
}

uint32_t get_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

// ============================================================================
// DEFLATE / zlib inflate (canonical Huffman, bit-by-bit decode)
// ============================================================================

constexpr int kMaxCodeBits = 15;

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint64_t bitbuf = 0;
    int bitcnt = 0;
    bool eof = false;

    bool ensure(int n) {
        while (bitcnt < n) {
            if (pos >= size) return false;
            bitbuf |= static_cast<uint64_t>(data[pos++]) << bitcnt;
            bitcnt += 8;
        }
        return true;
    }

    // Reads n bits (0..24), LSB-first. Sets eof and returns 0 if input is exhausted.
    uint32_t get(int n) {
        if (n <= 0) return 0u;
        if (!ensure(n)) {
            eof = true;
            return 0u;
        }
        uint32_t v = static_cast<uint32_t>(bitbuf & ((1ull << n) - 1ull));
        bitbuf >>= n;
        bitcnt -= n;
        return v;
    }

    // Discards bits up to the next byte boundary.
    void align_byte() {
        int drop = bitcnt & 7;
        bitbuf >>= drop;
        bitcnt -= drop;
    }

    // Reads one byte; only valid when byte-aligned (bitcnt % 8 == 0).
    bool read_aligned_byte(uint8_t& out) {
        if (bitcnt >= 8) {
            out = static_cast<uint8_t>(bitbuf & 0xFFu);
            bitbuf >>= 8;
            bitcnt -= 8;
            return true;
        }
        if (pos >= size) return false;
        out = data[pos++];
        return true;
    }
};

struct Huffman {
    int count[kMaxCodeBits + 1] = {};
    std::vector<int> symbol;
};

// Builds canonical Huffman decode tables.
// Returns 0 for a complete code, > 0 for an incomplete code, < 0 for an invalid one.
int huffman_construct(Huffman& h, const int* lengths, int n) {
    for (int len = 0; len <= kMaxCodeBits; ++len) h.count[len] = 0;
    for (int s = 0; s < n; ++s) {
        if (lengths[s] < 0 || lengths[s] > kMaxCodeBits) return -1;
        h.count[lengths[s]]++;
    }
    h.symbol.assign(static_cast<size_t>(n), 0);
    if (h.count[0] == n) return 0; // no codes at all

    int left = 1;
    for (int len = 1; len <= kMaxCodeBits; ++len) {
        left <<= 1;
        left -= h.count[len];
        if (left < 0) return left; // over-subscribed
    }

    int offs[kMaxCodeBits + 1] = {};
    offs[1] = 0;
    for (int len = 1; len < kMaxCodeBits; ++len) {
        offs[len + 1] = offs[len] + h.count[len];
    }
    for (int s = 0; s < n; ++s) {
        if (lengths[s] != 0) {
            h.symbol[static_cast<size_t>(offs[lengths[s]]++)] = s;
        }
    }
    return left;
}

int huffman_decode(BitReader& br, const Huffman& h) {
    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= kMaxCodeBits; ++len) {
        if (!br.ensure(1)) {
            br.eof = true;
            return -1;
        }
        code |= static_cast<int>(br.bitbuf & 1ull);
        br.bitbuf >>= 1;
        br.bitcnt -= 1;
        int count = h.count[len];
        if (code - count < first) {
            int si = index + (code - first);
            if (si < 0 || static_cast<size_t>(si) >= h.symbol.size()) return -1;
            return h.symbol[static_cast<size_t>(si)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

const int kLenBase[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
const int kLenExtra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
const int kDistBase[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
const int kDistExtra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};
const int kCodeLengthOrder[19] = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

// Inflates a complete zlib stream (RFC 1950 + RFC 1951). Verifies Adler-32.
bool zlib_inflate(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out,
                  size_t max_out, std::string& err) {
    out.clear();
    if (in_size < 6) {
        err = "zlib stream too short";
        return false;
    }
    uint8_t cmf = in[0];
    uint8_t flg = in[1];
    if ((cmf & 0x0Fu) != 8u) {
        err = "unsupported zlib compression method";
        return false;
    }
    if ((cmf >> 4) > 7u) {
        err = "invalid zlib window size";
        return false;
    }
    if ((((static_cast<uint32_t>(cmf) << 8) | flg) % 31u) != 0u) {
        err = "bad zlib header checksum";
        return false;
    }
    if ((flg & 0x20u) != 0u) {
        err = "zlib preset dictionary not supported";
        return false;
    }

    out.reserve(max_out);

    BitReader br;
    br.data = in + 2;
    br.size = in_size - 2;

    Huffman litlen;
    Huffman dist;
    bool final_block = false;

    while (!final_block) {
        final_block = br.get(1) != 0u;
        uint32_t btype = br.get(2);
        if (br.eof) {
            err = "truncated deflate block header";
            return false;
        }

        if (btype == 0u) {
            br.align_byte();
            uint8_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
            if (!br.read_aligned_byte(b0) || !br.read_aligned_byte(b1) ||
                !br.read_aligned_byte(b2) || !br.read_aligned_byte(b3)) {
                err = "truncated stored block header";
                return false;
            }
            uint32_t len = static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8);
            uint32_t nlen = static_cast<uint32_t>(b2) | (static_cast<uint32_t>(b3) << 8);
            if ((len ^ 0xFFFFu) != nlen) {
                err = "stored block length check failed";
                return false;
            }
            if (out.size() + static_cast<size_t>(len) > max_out) {
                err = "inflated data exceeds expected size";
                return false;
            }
            for (uint32_t i = 0; i < len; ++i) {
                uint8_t b = 0;
                if (!br.read_aligned_byte(b)) {
                    err = "truncated stored block data";
                    return false;
                }
                out.push_back(b);
            }
        } else if (btype == 1u || btype == 2u) {
            if (btype == 1u) {
                int ll[288];
                for (int i = 0; i < 144; ++i) ll[i] = 8;
                for (int i = 144; i < 256; ++i) ll[i] = 9;
                for (int i = 256; i < 280; ++i) ll[i] = 7;
                for (int i = 280; i < 288; ++i) ll[i] = 8;
                huffman_construct(litlen, ll, 288);
                int dl[32];
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                huffman_construct(dist, dl, 32);
            } else {
                int hlit = static_cast<int>(br.get(5)) + 257;
                int hdist = static_cast<int>(br.get(5)) + 1;
                int hclen = static_cast<int>(br.get(4)) + 4;
                if (br.eof) {
                    err = "truncated dynamic block header";
                    return false;
                }
                if (hlit > 286 || hdist > 30) {
                    err = "invalid dynamic block counts";
                    return false;
                }
                int cl_lengths[19] = {};
                for (int i = 0; i < hclen; ++i) {
                    cl_lengths[kCodeLengthOrder[i]] = static_cast<int>(br.get(3));
                }
                if (br.eof) {
                    err = "truncated code-length code lengths";
                    return false;
                }
                Huffman cl;
                int cr = huffman_construct(cl, cl_lengths, 19);
                if (cr < 0) {
                    err = "over-subscribed code-length code";
                    return false;
                }
                if (cr > 0) {
                    err = "incomplete code-length code";
                    return false;
                }

                int lengths[320] = {};
                const int total = hlit + hdist;
                int idx = 0;
                while (idx < total) {
                    int sym = huffman_decode(br, cl);
                    if (sym < 0 || br.eof) {
                        err = "invalid code-length symbol";
                        return false;
                    }
                    if (sym < 16) {
                        lengths[idx++] = sym;
                    } else if (sym == 16) {
                        if (idx == 0) {
                            err = "length repeat with no previous symbol";
                            return false;
                        }
                        int prev = lengths[idx - 1];
                        int rep = 3 + static_cast<int>(br.get(2));
                        if (br.eof || idx + rep > total) {
                            err = "invalid length repeat";
                            return false;
                        }
                        for (int k = 0; k < rep; ++k) lengths[idx++] = prev;
                    } else if (sym == 17) {
                        int rep = 3 + static_cast<int>(br.get(3));
                        if (br.eof || idx + rep > total) {
                            err = "invalid zero repeat";
                            return false;
                        }
                        for (int k = 0; k < rep; ++k) lengths[idx++] = 0;
                    } else { // sym == 18
                        int rep = 11 + static_cast<int>(br.get(7));
                        if (br.eof || idx + rep > total) {
                            err = "invalid long zero repeat";
                            return false;
                        }
                        for (int k = 0; k < rep; ++k) lengths[idx++] = 0;
                    }
                }
                if (lengths[256] == 0) {
                    err = "dynamic block lacks end-of-block symbol";
                    return false;
                }
                int lr = huffman_construct(litlen, lengths, hlit);
                if (lr < 0) {
                    err = "over-subscribed literal/length code";
                    return false;
                }
                int dr = huffman_construct(dist, lengths + hlit, hdist);
                if (dr < 0) {
                    err = "over-subscribed distance code";
                    return false;
                }
            }

            for (;;) {
                int sym = huffman_decode(br, litlen);
                if (sym < 0 || br.eof) {
                    err = "invalid literal/length symbol";
                    return false;
                }
                if (sym < 256) {
                    if (out.size() + 1 > max_out) {
                        err = "inflated data exceeds expected size";
                        return false;
                    }
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    int lidx = sym - 257;
                    if (lidx >= 29) {
                        err = "invalid length symbol";
                        return false;
                    }
                    int len = kLenBase[lidx] + static_cast<int>(br.get(kLenExtra[lidx]));
                    if (br.eof) {
                        err = "truncated length extra bits";
                        return false;
                    }
                    int dsym = huffman_decode(br, dist);
                    if (dsym < 0 || br.eof) {
                        err = "invalid distance symbol";
                        return false;
                    }
                    if (dsym >= 30) {
                        err = "distance symbol out of range";
                        return false;
                    }
                    int d = kDistBase[dsym] + static_cast<int>(br.get(kDistExtra[dsym]));
                    if (br.eof) {
                        err = "truncated distance extra bits";
                        return false;
                    }
                    if (static_cast<size_t>(d) > out.size()) {
                        err = "distance points before start of output";
                        return false;
                    }
                    if (out.size() + static_cast<size_t>(len) > max_out) {
                        err = "inflated data exceeds expected size";
                        return false;
                    }
                    size_t src = out.size() - static_cast<size_t>(d);
                    for (int k = 0; k < len; ++k) {
                        out.push_back(out[src + static_cast<size_t>(k)]);
                    }
                }
            }
        } else {
            err = "invalid deflate block type 3";
            return false;
        }
    }

    br.align_byte();
    uint32_t expected = 0;
    for (int i = 0; i < 4; ++i) {
        uint8_t b = 0;
        if (!br.read_aligned_byte(b)) {
            err = "truncated adler32 trailer";
            return false;
        }
        expected = (expected << 8) | static_cast<uint32_t>(b);
    }
    uint32_t actual = adler32_calc(out.data(), out.size());
    if (actual != expected) {
        err = "adler32 mismatch";
        return false;
    }
    return true;
}

// ============================================================================
// Image + PNG / PPM codecs
// ============================================================================

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba; // width * height * 4, row-major, top-down
};

constexpr uint64_t kMaxPixels = 64ull * 1024ull * 1024ull;
const uint8_t kPngSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

uint8_t paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = std::abs(p - a);
    int pb = std::abs(p - b);
    int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
    if (pb <= pc) return static_cast<uint8_t>(b);
    return static_cast<uint8_t>(c);
}

bool png_decode(const std::vector<uint8_t>& file, Image& img, std::string& err) {
    if (file.size() < 8 || std::memcmp(file.data(), kPngSignature, 8) != 0) {
        err = "not a PNG file";
        return false;
    }
    size_t p = 8;
    uint32_t w = 0, h = 0;
    int bit_depth = 0;
    int color_type = -1;
    bool have_ihdr = false;
    bool have_iend = false;
    std::vector<uint8_t> idat;

    while (p + 12 <= file.size() && !have_iend) {
        uint32_t len = get_be32(file.data() + p);
        if (len > 0x7FFFFFFFu || static_cast<size_t>(len) > file.size() - p - 12) {
            err = "truncated PNG chunk";
            return false;
        }
        const uint8_t* type = file.data() + p + 4;
        const uint8_t* data = file.data() + p + 8;
        uint32_t crc_stored = get_be32(data + len);
        uint32_t crc_calc = crc32_update(0, type, 4 + static_cast<size_t>(len));
        if (crc_calc != crc_stored) {
            err = "PNG chunk CRC mismatch";
            return false;
        }
        if (std::memcmp(type, "IHDR", 4) == 0) {
            if (have_ihdr || len != 13) {
                err = "invalid IHDR chunk";
                return false;
            }
            w = get_be32(data);
            h = get_be32(data + 4);
            bit_depth = data[8];
            color_type = data[9];
            uint8_t comp = data[10];
            uint8_t filt = data[11];
            uint8_t interlace = data[12];
            if (w == 0 || h == 0 || w > 32768u || h > 32768u) {
                err = "unsupported PNG dimensions";
                return false;
            }
            if (bit_depth != 8) {
                err = "only 8-bit PNG supported";
                return false;
            }
            if (color_type != 2 && color_type != 6) {
                err = "only RGB (type 2) and RGBA (type 6) PNG supported";
                return false;
            }
            if (comp != 0 || filt != 0 || interlace != 0) {
                err = "unsupported PNG compression/filter/interlace method";
                return false;
            }
            if (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxPixels) {
                err = "PNG image too large";
                return false;
            }
            have_ihdr = true;
        } else if (std::memcmp(type, "IDAT", 4) == 0) {
            if (!have_ihdr) {
                err = "IDAT chunk before IHDR";
                return false;
            }
            idat.insert(idat.end(), data, data + len);
        } else if (std::memcmp(type, "IEND", 4) == 0) {
            have_iend = true;
        }
        // Unknown critical/ancillary chunks are ignored.
        p += 12 + static_cast<size_t>(len);
    }
    if (!have_ihdr) {
        err = "missing IHDR chunk";
        return false;
    }
    if (!have_iend) {
        err = "missing IEND chunk";
        return false;
    }
    if (idat.empty()) {
        err = "missing IDAT data";
        return false;
    }

    const int bpp = (color_type == 6) ? 4 : 3;
    const size_t stride = static_cast<size_t>(w) * static_cast<size_t>(bpp);
    const size_t raw_expected = (stride + 1) * static_cast<size_t>(h);

    std::vector<uint8_t> raw;
    if (!zlib_inflate(idat.data(), idat.size(), raw, raw_expected, err)) {
        return false;
    }
    if (raw.size() != raw_expected) {
        err = "PNG scanline data size mismatch";
        return false;
    }

    img.width = static_cast<int>(w);
    img.height = static_cast<int>(h);
    img.rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 255);

    std::vector<uint8_t> prev_row(stride, 0);
    std::vector<uint8_t> cur_row(stride, 0);
    const uint8_t* rp = raw.data();

    for (uint32_t y = 0; y < h; ++y) {
        uint8_t ftype = rp[0];
        const uint8_t* src = rp + 1;
        rp += stride + 1;

        for (size_t x = 0; x < stride; ++x) {
            uint8_t a = (x >= static_cast<size_t>(bpp)) ? cur_row[x - static_cast<size_t>(bpp)] : 0;
            uint8_t b = prev_row[x];
            uint8_t c = (x >= static_cast<size_t>(bpp)) ? prev_row[x - static_cast<size_t>(bpp)] : 0;
            uint8_t v = src[x];
            uint8_t r = 0;
            switch (ftype) {
                case 0:
                    r = v;
                    break;
                case 1:
                    r = static_cast<uint8_t>(v + a);
                    break;
                case 2:
                    r = static_cast<uint8_t>(v + b);
                    break;
                case 3:
                    r = static_cast<uint8_t>(v + static_cast<uint8_t>((static_cast<unsigned>(a) + static_cast<unsigned>(b)) >> 1));
                    break;
                case 4:
                    r = static_cast<uint8_t>(v + paeth_predictor(a, b, c));
                    break;
                default:
                    err = "invalid PNG filter type";
                    return false;
            }
            cur_row[x] = r;
        }

        uint8_t* dst = img.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
        if (bpp == 4) {
            std::memcpy(dst, cur_row.data(), stride);
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                dst[static_cast<size_t>(x) * 4 + 0] = cur_row[static_cast<size_t>(x) * 3 + 0];
                dst[static_cast<size_t>(x) * 4 + 1] = cur_row[static_cast<size_t>(x) * 3 + 1];
                dst[static_cast<size_t>(x) * 4 + 2] = cur_row[static_cast<size_t>(x) * 3 + 2];
                dst[static_cast<size_t>(x) * 4 + 3] = 255;
            }
        }
        prev_row.swap(cur_row);
    }
    return true;
}

void append_chunk(std::vector<uint8_t>& png, const char* type, const uint8_t* data, size_t len) {
    put_be32(png, static_cast<uint32_t>(len));
    size_t type_pos = png.size();
    png.insert(png.end(), type, type + 4);
    if (len > 0) png.insert(png.end(), data, data + len);
    uint32_t crc = crc32_update(0, png.data() + type_pos, 4 + len);
    put_be32(png, crc);
}

bool png_assemble(int width, int height, int color_type, const std::vector<uint8_t>& zstream,
                  std::vector<uint8_t>& out) {
    out.clear();
    out.insert(out.end(), kPngSignature, kPngSignature + 8);
    std::vector<uint8_t> ihdr;
    ihdr.reserve(13);
    put_be32(ihdr, static_cast<uint32_t>(width));
    put_be32(ihdr, static_cast<uint32_t>(height));
    ihdr.push_back(8);                          // bit depth
    ihdr.push_back(static_cast<uint8_t>(color_type));
    ihdr.push_back(0);                          // compression
    ihdr.push_back(0);                          // filter method
    ihdr.push_back(0);                          // interlace: none
    append_chunk(out, "IHDR", ihdr.data(), ihdr.size());
    append_chunk(out, "IDAT", zstream.data(), zstream.size());
    append_chunk(out, "IEND", nullptr, 0);
    return true;
}

// Wraps raw bytes in a zlib stream made of stored (uncompressed) deflate blocks.
void zlib_store(const std::vector<uint8_t>& raw, std::vector<uint8_t>& z) {
    z.clear();
    z.reserve(raw.size() + (raw.size() / 65535u) * 5u + 16u);
    z.push_back(0x78);
    z.push_back(0x01);
    size_t off = 0;
    do {
        size_t chunk = raw.size() - off;
        if (chunk > 65535u) chunk = 65535u;
        bool final_block = (off + chunk == raw.size());
        z.push_back(final_block ? 0x01 : 0x00); // BFINAL | BTYPE=00, byte aligned
        uint16_t l = static_cast<uint16_t>(chunk);
        uint16_t nl = static_cast<uint16_t>(~l);
        z.push_back(static_cast<uint8_t>(l & 0xFFu));
        z.push_back(static_cast<uint8_t>((l >> 8) & 0xFFu));
        z.push_back(static_cast<uint8_t>(nl & 0xFFu));
        z.push_back(static_cast<uint8_t>((nl >> 8) & 0xFFu));
        if (chunk > 0) z.insert(z.end(), raw.data() + off, raw.data() + off + chunk);
        off += chunk;
    } while (off < raw.size());
    put_be32(z, adler32_calc(raw.data(), raw.size()));
}

// Encodes RGBA image to PNG with a chosen output color type (2=RGB, 6=RGBA) and
// scanline filter (0..4, same filter for every row). Used by normal write and selftest.
bool png_encode_ex(const Image& img, int color_type, int filter_type,
                   std::vector<uint8_t>& out, std::string& err) {
    if (img.width <= 0 || img.height <= 0) {
        err = "cannot encode empty image";
        return false;
    }
    if (img.rgba.size() != static_cast<size_t>(img.width) * static_cast<size_t>(img.height) * 4) {
        err = "image buffer size mismatch";
        return false;
    }
    if (color_type != 2 && color_type != 6) {
        err = "invalid PNG color type";
        return false;
    }
    if (filter_type < 0 || filter_type > 4) {
        err = "invalid PNG filter type";
        return false;
    }

    const int bpp = (color_type == 6) ? 4 : 3;
    const size_t stride = static_cast<size_t>(img.width) * static_cast<size_t>(bpp);
    std::vector<uint8_t> raw((stride + 1) * static_cast<size_t>(img.height), 0);
    std::vector<uint8_t> cur(stride, 0);
    std::vector<uint8_t> prev(stride, 0);

    for (int y = 0; y < img.height; ++y) {
        const uint8_t* src = img.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(img.width) * 4;
        if (bpp == 4) {
            std::memcpy(cur.data(), src, stride);
        } else {
            for (int x = 0; x < img.width; ++x) {
                cur[static_cast<size_t>(x) * 3 + 0] = src[static_cast<size_t>(x) * 4 + 0];
                cur[static_cast<size_t>(x) * 3 + 1] = src[static_cast<size_t>(x) * 4 + 1];
                cur[static_cast<size_t>(x) * 3 + 2] = src[static_cast<size_t>(x) * 4 + 2];
            }
        }
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * (stride + 1);
        dst[0] = static_cast<uint8_t>(filter_type);
        for (size_t x = 0; x < stride; ++x) {
            int a = (x >= static_cast<size_t>(bpp)) ? cur[x - static_cast<size_t>(bpp)] : 0;
            int b = prev[x];
            int c = (x >= static_cast<size_t>(bpp)) ? prev[x - static_cast<size_t>(bpp)] : 0;
            int pred = 0;
            switch (filter_type) {
                case 0: pred = 0; break;
                case 1: pred = a; break;
                case 2: pred = b; break;
                case 3: pred = (a + b) >> 1; break;
                case 4: pred = paeth_predictor(a, b, c); break;
                default: break;
            }
            dst[1 + x] = static_cast<uint8_t>(static_cast<int>(cur[x]) - pred);
        }
        prev.swap(cur);
    }

    std::vector<uint8_t> z;
    zlib_store(raw, z);
    return png_assemble(img.width, img.height, color_type, z, out);
}

bool png_encode(const Image& img, std::vector<uint8_t>& out, std::string& err) {
    return png_encode_ex(img, 6, 0, out, err);
}

bool is_ppm_ws(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool ppm_decode(const std::vector<uint8_t>& file, Image& img, std::string& err) {
    if (file.size() < 2 || file[0] != 'P' || file[1] != '6') {
        err = "not a binary PPM (P6)";
        return false;
    }
    size_t p = 2;
    auto skip_ws_comments = [&]() {
        for (;;) {
            while (p < file.size() && is_ppm_ws(file[p])) ++p;
            if (p < file.size() && file[p] == '#') {
                while (p < file.size() && file[p] != '\n') ++p;
            } else {
                break;
            }
        }
    };
    auto read_int = [&](int& out) -> bool {
        skip_ws_comments();
        if (p >= file.size() || file[p] < '0' || file[p] > '9') return false;
        long v = 0;
        while (p < file.size() && file[p] >= '0' && file[p] <= '9') {
            v = v * 10 + static_cast<long>(file[p] - '0');
            if (v > 100000000L) return false;
            ++p;
        }
        out = static_cast<int>(v);
        return true;
    };

    int w = 0, h = 0, maxv = 0;
    if (!read_int(w) || !read_int(h) || !read_int(maxv)) {
        err = "invalid PPM header";
        return false;
    }
    if (w <= 0 || h <= 0 || maxv <= 0 || maxv > 255) {
        err = "unsupported PPM header values";
        return false;
    }
    if (static_cast<uint64_t>(w) * static_cast<uint64_t>(h) > kMaxPixels) {
        err = "PPM image too large";
        return false;
    }
    if (p >= file.size() || !is_ppm_ws(file[p])) {
        err = "malformed PPM header terminator";
        return false;
    }
    ++p; // exactly one whitespace byte after maxval
    size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 3;
    if (file.size() - p < need) {
        err = "truncated PPM pixel data";
        return false;
    }

    img.width = w;
    img.height = h;
    img.rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 255);
    const uint8_t* src = file.data() + p;
    size_t count = static_cast<size_t>(w) * static_cast<size_t>(h);
    if (maxv == 255) {
        for (size_t i = 0; i < count; ++i) {
            img.rgba[i * 4 + 0] = src[i * 3 + 0];
            img.rgba[i * 4 + 1] = src[i * 3 + 1];
            img.rgba[i * 4 + 2] = src[i * 3 + 2];
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            for (int ch = 0; ch < 3; ++ch) {
                int v = src[i * 3 + ch];
                img.rgba[i * 4 + ch] = static_cast<uint8_t>((v * 255 + maxv / 2) / maxv);
            }
        }
    }
    return true;
}

void ppm_encode(const Image& img, std::vector<uint8_t>& out) {
    char header[64];
    int n = std::snprintf(header, sizeof(header), "P6\n%d %d\n255\n", img.width, img.height);
    out.clear();
    if (n > 0) out.insert(out.end(), header, header + n);
    size_t count = static_cast<size_t>(img.width) * static_cast<size_t>(img.height);
    out.reserve(out.size() + count * 3);
    for (size_t i = 0; i < count; ++i) {
        out.push_back(img.rgba[i * 4 + 0]);
        out.push_back(img.rgba[i * 4 + 1]);
        out.push_back(img.rgba[i * 4 + 2]);
    }
}

// ============================================================================
// File helpers
// ============================================================================

bool read_file(const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open input file: " + path;
        return false;
    }
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        err = "cannot seek input file: " + path;
        return false;
    }
    long sz = std::ftell(f);
    if (sz < 0) {
        std::fclose(f);
        err = "cannot determine input file size: " + path;
        return false;
    }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    size_t got = 0;
    if (sz > 0) got = std::fread(out.data(), 1, static_cast<size_t>(sz), f);
    std::fclose(f);
    if (got != static_cast<size_t>(sz)) {
        err = "short read: " + path;
        return false;
    }
    return true;
}

bool write_file(const std::string& path, const uint8_t* data, size_t len, std::string& err) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot open output file: " + path;
        return false;
    }
    bool ok = true;
    if (len > 0 && std::fwrite(data, 1, len, f) != len) ok = false;
    if (std::fclose(f) != 0) ok = false;
    if (!ok) err = "failed to write file: " + path;
    return ok;
}

bool ensure_parent_dir(const std::string& path) {
    fs::path parent = fs::path(path).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    if (fs::is_directory(parent, ec)) return true;
    fs::create_directories(parent, ec);
    ec.clear();
    return fs::is_directory(parent, ec);
}

bool load_image(const std::string& path, Image& img, std::string& err) {
    std::vector<uint8_t> bytes;
    if (!read_file(path, bytes, err)) return false;
    if (bytes.size() >= 8 && std::memcmp(bytes.data(), kPngSignature, 8) == 0) {
        if (!png_decode(bytes, img, err)) {
            err = path + ": " + err;
            return false;
        }
        return true;
    }
    if (bytes.size() >= 2 && bytes[0] == 'P' && bytes[1] == '6') {
        if (!ppm_decode(bytes, img, err)) {
            err = path + ": " + err;
            return false;
        }
        return true;
    }
    err = path + ": unsupported image format (expected PNG 8-bit RGB/RGBA or PPM P6)";
    return false;
}

// ============================================================================
// Quality metrics (RGB channels only, alpha ignored)
// ============================================================================

double compute_psnr(const Image& a, const Image& b) {
    if (a.width != b.width || a.height != b.height) return std::numeric_limits<double>::quiet_NaN();
    size_t count = static_cast<size_t>(a.width) * static_cast<size_t>(a.height);
    if (count == 0) return std::numeric_limits<double>::quiet_NaN();
    double sum_sq = 0.0;
    for (size_t i = 0; i < count; ++i) {
        for (int ch = 0; ch < 3; ++ch) {
            double d = static_cast<double>(a.rgba[i * 4 + ch]) - static_cast<double>(b.rgba[i * 4 + ch]);
            sum_sq += d * d;
        }
    }
    double mse = sum_sq / (static_cast<double>(count) * 3.0);
    if (mse <= 0.0) return std::numeric_limits<double>::infinity();
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

// SSIM averaged over 8x8 non-overlapping luma-agnostic windows per RGB channel
// (edge windows are truncated to the image border).
double compute_ssim(const Image& a, const Image& b) {
    if (a.width != b.width || a.height != b.height) return std::numeric_limits<double>::quiet_NaN();
    const double c1 = (0.01 * 255.0) * (0.01 * 255.0);
    const double c2 = (0.03 * 255.0) * (0.03 * 255.0);
    const int win = 8;
    double total = 0.0;
    long long windows = 0;
    for (int ch = 0; ch < 3; ++ch) {
        for (int y0 = 0; y0 < a.height; y0 += win) {
            int wh = std::min(win, a.height - y0);
            for (int x0 = 0; x0 < a.width; x0 += win) {
                int ww = std::min(win, a.width - x0);
                double n = static_cast<double>(ww) * static_cast<double>(wh);
                double sx = 0.0, sy = 0.0, sxx = 0.0, syy = 0.0, sxy = 0.0;
                for (int dy = 0; dy < wh; ++dy) {
                    const uint8_t* ra = a.rgba.data() + (static_cast<size_t>(y0 + dy) * static_cast<size_t>(a.width) + static_cast<size_t>(x0)) * 4;
                    const uint8_t* rb = b.rgba.data() + (static_cast<size_t>(y0 + dy) * static_cast<size_t>(b.width) + static_cast<size_t>(x0)) * 4;
                    for (int dx = 0; dx < ww; ++dx) {
                        double x = static_cast<double>(ra[dx * 4 + ch]);
                        double y = static_cast<double>(rb[dx * 4 + ch]);
                        sx += x;
                        sy += y;
                        sxx += x * x;
                        syy += y * y;
                        sxy += x * y;
                    }
                }
                double mx = sx / n;
                double my = sy / n;
                double varx = sxx / n - mx * mx;
                double vary = syy / n - my * my;
                double cov = sxy / n - mx * my;
                if (varx < 0.0) varx = 0.0;
                if (vary < 0.0) vary = 0.0;
                double num = (2.0 * mx * my + c1) * (2.0 * cov + c2);
                double den = (mx * mx + my * my + c1) * (varx + vary + c2);
                total += num / den;
                ++windows;
            }
        }
    }
    if (windows == 0) return std::numeric_limits<double>::quiet_NaN();
    return total / static_cast<double>(windows);
}

// ============================================================================
// Synthetic test pair generation
// ============================================================================

Image synth_frame(int w, int h, double block_cx, double block_cy) {
    Image img;
    img.width = w;
    img.height = h;
    img.rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 255);

    const int hud_h = std::max(4, h / 10);
    const int margin = std::max(2, w / 20);
    const int block = std::max(8, std::min(w, h) / 7);
    const double half = 0.5 * static_cast<double>(block);
    const double core_r2 = half * half * 0.12;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            double fx = (w > 1) ? static_cast<double>(x) / static_cast<double>(w - 1) : 0.0;
            double fy = (h > 1) ? static_cast<double>(y) / static_cast<double>(h - 1) : 0.0;
            double r = 16.0 + 28.0 * fx + 14.0 * fy;
            double g = 22.0 + 20.0 * fx + 26.0 * fy;
            double b = 34.0 + 34.0 * (1.0 - fx) + 12.0 * fy;
            if ((((x / 8) + (y / 8)) & 1) != 0) {
                r += 7.0;
                g += 7.0;
                b += 7.0;
            }

            double dx = static_cast<double>(x) + 0.5 - block_cx;
            double dy = static_cast<double>(y) + 0.5 - block_cy;
            if (std::fabs(dx) < half && std::fabs(dy) < half) {
                bool checker = (((x / 4) + (y / 4)) & 1) != 0;
                r = checker ? 252.0 : 224.0;
                g = checker ? 196.0 : 150.0;
                b = checker ? 64.0 : 38.0;
                if (dx * dx + dy * dy < core_r2) {
                    r = 255.0;
                    g = 240.0;
                    b = 170.0;
                }
            }

            if (y < hud_h) {
                r = 14.0;
                g = 16.0;
                b = 22.0;
                bool bar = (x >= margin && x < w - margin) &&
                           (((x / 6) % 4) == 1) &&
                           (y >= hud_h / 4 && y < (hud_h * 3) / 4);
                if (bar) {
                    r = 236.0;
                    g = 236.0;
                    b = 240.0;
                }
                if (y == hud_h - 1) {
                    r = 70.0;
                    g = 120.0;
                    b = 200.0;
                }
            }

            size_t i = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4;
            img.rgba[i + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(r)), 0, 255));
            img.rgba[i + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(g)), 0, 255));
            img.rgba[i + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b)), 0, 255));
            img.rgba[i + 3] = 255;
        }
    }
    return img;
}

int run_gen_pair(const std::string& dir_str, int w, int h) {
    if (w < 16 || h < 16 || w > 8192 || h > 8192 ||
        static_cast<int64_t>(w) * static_cast<int64_t>(h) > static_cast<int64_t>(kMaxPixels)) {
        std::fprintf(stderr, "offline_bench: --width/--height out of range (16..8192, <= 64M pixels)\n");
        return 1;
    }
    std::error_code ec;
    fs::path dir(dir_str);
    if (!dir.empty()) {
        fs::create_directories(dir, ec);
        ec.clear();
        if (!fs::is_directory(dir, ec)) {
            std::fprintf(stderr, "offline_bench: cannot create directory: %s\n", dir_str.c_str());
            return 1;
        }
    }

    // Bright textured block moves linearly right by 16% of width between prev and curr;
    // gt places the block at the exact temporal midpoint (t = 0.5). HUD strip is static.
    const double travel = std::max(4.0, 0.16 * static_cast<double>(w));
    const double cy = 0.5 * static_cast<double>(h);
    Image prev = synth_frame(w, h, 0.5 * w - 0.5 * travel, cy);
    Image curr = synth_frame(w, h, 0.5 * w + 0.5 * travel, cy);
    Image gt = synth_frame(w, h, 0.5 * w, cy);

    const fs::path prev_path = dir / "prev.ppm";
    const fs::path curr_path = dir / "curr.ppm";
    const fs::path gt_path = dir / "gt.ppm";

    struct OutFile {
        fs::path path;
        const Image* img;
    };
    const OutFile files[3] = {{prev_path, &prev}, {curr_path, &curr}, {gt_path, &gt}};
    for (const OutFile& of : files) {
        std::vector<uint8_t> bytes;
        ppm_encode(*of.img, bytes);
        std::string err;
        if (!write_file(of.path.string(), bytes.data(), bytes.size(), err)) {
            std::fprintf(stderr, "offline_bench: %s\n", err.c_str());
            return 1;
        }
    }

    std::printf("gen_pair_dir=%s\n", dir_str.c_str());
    std::printf("width=%d\n", w);
    std::printf("height=%d\n", h);
    std::printf("prev=%s\n", prev_path.string().c_str());
    std::printf("curr=%s\n", curr_path.string().c_str());
    std::printf("gt=%s\n", gt_path.string().c_str());
    std::printf("status=ok\n");
    return 0;
}

// ============================================================================
// Formatting helpers
// ============================================================================

std::string fmt_double(double v, int prec) {
    if (std::isnan(v)) return "nan";
    if (std::isinf(v)) return v > 0.0 ? "inf" : "-inf";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", prec, v);
    return std::string(buf);
}

const char* safe_status(FgStatus st) {
    const char* s = fg_status_to_string(st);
    return s ? s : "unknown";
}

// ============================================================================
// Selftest (no Vulkan required)
// ============================================================================

struct BitWriter {
    std::vector<uint8_t> bytes;
    uint64_t bitbuf = 0;
    int bitcnt = 0;

    void put_lsb(uint32_t value, int n) {
        bitbuf |= static_cast<uint64_t>(value) << bitcnt;
        bitcnt += n;
        while (bitcnt >= 8) {
            bytes.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
            bitbuf >>= 8;
            bitcnt -= 8;
        }
    }

    // Huffman codes are packed MSB-first in DEFLATE.
    void put_code(uint32_t code, int n) {
        for (int i = n - 1; i >= 0; --i) {
            put_lsb((code >> i) & 1u, 1);
        }
    }

    void flush() {
        if (bitcnt > 0) {
            bytes.push_back(static_cast<uint8_t>(bitbuf & 0xFFu));
            bitbuf = 0;
            bitcnt = 0;
        }
    }
};

// Independent deflate encoder using one fixed-Huffman block of literal bytes only.
// Exercises the Huffman decode path of the inflater in selftest.
std::vector<uint8_t> zlib_fixed_literals(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> z;
    z.push_back(0x78);
    z.push_back(0x01);
    BitWriter bw;
    bw.put_lsb(3u, 3); // BFINAL=1, BTYPE=01 (fixed Huffman)
    for (uint8_t b : raw) {
        if (b <= 143) {
            bw.put_code(0x30u + static_cast<uint32_t>(b), 8);
        } else {
            bw.put_code(0x190u + static_cast<uint32_t>(b - 144), 9);
        }
    }
    bw.put_code(0u, 7); // end-of-block symbol 256
    bw.flush();
    z.insert(z.end(), bw.bytes.begin(), bw.bytes.end());
    put_be32(z, adler32_calc(raw.data(), raw.size()));
    return z;
}

Image make_const_image(int w, int h, uint8_t v) {
    Image img;
    img.width = w;
    img.height = h;
    img.rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 255);
    for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i) {
        img.rgba[i * 4 + 0] = v;
        img.rgba[i * 4 + 1] = v;
        img.rgba[i * 4 + 2] = v;
    }
    return img;
}

int run_selftest() {
    int failures = 0;
    auto check = [&](bool cond, const char* name) {
        std::printf("selftest.%s=%s\n", name, cond ? "ok" : "FAIL");
        if (!cond) ++failures;
    };

    // Synthetic RGBA image with gradients, hard edges and varying alpha.
    Image a;
    a.width = 67;
    a.height = 43;
    a.rgba.resize(static_cast<size_t>(a.width) * static_cast<size_t>(a.height) * 4);
    for (int y = 0; y < a.height; ++y) {
        for (int x = 0; x < a.width; ++x) {
            size_t i = (static_cast<size_t>(y) * static_cast<size_t>(a.width) + static_cast<size_t>(x)) * 4;
            a.rgba[i + 0] = static_cast<uint8_t>((x * 7 + y * 3) & 0xFF);
            a.rgba[i + 1] = static_cast<uint8_t>((x * 2 + y * 11 + 40) & 0xFF);
            a.rgba[i + 2] = static_cast<uint8_t>((x ^ (y * 5)) & 0xFF);
            a.rgba[i + 3] = static_cast<uint8_t>(200 + ((x + y) % 56));
        }
    }

    // 1) PNG RGBA roundtrip through every filter type (stored deflate blocks).
    for (int f = 0; f <= 4; ++f) {
        std::vector<uint8_t> enc;
        Image dec;
        std::string err;
        bool ok = png_encode_ex(a, 6, f, enc, err);
        if (ok) ok = png_decode(enc, dec, err);
        if (ok) ok = (dec.width == a.width && dec.height == a.height && dec.rgba == a.rgba);
        char name[40];
        std::snprintf(name, sizeof(name), "png_rgba_filter%d", f);
        check(ok, name);
    }

    // 2) PNG RGB (color type 2) roundtrip; decoded alpha must be 255.
    {
        std::vector<uint8_t> enc;
        Image dec;
        std::string err;
        bool ok = png_encode_ex(a, 2, 4, enc, err);
        if (ok) ok = png_decode(enc, dec, err);
        if (ok) {
            ok = (dec.width == a.width && dec.height == a.height);
            for (size_t i = 0; ok && i < static_cast<size_t>(a.width) * a.height; ++i) {
                ok = dec.rgba[i * 4 + 0] == a.rgba[i * 4 + 0] &&
                     dec.rgba[i * 4 + 1] == a.rgba[i * 4 + 1] &&
                     dec.rgba[i * 4 + 2] == a.rgba[i * 4 + 2] &&
                     dec.rgba[i * 4 + 3] == 255;
            }
        }
        check(ok, "png_rgb_roundtrip");
    }

    // 3) Fixed-Huffman deflate stream through the PNG reader.
    {
        std::vector<uint8_t> raw;
        raw.reserve((static_cast<size_t>(a.width) * 4 + 1) * static_cast<size_t>(a.height));
        for (int y = 0; y < a.height; ++y) {
            raw.push_back(0);
            const uint8_t* row = a.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(a.width) * 4;
            raw.insert(raw.end(), row, row + static_cast<size_t>(a.width) * 4);
        }
        std::vector<uint8_t> z = zlib_fixed_literals(raw);
        std::vector<uint8_t> enc;
        png_assemble(a.width, a.height, 6, z, enc);
        Image dec;
        std::string err;
        bool ok = png_decode(enc, dec, err);
        if (ok) ok = (dec.width == a.width && dec.height == a.height && dec.rgba == a.rgba);
        check(ok, "png_deflate_fixed_roundtrip");
    }

    // 4) PPM roundtrip.
    {
        std::vector<uint8_t> ppm;
        ppm_encode(a, ppm);
        Image dec;
        std::string err;
        bool ok = ppm_decode(ppm, dec, err);
        if (ok) {
            ok = (dec.width == a.width && dec.height == a.height);
            for (size_t i = 0; ok && i < static_cast<size_t>(a.width) * a.height; ++i) {
                ok = dec.rgba[i * 4 + 0] == a.rgba[i * 4 + 0] &&
                     dec.rgba[i * 4 + 1] == a.rgba[i * 4 + 1] &&
                     dec.rgba[i * 4 + 2] == a.rgba[i * 4 + 2] &&
                     dec.rgba[i * 4 + 3] == 255;
            }
        }
        check(ok, "ppm_roundtrip");
    }

    // 5) PSNR/SSIM of identical images.
    {
        double p = compute_psnr(a, a);
        double s = compute_ssim(a, a);
        check(std::isinf(p) && p > 0.0 && std::fabs(s - 1.0) < 1e-9, "psnr_ssim_identity");
    }

    // 6) PSNR/SSIM closed-form on constant images: 100 vs 110.
    {
        Image c1 = make_const_image(16, 16, 100);
        Image c2 = make_const_image(16, 16, 110);
        double p = compute_psnr(c1, c2);
        double expected_psnr = 10.0 * std::log10((255.0 * 255.0) / 100.0);
        check(std::fabs(p - expected_psnr) < 1e-9, "psnr_known_value");

        const double k1 = (0.01 * 255.0) * (0.01 * 255.0);
        const double k2 = (0.03 * 255.0) * (0.03 * 255.0);
        double expected_ssim = ((2.0 * 100.0 * 110.0 + k1) * (0.0 + k2)) /
                               ((100.0 * 100.0 + 110.0 * 110.0 + k1) * (0.0 + 0.0 + k2));
        double s = compute_ssim(c1, c2);
        check(std::fabs(s - expected_ssim) < 1e-12, "ssim_known_value");
    }

    // 7) Shifted copy: finite PSNR, SSIM strictly below identity.
    {
        Image shifted = a;
        for (int y = 0; y < a.height; ++y) {
            for (int x = 0; x < a.width; ++x) {
                int sx = (x + 3) % a.width;
                size_t di = (static_cast<size_t>(y) * static_cast<size_t>(a.width) + static_cast<size_t>(x)) * 4;
                size_t si = (static_cast<size_t>(y) * static_cast<size_t>(a.width) + static_cast<size_t>(sx)) * 4;
                for (int ch = 0; ch < 4; ++ch) shifted.rgba[di + ch] = a.rgba[si + ch];
            }
        }
        double p = compute_psnr(a, shifted);
        double s = compute_ssim(a, shifted);
        check(std::isfinite(p) && p > 0.0 && std::isfinite(s) && s < 0.999 && s > -1.0, "psnr_ssim_shifted");
    }

    std::printf("selftest_failures=%d\n", failures);
    std::printf("status=%s\n", failures == 0 ? "ok" : "error");
    return failures == 0 ? 0 : 1;
}

// ============================================================================
// CLI
// ============================================================================

struct Options {
    std::string prev_path;
    std::string curr_path;
    std::string out_path;
    std::string gt_path;
    std::string mode = "flow";
    float interp_t = 0.5f;
    float flow_scale = 0.5f;
    int iters = 10;
    std::string gen_pair_dir;
    int width = 640;
    int height = 360;
    bool have_width = false;
    bool have_height = false;
    bool selftest = false;
    bool help = false;
};

void print_usage() {
    std::printf(
        "offline_bench - headless offline frame interpolation benchmark for FgEngine\n"
        "\n"
        "Usage:\n"
        "  offline_bench --prev <file> --curr <file> --out <file.png> [options]\n"
        "  offline_bench --gen-pair <dir> [--width W] [--height H]\n"
        "  offline_bench --selftest\n"
        "  offline_bench --help\n"
        "\n"
        "Options:\n"
        "  --prev <file>         Previous frame (PNG 8-bit RGB/RGBA or PPM P6)\n"
        "  --curr <file>         Current frame (same dimensions as --prev)\n"
        "  --out <file>          Output PNG path (RGBA8)\n"
        "  --gt <file>           Optional ground-truth frame for PSNR/SSIM\n"
        "  --mode blend|flow     blend = FG_MODE_BLEND_2X, flow = FG_MODE_FLOW_2X (default: flow)\n"
        "  --interp-t <float>    Interpolation time in [0, 1] (default: 0.5)\n"
        "  --flow-scale <float>  Flow scale, clamped to [0.25, 1.0] (default: 0.5)\n"
        "  --iters <int>         Total calls, first is warmup, rest measured (default: 10, min 2)\n"
        "  --gen-pair <dir>      Write synthetic prev.ppm, curr.ppm, gt.ppm into <dir>\n"
        "  --width <int>         Width for --gen-pair (default: 640)\n"
        "  --height <int>        Height for --gen-pair (default: 360)\n"
        "  --selftest            Run PNG/PPM/PSNR/SSIM self-tests without Vulkan\n"
        "  --help                Show this help\n"
        "\n"
        "Output (key=value lines): mode=, gpu_total_ms=, gpu_flow_ms=, psnr_db=, ssim=,\n"
        "  frames_ok=, status=ok|no_vulkan|error\n"
        "Exit codes: 0 success, 2 Vulkan unavailable (FG_ERR_NO_VULKAN), 1 other error.\n");
}

bool parse_float_arg(const char* s, float& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    errno = 0;
    float v = std::strtof(s, &end);
    if (end == s || *end != '\0' || errno == ERANGE || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool parse_int_arg(const char* s, int& out) {
    if (!s || !*s) return false;
    char* end = nullptr;
    errno = 0;
    long v = std::strtol(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE || v < -2147483647L || v > 2147483647L) return false;
    out = static_cast<int>(v);
    return true;
}

bool parse_args(int argc, char** argv, Options& opt, std::string& err) {
    int i = 1;
    auto need = [&]() -> const char* {
        if (i + 1 >= argc) return nullptr;
        return argv[++i];
    };
    for (i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            opt.help = true;
            return true;
        } else if (a == "--selftest") {
            opt.selftest = true;
        } else if (a == "--prev") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.prev_path = v;
        } else if (a == "--curr") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.curr_path = v;
        } else if (a == "--out") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.out_path = v;
        } else if (a == "--gt") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.gt_path = v;
        } else if (a == "--mode") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.mode = v;
        } else if (a == "--interp-t") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            if (!parse_float_arg(v, opt.interp_t)) { err = "invalid float for --interp-t: " + std::string(v); return false; }
        } else if (a == "--flow-scale") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            if (!parse_float_arg(v, opt.flow_scale)) { err = "invalid float for --flow-scale: " + std::string(v); return false; }
        } else if (a == "--iters") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            if (!parse_int_arg(v, opt.iters)) { err = "invalid int for --iters: " + std::string(v); return false; }
        } else if (a == "--gen-pair") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            opt.gen_pair_dir = v;
        } else if (a == "--width") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            if (!parse_int_arg(v, opt.width)) { err = "invalid int for --width: " + std::string(v); return false; }
            opt.have_width = true;
        } else if (a == "--height") {
            const char* v = need();
            if (!v) { err = "missing value for " + a; return false; }
            if (!parse_int_arg(v, opt.height)) { err = "invalid int for --height: " + std::string(v); return false; }
            opt.have_height = true;
        } else {
            err = "unknown option: " + a;
            return false;
        }
    }
    return true;
}

int run_bench(const Options& opt) {
    if (opt.mode != "blend" && opt.mode != "flow") {
        std::fprintf(stderr, "offline_bench: --mode must be 'blend' or 'flow'\n");
        return 1;
    }
    if (opt.prev_path.empty() || opt.curr_path.empty() || opt.out_path.empty()) {
        std::fprintf(stderr, "offline_bench: --prev, --curr and --out are required (or use --gen-pair / --selftest)\n");
        return 1;
    }
    if (opt.iters < 2) {
        std::fprintf(stderr, "offline_bench: --iters must be >= 2 (1 warmup + at least 1 measured)\n");
        return 1;
    }
    if (!std::isfinite(opt.interp_t) || opt.interp_t < 0.0f || opt.interp_t > 1.0f) {
        std::fprintf(stderr, "offline_bench: --interp-t must be within [0, 1]\n");
        return 1;
    }

    auto fail = [&](const std::string& msg) -> int {
        std::fprintf(stderr, "offline_bench: %s\n", msg.c_str());
        std::printf("mode=%s\n", opt.mode.c_str());
        std::printf("frames_ok=0\n");
        std::printf("status=error\n");
        return 1;
    };

    std::string err;
    Image prev, curr, gt;
    if (!load_image(opt.prev_path, prev, err)) return fail(err);
    if (!load_image(opt.curr_path, curr, err)) return fail(err);
    if (prev.width != curr.width || prev.height != curr.height) {
        return fail("--prev and --curr must have identical dimensions");
    }
    const bool have_gt = !opt.gt_path.empty();
    if (have_gt) {
        if (!load_image(opt.gt_path, gt, err)) return fail(err);
        if (gt.width != prev.width || gt.height != prev.height) {
            return fail("--gt must have the same dimensions as --prev/--curr");
        }
    }

    const uint32_t w = static_cast<uint32_t>(prev.width);
    const uint32_t h = static_cast<uint32_t>(prev.height);
    const size_t stride = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> out(stride * static_cast<size_t>(h), 0);

    FgEngineConfig cfg;
    fg_engine_default_config(&cfg);
    cfg.mode = (opt.mode == "blend") ? FG_MODE_BLEND_2X : FG_MODE_FLOW_2X;
    cfg.flow_scale = std::clamp(opt.flow_scale, 0.25f, 1.0f);

    FgEngineCreateInfo ci{};
    ci.api_version = FG_ENGINE_API_VERSION;
    ci.enable_validation = 0;
    ci.enable_gpu_timestamps = 1;

    FgEngine* engine = nullptr;
    FgStatus st = fg_engine_create(&ci, &engine);
    if (st != FG_OK || engine == nullptr) {
        const bool no_vk = (st == FG_ERR_NO_VULKAN);
        std::fprintf(stderr, "offline_bench: fg_engine_create failed: %s (%d)\n",
                     safe_status(st), static_cast<int>(st));
        std::printf("mode=%s\n", opt.mode.c_str());
        std::printf("frames_ok=0\n");
        std::printf("status=%s\n", no_vk ? "no_vulkan" : "error");
        return no_vk ? 2 : 1;
    }

    auto engine_fail = [&](const char* what) -> int {
        std::fprintf(stderr, "offline_bench: %s failed: %s (%d)\n",
                     what, safe_status(st), static_cast<int>(st));
        fg_engine_destroy(engine);
        std::printf("mode=%s\n", opt.mode.c_str());
        std::printf("frames_ok=0\n");
        std::printf("status=error\n");
        return 1;
    };

    st = fg_engine_set_config(engine, &cfg);
    if (st != FG_OK) return engine_fail("fg_engine_set_config");

    // Warmup call (not measured).
    st = fg_engine_offline_interp_rgba8(engine, prev.rgba.data(), stride, curr.rgba.data(), stride,
                                        w, h, opt.interp_t, out.data(), stride);
    if (st != FG_OK) return engine_fail("warmup fg_engine_offline_interp_rgba8");

    fg_engine_reset_metrics(engine);
    const int measured = opt.iters - 1;
    int frames_ok = 0;
    double host_ms_sum = 0.0;
    for (int i = 0; i < measured; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        st = fg_engine_offline_interp_rgba8(engine, prev.rgba.data(), stride, curr.rgba.data(), stride,
                                            w, h, opt.interp_t, out.data(), stride);
        const auto t1 = std::chrono::steady_clock::now();
        if (st != FG_OK) break;
        host_ms_sum += std::chrono::duration<double, std::milli>(t1 - t0).count();
        ++frames_ok;
    }
    if (st != FG_OK || frames_ok != measured) {
        return engine_fail("fg_engine_offline_interp_rgba8");
    }

    FgMetrics metrics{};
    st = fg_engine_get_metrics(engine, &metrics);
    if (st != FG_OK) return engine_fail("fg_engine_get_metrics");
    fg_engine_destroy(engine);
    engine = nullptr;

    // Preferred source: engine metrics accumulated since fg_engine_reset_metrics()
    // (total/flow ms summed over all measured offline calls). When the engine does not
    // populate total_fg_gpu_ms on the offline path, fall back to host-side wall-clock
    // timing of the synchronous offline API (upload + compute + wait + readback).
    const double n_ok = static_cast<double>(frames_ok);
    const bool have_metric_total = metrics.total_fg_gpu_ms > 0.0f && std::isfinite(metrics.total_fg_gpu_ms);
    double gpu_total_ms = have_metric_total
        ? static_cast<double>(metrics.total_fg_gpu_ms) / n_ok
        : host_ms_sum / n_ok;
    double gpu_flow_ms = 0.0;
    if (metrics.flow_gpu_ms > 0.0f && std::isfinite(metrics.flow_gpu_ms)) {
        gpu_flow_ms = static_cast<double>(metrics.flow_gpu_ms) / n_ok;
    } else if (!have_metric_total) {
        // Host wall-clock timing only measures the whole call; no separate flow pass timing.
        gpu_flow_ms = gpu_total_ms;
    }

    Image out_img;
    out_img.width = static_cast<int>(w);
    out_img.height = static_cast<int>(h);
    out_img.rgba = out;

    std::vector<uint8_t> png_bytes;
    if (!png_encode(out_img, png_bytes, err)) return fail(err);
    if (!ensure_parent_dir(opt.out_path)) return fail("cannot create output directory for " + opt.out_path);
    if (!write_file(opt.out_path, png_bytes.data(), png_bytes.size(), err)) return fail(err);

    double psnr_db = std::numeric_limits<double>::quiet_NaN();
    double ssim = std::numeric_limits<double>::quiet_NaN();
    if (have_gt) {
        psnr_db = compute_psnr(out_img, gt);
        ssim = compute_ssim(out_img, gt);
    }

    std::printf("mode=%s\n", opt.mode.c_str());
    std::printf("width=%u\n", w);
    std::printf("height=%u\n", h);
    std::printf("iters_measured=%d\n", frames_ok);
    std::printf("gpu_total_ms=%s\n", fmt_double(gpu_total_ms, 4).c_str());
    std::printf("gpu_flow_ms=%s\n", fmt_double(gpu_flow_ms, 4).c_str());
    std::printf("psnr_db=%s\n", fmt_double(psnr_db, 4).c_str());
    std::printf("ssim=%s\n", fmt_double(ssim, 6).c_str());
    std::printf("frames_ok=%d\n", frames_ok);
    std::printf("status=ok\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    Options opt;
    std::string parse_err;
    if (!parse_args(argc, argv, opt, parse_err)) {
        if (!parse_err.empty()) std::fprintf(stderr, "offline_bench: %s\n", parse_err.c_str());
        std::fprintf(stderr, "Run 'offline_bench --help' for usage.\n");
        return 1;
    }
    if (opt.help) {
        print_usage();
        return 0;
    }
    if (opt.selftest) {
        return run_selftest();
    }
    if (!opt.gen_pair_dir.empty()) {
        return run_gen_pair(opt.gen_pair_dir, opt.width, opt.height);
    }
    return run_bench(opt);
}
