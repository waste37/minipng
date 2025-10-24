#ifndef IMAGE_H
#define IMAGE_H
#include <cstddef>
#include <cstdint>
#include <vector>

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i8 = int8_t;
using i16 = int16_t;
using i32 = int32_t;
using i64 = int64_t;
using usize = size_t;
using isize = ptrdiff_t;

namespace png {
struct image {
    u32 width, height;
    u8 bit_depth, channels;
    std::vector<u8> data;
};

enum pixel_format { 
    DEFAULT, // value given only to read, it
    RGBA, 
    RGB, 
};

bool load(const char *filename, image &img, pixel_format required_format=DEFAULT) noexcept;
bool load_from_memory(const u8 *data, image &img, pixel_format required_format=DEFAULT) noexcept;

bool store(const char *filename, image &img) noexcept;
bool store(const char *filename, u8 *data, u32 width, u32 height, u16 depth, u16 channels) noexcept;

}

namespace png::zlib {
using _Result = std::tuple<u8*, isize>;

_Result inflate(std::vector<u8> &data, usize max_out_size = 1 << 26) noexcept;
_Result inflate(u8* data, usize size, usize max_out_size = 1 << 26) noexcept;

_Result deflate(u8* data, usize size) noexcept;
_Result deflate(std::vector<u8> &data) noexcept;
}

#endif // IMAGE_H
