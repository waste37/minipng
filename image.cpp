#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include "image.h"

namespace png {
namespace {

inline bool err(const char *msg) {
#   ifndef NDEBUG 
    std::cout << "error: " << msg << std::endl;
#   endif
    return false;
}

}

namespace zlib {
namespace {
static constexpr u32 FAST_BITS = 9;
static constexpr u32 FAST_MASK = ((1 << FAST_BITS) - 1);
static constexpr u32 NSYMBOLS = 288;

// hybrid approach taken from stb_image.
// the idea is to have a table for deconding some of the most common symbols,
// and resorting to the tree traversal only if really needed
struct huffman {
    u16 fast[1 << FAST_BITS];
    u16 firstcode[16];
    i32 maxcode[17];
    u16 firstsymbol[16];
    u8  length[NSYMBOLS];
    u16 symbol[NSYMBOLS];
};

class infl_context { 
public:
    infl_context(usize max_out) 
    : code_buffer(0), num_bits(0), buffer(0), buffer_end(0), 
      max_out_size(max_out), hit_eof(false) {
        assert(max_out_size > 64);
        out = static_cast<u8*>(std::malloc(64));
        out_start = out;
        out_end = out + 64;
    }

    ~infl_context() {
        if (out_start) std::free(out_start);
    }

    bool eof() { return buffer >= buffer_end; }

    inline u8 get8() {
        if (eof()) return 0;
        return *buffer++;
    }

    void refill() {
        do {
            if (code_buffer >= (1u << num_bits)) {
                buffer = buffer_end; // go into eof condition
                return;
            }
            code_buffer |= static_cast<u32>(get8()) << num_bits;
            num_bits += 8;
        } while (num_bits <= 24);
    }

    inline u32 receive(u8 n) {
        if (num_bits < n) refill();
        u32 res = code_buffer & ((1 << n) - 1);
        code_buffer >>= n;
        num_bits -= n;
        return res;
    }

    bool expand(usize n) {
        usize capacity = out_end - out_start;
        usize cur_size = out - out_start;

        if (max_out_size - cur_size < n) return err("out of memory in expand");
        while (cur_size + n > capacity) {
            if (capacity > max_out_size / 2) return err("out of memory");
            capacity *= 2;
        }

        out_start = static_cast<u8*>(std::realloc(out_start, capacity));
        if (!out_start) return err("out of memory");
        out     = out_start + cur_size;
        out_end = out_start + capacity;
        return true;
    }

    u32 code_buffer;
    i32 num_bits;
    u8 *buffer, *buffer_end; 
    u8 *out, *out_start, *out_end;
    usize max_out_size;
    bool hit_eof;
    huffman lits{}, dists{};
};

bool parse_zlib_header(infl_context &ctx) {
    u8 cmf = ctx.get8();
    u8 cm = cmf & 0b1111;
    u8 flg = ctx.get8();

    if (ctx.eof()) return err("Bad zlib header");
    if (cm != 8) return err("Bad compression type");
    if (flg & 0b100000) return err("FDICT set PNG doesn't allow it");
    if ((cmf*256 + flg) % 31 != 0) return err("Bad zlib header");
    return true;
}

bool parse_uncompressed(infl_context &ctx) {
    // align to byte
    if (ctx.num_bits & 0b111) ctx.receive(ctx.num_bits & 0b111);
    // finish draining the current code_buffer
    u8 header[4], k = 0;
    while (ctx.num_bits > 0) {
        header[k++] = static_cast<u8>(ctx.code_buffer & 0xff);
        ctx.code_buffer >>= 8;
        ctx.num_bits -= 8;
    }

    if (ctx.num_bits < 0) return err("zlib corruption");
    while (k < 4) header[k++] = ctx.get8();

    u16 len = (header[1] << 8) | header[0];
    u16 nlen = (header[3] << 8) | header[2];

    if (len != static_cast<u16>(~nlen)) return err("LEN and NLEN are wrong");
    if (ctx.buffer + len > ctx.buffer_end) return err("LEN goes past buffer end");
    if (ctx.out + len > ctx.out_end) {
        if (!ctx.expand(len)) return false;
    }

    std::memcpy(ctx.out, ctx.buffer, len);
    ctx.buffer += len;
    ctx.out += len;
    return true;
}

inline u32 bitreverse16(u32 n) {
  n = ((n & 0xAAAA) >>  1) | ((n & 0x5555) << 1);
  n = ((n & 0xCCCC) >>  2) | ((n & 0x3333) << 2);
  n = ((n & 0xF0F0) >>  4) | ((n & 0x0F0F) << 4);
  n = ((n & 0xFF00) >>  8) | ((n & 0x00FF) << 8);
  return n;
}

inline u32 bit_reverse(u32 v, u8 bits) {
   assert(bits <= 16);
   // to bit reverse n bits, reverse 16 and shift
   // e.g. 11 bits, bit reverse and shift away 5
   return bitreverse16(v) >> (16-bits);
}


bool build_huffman(huffman &tree, const u8 *length_list, usize size) {
    u32 count[17];
    std::memset(count, 0, sizeof(count));
    std::memset(tree.fast, 0, sizeof(tree.fast));

    for (u32 i = 0; i < size; ++i) {
        ++count[length_list[i]];
    }

    count[0] = 0;
    for (int i = 1; i < 16; ++i) {
        if (count[i] > (1u << i)) return err("Too many symbols per tree layer");
    }

    u32 next_code[16], code = 0, k = 0;
    for (u16 i = 1; i < 16; ++i) {
        next_code[i] = code;
        tree.firstcode[i] = static_cast<u16>(code);
        tree.firstsymbol[i] = static_cast<u16>(k);
        code = (code + count[i]);
        if (count[i] && code - 1 >= (1u << i)) return err("bad lengths");
        tree.maxcode[i] = code << (16-i);
        code <<= 1;
        k += count[i];
    }

    tree.maxcode[16] = 0x10000;
    for (u32 symbol = 0; symbol < size; ++symbol) {
        u32 bits = length_list[symbol];
        if (bits) {
            u16 huff_code = next_code[bits]++;
            u16 scaled_code = huff_code - tree.firstcode[bits] + tree.firstsymbol[bits];

            tree.length[scaled_code] = static_cast<u8>(bits);
            tree.symbol[scaled_code] = static_cast<u16>(symbol);

            if (bits <= FAST_BITS) {
                u32 rev_code = bit_reverse(huff_code, bits); // the code as found in input
                // length of the code in bits 9-15 and the corresponding symbol in bits 0-8
                u16 bits_and_sym = static_cast<u16>((bits << 9) | symbol);
                // set all the possible indexes corresponding to 9bit input strings
                // that have the code as a prefix to contain this information
                while (rev_code < (1 << FAST_BITS)) {
                    tree.fast[rev_code] = bits_and_sym;
                    rev_code += (1 << bits);
                }
            }
        }
    }
    return true;
}

i32 decode_symbol_slow(infl_context &ctx, huffman &tree) {
    int rev = bit_reverse(ctx.code_buffer, 16);
    int bits;
    for (bits = FAST_BITS + 1; ; ++bits) {
        if (tree.maxcode[bits] > rev) break;
    }

    if (bits >= 16) return -1;

    u16 scaled_code = (rev >> (16-bits)) - tree.firstcode[bits] + tree.firstsymbol[bits];
    if (scaled_code > NSYMBOLS) return -1;
    if (tree.length[scaled_code] != bits) return -1;
    ctx.code_buffer >>= bits;
    ctx.num_bits -= bits;
    return tree.symbol[scaled_code];
}

i32 decode_symbol_fast(infl_context &ctx, huffman &tree) {
    if (ctx.num_bits < 16) {
        if (ctx.eof()) {
            if (!ctx.hit_eof) {
                ctx.hit_eof = true;
                ctx.num_bits += 16; // add 16 false bits
            } else return -1;
        } else ctx.refill();
    }

    int bits_and_sym = tree.fast[ctx.code_buffer & FAST_MASK];
    if (bits_and_sym) {
        int bits = bits_and_sym >> 9;
        ctx.code_buffer >>= bits;
        ctx.num_bits -= bits;
        return bits_and_sym & FAST_MASK;
    }
    return decode_symbol_slow(ctx, tree);
}

bool compute_huffman_codes(infl_context &ctx) {
    static const u8 codelength_lengths_order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};

    u16 hlit  = 257 + ctx.receive(5);
    u16 hdist = 1 + ctx.receive(5);
    u16 hclen = 4 + ctx.receive(4);

    u8 codelength_lenghts[19];
    std::memset(codelength_lenghts, 0, sizeof(codelength_lenghts));
    for (i32 i = 0; i < hclen; ++i) codelength_lenghts[codelength_lengths_order[i]] = ctx.receive(3);

    huffman codelength;
    if (!build_huffman(codelength, codelength_lenghts, 19)) return false;

    u8 lengths[286+32+137];
    u32 n = 0;
    while (n < hlit + hdist) {
        i32 symbol = decode_symbol_fast(ctx, codelength);
        if (symbol < 0 || symbol >= 19) return err("bad code length");

        u32 bits = 0, times = 1;
        switch (symbol) {
            case 16: 
                if (n == 0) return err("no previous code lengths");
                times = 3 + ctx.receive(2);
                bits = lengths[n-1];
                break;
            case 17: times = 3 + ctx.receive(3); break;
            case 18: times = 11 + ctx.receive(7); break;
            default: bits = symbol; /*times = 1*/ break;
        }

        if (hlit + hdist - n < times) return err("too many code lengths");
        std::memset(lengths + n, bits, times);
        n += times;
    }

    if (n != hlit+hdist) return err("too many codelengths");
    if (!build_huffman(ctx.lits, lengths, hlit)) return false;
    if (!build_huffman(ctx.dists, lengths + hlit, hdist)) return false;
    return true;
}

bool parse_huffman_block(infl_context &ctx) {
    static const u8 extra_length_bits[30] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0,127};
    static const u16 length_base[30] = {
        3, 4, 5, 6, 7, 8, 9, 10,11, 13, 15, 17, 19, 23, 27, 
        31,35,43,51,59,67,83,99,115,131,163,195,227,258, 
    };

    static const u8 extra_dist_bits[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
    static const u16 dist_base[39] = {
         1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129, 
         193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
    };

    while (true) {
        i32 symbol = decode_symbol_fast(ctx, ctx.lits);
        if (symbol < 256) {
            if (symbol < 0) return err("bad huffman code");
            if (ctx.out >= ctx.out_end) {
                if (!ctx.expand(1)) return false;
            }
            *ctx.out++ = symbol;
        } else {
            if (symbol == 256) {
                if (ctx.hit_eof && ctx.num_bits < 16) return err("unexpected end");
                return true;
            }
            if (symbol >= 286) return err("codes 286 and 287 mustn't appear in data");

            symbol -= 257;
            u32 length = length_base[symbol];
            if (extra_length_bits[symbol]) length += ctx.receive(extra_length_bits[symbol]);

            symbol = decode_symbol_fast(ctx, ctx.dists);
            if (symbol < 0 || symbol >= 30) return err("bad huffman code");
            u32 distance = dist_base[symbol];
            if (extra_dist_bits[symbol]) distance += ctx.receive(extra_dist_bits[symbol]);
            if (ctx.out - ctx.out_start < distance) return err("bad distance");

            if (length > ctx.out_end - ctx.out) {
                if (!ctx.expand(length)) return false;
            }

            u8 *p = static_cast<u8*>(ctx.out - distance);
            if (length) {
                if (distance == 1) {
                    u8 value = *p;
                    do *ctx.out++ = value; while (--length);
                } else { do *ctx.out++ = *p++; while (--length); }
                ctx.out += length;
            }
        }
    }
}

bool parse_zlib(infl_context &ctx) {
    static const u8 default_lits[288] = {
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,8,
        9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,
        9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,
        9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8
    };
    static const u8 default_dists[32] = {5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5};

    if (!parse_zlib_header(ctx)) return false;
    u8 bfinal, btype;
    do {
        bfinal = ctx.receive(1);
        btype = ctx.receive(2);
        if (btype == 0b00) {
            if (!parse_uncompressed(ctx)) return false;
        } else if (btype == 0b11) {
            return err("Reserved BTYPE");
        } else {
            if (btype == 0b10) {
                if (!compute_huffman_codes(ctx)) return 0;
            } else {
                if (!build_huffman(ctx.lits, default_lits, 288)) return 0;
                if (!build_huffman(ctx.lits, default_dists, 32)) return 0;
            }
            if (!parse_huffman_block(ctx)) return 0;
        }

    } while (!bfinal);
    return true;
}

}

_Result inflate(std::vector<u8> &data, usize max_out_size) noexcept {
    infl_context ctx{max_out_size};
    ctx.buffer = data.data();
    ctx.buffer_end = ctx.buffer + data.size();

    if (!parse_zlib(ctx)) return {nullptr, -1};

    isize final_size = ctx.out - ctx.out_start;
    u8 *out = new u8[final_size];
    std::memcpy(out, ctx.out_start, final_size);
    return {out, final_size};
}

_Result inflate(u8* data, usize size, usize max_out_size) noexcept {
    infl_context ctx{max_out_size};
    ctx.buffer = data;
    ctx.buffer_end = ctx.buffer + size;

    if (!parse_zlib(ctx)) return {nullptr, -1};

    isize final_size = ctx.out - ctx.out_start;
    u8 *out = new u8[final_size];
    if (out == nullptr) return {nullptr, -1};

    std::memcpy(out, ctx.out_start, final_size);
    return {out, final_size};
}

}

namespace {

class load_context {
public:
    load_context() : buffer(nullptr), buffer_start(nullptr), buffer_end(nullptr), own_memory(true) {}
    load_context(bool own_memory) 
        : buffer(nullptr), buffer_start(nullptr), buffer_end(nullptr), own_memory(own_memory) {}
    ~load_context() { if (own_memory && buffer_start != nullptr) delete[] buffer_start; }
    inline u8 get8() { return *buffer++; }
    inline u16 get16be() {
        u16 res = get8();
        return (res << 8) | get8();
    }
    inline u32 get32be() {
        u32 res = get16be();
        return (res << 16) | get16be();
    }
    inline bool getn(u8 *res, u32 n) {
        if (buffer + n > buffer_end) return false;
        std::memcpy(res, buffer, n);
        buffer += n;
        return true;
    }
    inline void skipn(i32 n) {
        if (n == 0) return;
        if (n < 0) buffer = buffer_end;
        buffer += n;
    }
    u8 *buffer, *buffer_start, *buffer_end;
    bool own_memory;
};

bool read_whole_file(load_context &ctx, const char *filename) {
    std::ifstream file(filename, std::ios::binary | std::ios::ate);
    if (!file.is_open()) return err("couldn't open file");

    std::streampos size = file.tellg();
    file.seekg(0, std::ios::beg);
    file.unsetf(std::ios::skipws);
    if (size == 0) return err("empty file");

    ctx.buffer = new u8[size];
    ctx.buffer_start = ctx.buffer;
    ctx.buffer_end = ctx.buffer + size;
    if (ctx.buffer == nullptr) return err("out of memory");
    file.read(reinterpret_cast<char*>(ctx.buffer), size);
    file.close();
    return true;
}

bool add_alpha_channel(image &img) {
    std::vector<u8> data(img.height * img.width * img.bit_depth / 8 * (img.channels + 1));

    u32 pixel_size = (img.channels * img.bit_depth) >> 3u;
    u32 line = img.width * pixel_size;

    for (u32 y = 0; y < img.height; ++y) {
        for (u32 x = 0; x < img.width; ++x) {
            for (u32 pix_byte = 0; pix_byte < pixel_size; ++pix_byte) {
                data[(y * line) + (x * pix_byte)] =  img.data[(y * line) + (x * pix_byte)];
            }
            switch (img.bit_depth) {
                case 8:
                    data[(y * line) + (x * pixel_size) + 1] = 0xff;
                    break;
                case 16:
                    data[(y * line) + (x * pixel_size) + 1] = 0xff;
                    data[(y * line) + (x * pixel_size) + 2] = 0xff;
                    break;
                default:
                    assert(false && "Unsupported depth");
            }
        }
    }

    img.channels++;
    img.data = data;
    return true;
}

bool remove_alpha_channel(image &img) {
    u32 old_pixel_size = (img.bit_depth * img.channels) >> 3u;
    u32 old_line = img.width * old_pixel_size;

    img.channels--;

    u32 pixel_size = (img.channels * img.bit_depth) >> 3u;
    u32 line = img.width * pixel_size;

    std::vector<u8> data(img.height * line);

    for (u32 y = 0; y < img.height; ++y) {
        for (u32 x = 0; x < img.width; ++x) {
            for (u32 pix_byte = 0; pix_byte < pixel_size; ++pix_byte) {
                data[y*line + x*pixel_size + pix_byte] = img.data[y*old_line + x*old_pixel_size + pix_byte];
            }
        }
    }

    img.data = data;
    return true;
}
u8 paeth_predictor(u8 a, u8 b, u8 c) {
   int thresh = c*3 - (a + b);
   int lo = a < b ? a : b;
   int hi = a < b ? b : a;
   int t0 = (hi <= thresh) ? lo : c;
   int t1 = (thresh <= lo) ? hi : t0;
   return t1;
}

bool unfilter_scanlines(image &img, u8 *data, usize size) {
    u32 bpp = img.channels * (img.bit_depth >> 3);
    u32 stride = img.width * bpp;

    u32 scanline_bytes = ((img.channels * img.width * img.bit_depth) + 7) >> 3;
    u32 img_size = (scanline_bytes + 1) * img.height;
    if (size < img_size) return err("not enough pixels");
    
    img.data.resize(img.height * stride);
    u8 *work_buffer = new u8[scanline_bytes * 2];

    if (!work_buffer) return err("out of memory");
    for (u32 y = 0; y < img.height; ++y) {
        u8 *current = work_buffer + (y & 1) * scanline_bytes;
        u8 *prior = work_buffer + (~y & 1) * scanline_bytes;
        u8 *dest = img.data.data()  + stride * y;

        u8 filter = *data++;
        if (y == 0 && filter == 4) filter = 5; // used for not accessing the imaginary 0-filled line
        switch (filter) {
            case 0: 
                std::memcpy(current, data, stride);
                break;
            case 1: 
                std::memcpy(current, data, bpp);
                for (u32 k = bpp; k < stride; ++k) {
                    current[k] = data[k] + current[k-bpp];
                }
                break;
            case 2:
                for (u32 k = 0; k < stride; ++k) {
                    current[k] = data[k] + prior[k];
                }
                break;            
            case 3: 
                for (u32 k = 0; k < bpp; ++k) {
                    current[k] = data[k] + (prior[k] >> 1);
                }
                for (u32 k = bpp; k < stride; ++k) {
                    current[k] = data[k] + ((prior[k] + current[k-bpp]) >> 1);
                }
                break;
            case 4: 
                for (u32 k = 0; k < bpp; ++k) {
                    current[k] = data[k] + prior[k];
                }
                for (u32 k = bpp; k < stride; ++k) {
                    current[k] = data[k] + paeth_predictor(current[k-bpp], prior[k], prior[k-bpp]);
                }
                break;
            case 5:
                std::memcpy(current, data, bpp);
                for (u32 k = bpp; k < stride; ++k) {
                    current[k] = data[k] + (current[k-bpp] >> 1);
                }
        }

        std::memcpy(dest, current, stride);
        data += stride;
    }

    delete[] work_buffer;
    return true;
}

#define PNG_CHUNK_TYPE(a, b, c, d)\
    ((static_cast<u32>(a) << 24) | (static_cast<u32>(b) << 16)\
     | (static_cast<u32>(c) << 8) | static_cast<u32>(d))

bool parse_png(load_context &ctx, image &img) {
    static const u8 png_signature[8] = { 0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a };
    for (int i = 0; i < 8; ++i) {
        if (png_signature[i] != ctx.get8()) return err("Bad PNG signature");
    }

    bool first = true;
    std::vector<u8> idata{};
    while (true) {
        u32 chunk_length = ctx.get32be();
        u32 chunk_type = ctx.get32be();
        std::cout << chunk_length << std::endl;
        switch(chunk_type) { 
            case PNG_CHUNK_TYPE('I', 'H', 'D', 'R'): {
                if (!first) return err("Multiple IHDR");
                first = false;
                if (chunk_length != 13) return err("Bad IHDR length");

                img.width  = ctx.get32be();
                img.height = ctx.get32be();
                if (img.width > (1 << 24) || img.height > (1 << 24)) return err("Image too big");
                if (img.width == 0 || img.height == 0) return err("0 pixel image");

                img.bit_depth = ctx.get8();
                assert((img.bit_depth == 8 || img.bit_depth == 16) && "Unsupported bit depth");

                u8 color_type = ctx.get8();
                assert(color_type != 3 && "Unsupported palette color");
                switch (color_type) {
                    case 0: img.channels = 1; break;
                    case 2: img.channels = 3; break;
                    case 4: img.channels = 2; break;
                    case 6: img.channels = 4; break;
                    default: return err("Invalid color type");
                }

                if (ctx.get8() != 0) return err("Bad compression method");
                if (ctx.get8() != 0) return err("Bad filter method");
                if (ctx.get8() != 0) return err("Interlacing unimplemented");
                break;
            }
            case PNG_CHUNK_TYPE('I', 'D', 'A', 'T'): {
                if (first) return err("First chunk not IHDR");
                if (chunk_length > (1 << 30)) return err("IDAT chunk too big");                

                usize cursize = idata.size();
                idata.resize(cursize + chunk_length);
                if (!ctx.getn(idata.data() + cursize, chunk_length)) {
                    return err("Out of data, chunk length corrupted");
                }
                break;
            }
            case PNG_CHUNK_TYPE('I', 'E', 'N', 'D'): {
                if (first) return err("First chunk not IHDR");
                if (idata.empty()) return err("IEND before IDAT");

                auto [inflated, len] = zlib::inflate(idata);
                FILE *fptr = fopen("my.bin", "wb");
                fwrite(inflated, len, 1, fptr);
                fclose(fptr);
                idata.clear();
                if (!unfilter_scanlines(img, inflated, len)) return false;
                delete[] inflated;
                ctx.get32be(); // skip crc
                return true;
            }
            default:
                if (first) return err("First chunk not IHDR");
                ctx.skipn(chunk_length);
                break;
        }
        ctx.get32be(); // skip crc
    } 
    return true;
}

}


bool load(const char *filename, image &img, pixel_format required_format) noexcept { 
    load_context ctx{};
    if (!read_whole_file(ctx, filename)) return false;
    if (!parse_png(ctx, img)) return false;
    switch (required_format) {
        case RGBA:
            if (img.channels == 3 || img.channels == 1) { add_alpha_channel(img); } break;
        case RGB:
            if (img.channels == 2 || img.channels == 4) { remove_alpha_channel(img); } break;
        default: break;
    }
    return true;
}

bool load_from_memory(u8* data, usize size, image &img, pixel_format required_format) noexcept { 
    load_context ctx{false};
    ctx.buffer = ctx.buffer_start = data;
    ctx.buffer_end = ctx.buffer_start + size;

    if (!parse_png(ctx, img)) return false;
    switch (required_format) {
        case RGBA:
            if (img.channels == 3 || img.channels == 1) { add_alpha_channel(img); } break;
        case RGB:
            if (img.channels == 2 || img.channels == 4) { remove_alpha_channel(img); } break;
        default: break;
    }
    return true;
}

namespace {
// 0xaabbccdd -> 0xddccbbaa
//   33221100 ->   00112233
inline u32 swap_endian(u32 x) { 
    u32 b0 = (x & 0x000000ff) << 24u;
    u32 b1 = (x & 0x0000ff00) << 8u;
    u32 b2 = (x & 0x00ff0000) >> 8u;
    u32 b3 = (x & 0xff000000) >> 24u;
    return b0 | b1 | b2 | b3;
}

u32 compute_crc32(u8 *buffer, int size)
{
    static unsigned int crc_table[256] = {
        0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F, 0xE963A535, 0x9E6495A3,
        0x0eDB8832, 0x79DCB8A4, 0xE0D5E91E, 0x97D2D988, 0x09B64C2B, 0x7EB17CBD, 0xE7B82D07, 0x90BF1D91,
        0x1DB71064, 0x6AB020F2, 0xF3B97148, 0x84BE41DE, 0x1ADAD47D, 0x6DDDE4EB, 0xF4D4B551, 0x83D385C7,
        0x136C9856, 0x646BA8C0, 0xFD62F97A, 0x8A65C9EC, 0x14015C4F, 0x63066CD9, 0xFA0F3D63, 0x8D080DF5,
        0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172, 0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B,
        0x35B5A8FA, 0x42B2986C, 0xDBBBC9D6, 0xACBCF940, 0x32D86CE3, 0x45DF5C75, 0xDCD60DCF, 0xABD13D59,
        0x26D930AC, 0x51DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F4B5, 0x56B3C423, 0xCFBA9599, 0xB8BDA50F,
        0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB, 0xB6662D3D,
        0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433,
        0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0DBB, 0x086D3D2D, 0x91646C97, 0xE6635C01,
        0x6B6B51F4, 0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED, 0x1B01A57B, 0x8208F4C1, 0xF50FC457,
        0x65B0D9C6, 0x12B7E950, 0x8BBEB8EA, 0xFCB9887C, 0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65,
        0x4DB26158, 0x3AB551CE, 0xA3BC0074, 0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4FB,
        0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0, 0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7CC9,
        0x5005713C, 0x270241AA, 0xBE0B1010, 0xC90C2086, 0x5768B525, 0x206F85B3, 0xB966D409, 0xCE61E49F,
        0x5EDEF90E, 0x29D9C998, 0xB0D09822, 0xC7D7A8B4, 0x59B33D17, 0x2EB40D81, 0xB7BD5C3B, 0xC0BA6CAD,
        0xEDB88320, 0x9ABFB3B6, 0x03B6E20C, 0x74B1D29A, 0xEAD54739, 0x9DD277AF, 0x04DB2615, 0x73DC1683,
        0xE3630B12, 0x94643B84, 0x0D6D6A3E, 0x7A6A5AA8, 0xE40ECF0B, 0x9309FF9D, 0x0A00AE27, 0x7D079EB1,
        0xF00F9344, 0x8708A3D2, 0x1E01F268, 0x6906C2FE, 0xF762575D, 0x806567CB, 0x196C3671, 0x6E6B06E7,
        0xFED41B76, 0x89D32BE0, 0x10DA7A5A, 0x67DD4ACC, 0xF9B9DF6F, 0x8EBEEFF9, 0x17B7BE43, 0x60B08ED5,
        0xD6D6A3E8, 0xA1D1937E, 0x38D8C2C4, 0x4FDFF252, 0xD1BB67F1, 0xA6BC5767, 0x3FB506DD, 0x48B2364B,
        0xD80D2BDA, 0xAF0A1B4C, 0x36034AF6, 0x41047A60, 0xDF60EFC3, 0xA867DF55, 0x316E8EEF, 0x4669BE79,
        0xCB61B38C, 0xBC66831A, 0x256FD2A0, 0x5268E236, 0xCC0C7795, 0xBB0B4703, 0x220216B9, 0x5505262F,
        0xC5BA3BBE, 0xB2BD0B28, 0x2BB45A92, 0x5CB36A04, 0xC2D7FFA7, 0xB5D0CF31, 0x2CD99E8B, 0x5BDEAE1D,
        0x9B64C2B0, 0xEC63F226, 0x756AA39C, 0x026D930A, 0x9C0906A9, 0xEB0E363F, 0x72076785, 0x05005713,
        0x95BF4A82, 0xE2B87A14, 0x7BB12BAE, 0x0CB61B38, 0x92D28E9B, 0xE5D5BE0D, 0x7CDCEFB7, 0x0BDBDF21,
        0x86D3D2D4, 0xF1D4E242, 0x68DDB3F8, 0x1FDA836E, 0x81BE16CD, 0xF6B9265B, 0x6FB077E1, 0x18B74777,
        0x88085AE6, 0xFF0F6A70, 0x66063BCA, 0x11010B5C, 0x8F659EFF, 0xF862AE69, 0x616BFFD3, 0x166CCF45,
        0xA00AE278, 0xD70DD2EE, 0x4E048354, 0x3903B3C2, 0xA7672661, 0xD06016F7, 0x4969474D, 0x3E6E77DB,
        0xAED16A4A, 0xD9D65ADC, 0x40DF0B66, 0x37D83BF0, 0xA9BCAE53, 0xDEBB9EC5, 0x47B2CF7F, 0x30B5FFE9,
        0xBDBDF21C, 0xCABAC28A, 0x53B39330, 0x24B4A3A6, 0xBAD03605, 0xCDD70693, 0x54DE5729, 0x23D967BF,
        0xB3667A2E, 0xC4614AB8, 0x5D681B02, 0x2A6F2B94, 0xB40BBE37, 0xC30C8EA1, 0x5A05DF1B, 0x2D02EF8D
    };

    u32 crc = ~0u;
    for (int i = 0; i < size; i++) crc = (crc >> 8) ^ crc_table[buffer[i] ^ (crc & 0xff)];
    return ~crc;
}

class store_context {
public:
    store_context(std::ofstream &file, image &img) : file(file), img(img) {}

    u8 *write32be(u8 *bufptr, u32 x) {
        x = swap_endian(x);
        std::memcpy(bufptr, &x, sizeof(x));
        bufptr += sizeof(x);
        return bufptr;
    }

    void append(u8 *bufptr, usize size) {
        usize cur = buf.size();
        buf.resize(cur + size);
        std::memcpy(buf.data() + cur, bufptr, size);
    }

    void write_and_close() {
        u32 crc = compute_crc32(buf.data(), buf.size());
        buf.push_back(swap_endian(crc));
        file.write(reinterpret_cast<char*>(buf.data()), sizeof(buf.size()));
        file.close();
    }

    std::ofstream &file;
    std::vector<u8> buf{64};
    image &img;
};

void write_chunk_head(store_context &ctx, u32 length, u32 type) {
    u8 buf[8], *p = buf;
    p = ctx.write32be(p, length);
    p = ctx.write32be(p, type);
    ctx.append(buf, 8);
}

// for the moment fixed filtering is implemented, later we'll see.
zlib::_Result filter_image(store_context &ctx) {
    u32 pixel_bytes = (ctx.img.bit_depth * ctx.img.channels) >> 3;
    u32 scanline = ctx.img.width * pixel_bytes;
    isize filtered_len = ctx.img.height * (scanline + 1);

    u8 *filtered = new u8[filtered_len];
    if (filtered == nullptr) return {nullptr, -1};

    u8 *raw = ctx.img.data.data();
    for (u32 y = 0; y < ctx.img.height; ++y) {
        filtered[y * (scanline + 1)] = 4;
        for (u32 byte = 0; byte < scanline; ++byte) {
            u8 up = y > 0 ? raw[y * (scanline - 1) + byte] : 0;
            u8 up_left = byte > 0 ? (y > 0 ? raw[y * (scanline - 1) + byte - 1] : 0) : 0;
            u8 left = byte > 0 ? raw[y * scanline + byte - 1] : 0;

            filtered[y * (scanline + 1) + 1 + byte] = raw[y * scanline + byte] - paeth_predictor(left, up, up_left);
        }
    }

    return {filtered, filtered_len};
}

bool write_idat(store_context &ctx) {
    write_chunk_head(ctx, 0, PNG_CHUNK_TYPE('I', 'D', 'A', 'T'));

    auto [filtered, filtered_len] = filter_image(ctx);
    if (filtered_len < 0) return false;
    auto [deflated, deflated_len] = zlib::deflate(filtered, filtered_len);
    delete []filtered;
    if (deflated_len < 0) return false;

    ctx.append(deflated, deflated_len);
    delete[] deflated;
    return true;
}
}

namespace zlib {
namespace { 

}

_Result deflate(u8 *data, usize size) noexcept {
    usize out_size = 0, out_capacity = 0x1111 + 6;

    u8 *out = static_cast<u8*>(std::malloc(out_capacity));
    u8 *out_start = out;
    if (out == nullptr) return {nullptr, -1};

    u8 cmf = 0b01111000;
    u8 flg = 0b00100000;
    while (( (static_cast<u32>(cmf) * 256) + static_cast<u32>(flg) ) % 31 != 0) flg++;

    *out++ = cmf;
    *out++ = flg;

    u16 len = 0;
    while (true) {
        // write btype and bfinal
        *out++ = 0b00;
        if (size > 0x1111) {
            len = 0x1111;
            *out++ = 0b00;
        } else {
            len = size;
            *out++ = 0b01;
        }
        std::memcpy(out, &len, sizeof(len));
        out += 2;
        len = ~len;
        std::memcpy(out, &len, sizeof(len));
        out += 2;

        out_size += 6;

        if (out_size + len >= out_capacity) {
            out_capacity += 0x1111 + 2 + 4;
            out_start = static_cast<u8*>(std::realloc(out_start, out_capacity));
            out = out_start + out_size;
        }

        std::memcpy(out, data, len);
        // write the data
        // increment the pointer
        size -= len;
        out += len;
        out_size += len;
        data += len;

        if (size == 0) break;
    }

    u8 *res = new u8[out_size];
    std::memcpy(res, out_start, out_size);
    std::free(out_start);
    return {res, out_size};
}
}

bool store(const char *filename, image &img) noexcept {
    std::ofstream file(filename, std::ios::trunc | std::ios::binary);
    if (!file.is_open()) return err("Couldn't open file");
    store_context ctx{file, img};
    // create ihdr chunk
    assert(swap_endian(0xaabbccdd) == 0xddccbbaa);
    assert(swap_endian(0xddccbbaa) == 0xaabbccdd);
    if (img.bit_depth != 8 && img.bit_depth != 16) return err("unsupported depth");
    if (img.channels < 1 || img.channels > 4) return err("unsupported number of channels");

    static constexpr u32 ihdr_len = 13;
    write_chunk_head(ctx, ihdr_len, PNG_CHUNK_TYPE('I', 'H', 'D', 'R'));
    u8 ihdr[ihdr_len], *p = ihdr;

    p = ctx.write32be(p, ctx.img.width);
    p = ctx.write32be(p, ctx.img.height);

    *p++ = ctx.img.bit_depth;
    switch (ctx.img.channels) {
        case 1: *p++ = 0; break;
        case 2: *p++ = 4; break;
        case 3: *p++ = 2; break;
        case 4: *p++ = 6; break;
        default: break;
    }

    *p++ = 0; *p++ = 0; *p++ = 0;
    ctx.append(ihdr, sizeof(ihdr));
    if (!write_idat(ctx)) return false;

    write_chunk_head(ctx, 0, PNG_CHUNK_TYPE('I', 'E', 'N', 'D'));
    ctx.write_and_close();
    return true;
}

}
