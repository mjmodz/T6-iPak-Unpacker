#include "pc_ipak.hpp"
#include "names/image_names.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>

#if __has_include(<minilzo.h>)
#include <minilzo.h>
#elif __has_include(<lzo/lzo1x.h>)
#include <lzo/lzo1x.h>
#elif __has_include(<lzo1x.h>)
#include <lzo1x.h>
#else
extern "C" {
using lzo_byte = unsigned char;
using lzo_uint = unsigned long;
int lzo1x_decompress_safe(const lzo_byte* src, lzo_uint src_len, lzo_byte* dst, lzo_uint* dst_len, void* wrkmem);
}
#ifndef LZO_E_OK
#define LZO_E_OK 0
#endif
#endif

namespace fs = std::filesystem;

namespace pc_ipak {
namespace {

constexpr std::uint32_t kIpakVersion = 0x00050000;
constexpr std::size_t kIpakHeaderSize = 16;
constexpr std::size_t kSectionSize = 16;
constexpr std::size_t kIndexEntrySize = 16;
constexpr std::size_t kBlockHeaderSize = 128;
constexpr std::size_t kMaxBlockCommands = 31;
constexpr std::size_t kLzoOutputLimit = 0x8000;
constexpr std::size_t kMaxSections = 64;
constexpr std::size_t kMaxEntries = 2'000'000;
constexpr std::size_t kMaxEntryOutput = 512ull * 1024ull * 1024ull;
constexpr std::uint32_t kIndexSectionType = 1;
constexpr std::uint32_t kDataSectionType = 2;
constexpr std::size_t kIwi27HeaderSize = 64;

constexpr std::uint32_t fourcc(const char a, const char b, const char c, const char d) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a)) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8u) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16u) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24u);
}

constexpr std::uint32_t DDSD_CAPS = 0x1;
constexpr std::uint32_t DDSD_HEIGHT = 0x2;
constexpr std::uint32_t DDSD_WIDTH = 0x4;
constexpr std::uint32_t DDSD_PITCH = 0x8;
constexpr std::uint32_t DDSD_PIXELFORMAT = 0x1000;
constexpr std::uint32_t DDSD_MIPMAPCOUNT = 0x20000;
constexpr std::uint32_t DDSD_LINEARSIZE = 0x80000;
constexpr std::uint32_t DDSD_DEPTH = 0x800000;
constexpr std::uint32_t DDPF_ALPHAPIXELS = 0x1;
constexpr std::uint32_t DDPF_ALPHA = 0x2;
constexpr std::uint32_t DDPF_FOURCC = 0x4;
constexpr std::uint32_t DDPF_RGB = 0x40;
constexpr std::uint32_t DDPF_LUMINANCE = 0x20000;
constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8;
constexpr std::uint32_t DDSCAPS_TEXTURE = 0x1000;
constexpr std::uint32_t DDSCAPS_MIPMAP = 0x400000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x200;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEX = 0x400;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEX = 0x800;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEY = 0x1000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEY = 0x2000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEZ = 0x4000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEZ = 0x8000;
constexpr std::uint32_t DDSCAPS2_VOLUME = 0x200000;
constexpr std::uint32_t D3D10_RESOURCE_DIMENSION_TEXTURE2D = 3;
constexpr std::uint32_t D3D10_RESOURCE_DIMENSION_TEXTURE3D = 4;
constexpr std::uint32_t DDS_RESOURCE_MISC_TEXTURECUBE = 0x4;
constexpr std::uint32_t DXGI_FORMAT_R16G16B16A16_FLOAT = 10;

class ParseError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::uint16_t read_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8u);
}

std::uint32_t read_u32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u) |
           (static_cast<std::uint32_t>(p[3]) << 24u);
}

void append_u32(std::vector<std::uint8_t>& out, const std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8u));
    out.push_back(static_cast<std::uint8_t>(value >> 16u));
    out.push_back(static_cast<std::uint8_t>(value >> 24u));
}

std::uint64_t checked_add(const std::uint64_t a, const std::uint64_t b, const char* what) {
    if (b > std::numeric_limits<std::uint64_t>::max() - a)
        throw ParseError(std::string("integer overflow while calculating ") + what);
    return a + b;
}

std::uint64_t checked_mul(const std::uint64_t a, const std::uint64_t b, const char* what) {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
        throw ParseError(std::string("integer overflow while calculating ") + what);
    return a * b;
}

std::uint64_t align_to(const std::uint64_t value, const std::uint64_t alignment) {
    if (alignment == 0)
        throw ParseError("invalid zero alignment");
    return checked_mul((checked_add(value, alignment - 1, "alignment") / alignment), alignment, "alignment");
}

class RandomAccessFile {
public:
    explicit RandomAccessFile(const fs::path& path) : stream_(path, std::ios::binary) {
        if (!stream_)
            throw ParseError("could not open input file");
        stream_.seekg(0, std::ios::end);
        const auto end = stream_.tellg();
        if (end < 0)
            throw ParseError("could not determine input size");
        size_ = static_cast<std::uint64_t>(end);
    }

    std::uint64_t size() const { return size_; }

    std::vector<std::uint8_t> read(const std::uint64_t offset, const std::size_t length) {
        if (offset > size_ || length > size_ - offset)
            throw ParseError("attempted to read outside input file");
        std::vector<std::uint8_t> data(length);
        stream_.clear();
        stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!stream_)
            throw ParseError("failed to seek in input file");
        if (length != 0) {
            stream_.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(length));
            if (stream_.gcount() != static_cast<std::streamsize>(length))
                throw ParseError("unexpected end of input file");
        }
        return data;
    }

private:
    std::ifstream stream_;
    std::uint64_t size_ = 0;
};

struct Section {
    std::uint32_t type = 0;
    std::uint32_t offset = 0;
    std::uint32_t size = 0;
    std::uint32_t item_count = 0;
};

struct IndexEntry {
    std::uint32_t data_hash = 0;
    std::uint32_t name_hash = 0;
    std::uint32_t offset = 0;
    std::uint32_t physical_size = 0;
};

struct ImageInfo {
    std::uint8_t format = 0;
    std::uint8_t flags = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
    std::uint32_t mip_count = 0;
    bool cubemap = false;
    bool volume = false;
};

std::uint32_t calculate_crc32(const std::vector<std::uint8_t>& data) {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> result{};
        for (std::uint32_t i = 0; i < result.size(); ++i) {
            auto c = i;
            for (int bit = 0; bit < 8; ++bit)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
            result[i] = c;
        }
        return result;
    }();

    std::uint32_t value = 0xFFFFFFFFu;
    for (const auto byte : data)
        value = table[(value ^ byte) & 0xFFu] ^ (value >> 8u);
    return value ^ 0xFFFFFFFFu;
}

std::string format_hash(const std::uint32_t value) {
    std::ostringstream ss;
    ss << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
    return ss.str();
}

std::optional<std::string> find_image_name(const std::uint32_t name_hash) {
    std::array<char, 1024> buffer{};
    if (image_names::find(name_hash, buffer.data(), buffer.size()) == 0)
        return std::nullopt;
    return std::string(buffer.data());
}

std::string sanitize_image_name(std::string value) {
    const auto slash = value.find_last_of("/\\");
    if (slash != std::string::npos)
        value.erase(0, slash + 1);

    auto lower = value;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (lower.ends_with(".iwi") || lower.ends_with(".dds"))
        value.resize(value.size() - 4);

    for (auto& ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*')
            ch = '_';
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '.'))
        value.pop_back();
    if (value.empty() || value == "." || value == "..")
        return {};
    return value;
}

std::string make_output_filename(
    const IndexEntry& entry,
    std::unordered_set<std::string>& used_names,
    bool& used_linked_name) {

    std::string stem;
    used_linked_name = false;
    if (const auto name = find_image_name(entry.name_hash)) {
        stem = sanitize_image_name(*name);
        used_linked_name = !stem.empty();
    }
    if (stem.empty())
        stem = format_hash(entry.data_hash) + "_" + format_hash(entry.name_hash);

    auto candidate = stem + ".dds";
    auto key = candidate;
    std::transform(key.begin(), key.end(), key.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    if (used_names.insert(key).second)
        return candidate;

    candidate = stem + "_" + format_hash(entry.name_hash) + ".dds";
    key = candidate;
    std::transform(key.begin(), key.end(), key.begin(),
                   [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    for (std::size_t suffix = 2; !used_names.insert(key).second; ++suffix) {
        candidate = stem + "_" + format_hash(entry.name_hash) + "_" + std::to_string(suffix) + ".dds";
        key = candidate;
        std::transform(key.begin(), key.end(), key.begin(),
                       [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    }
    return candidate;
}

std::string escape_csv(const std::string& value) {
    if (value.find_first_of(",\"\r\n") == std::string::npos)
        return value;
    std::string result = "\"";
    for (const auto ch : value) {
        if (ch == '"') result += "\"\"";
        else result += ch;
    }
    result += '"';
    return result;
}

std::vector<std::uint8_t> decompress_entry(RandomAccessFile& file, const Section& data_section, const IndexEntry& entry) {
    const auto entry_start = checked_add(data_section.offset, entry.offset, "entry offset");
    const auto entry_end = checked_add(entry_start, entry.physical_size, "entry end");
    const auto data_end = checked_add(data_section.offset, data_section.size, "data section end");
    if (entry_end > data_end || entry_end > file.size())
        throw ParseError("index entry points outside the data section");

    std::vector<std::uint8_t> output;
    std::uint64_t pos = entry_start;
    while (pos < entry_end) {
        pos = align_to(pos, kBlockHeaderSize);
        if (pos == entry_end)
            break;
        if (pos > entry_end || kBlockHeaderSize > entry_end - pos)
            throw ParseError("truncated IPAK block header");

        const auto header = file.read(pos, kBlockHeaderSize);
        const auto count_and_offset = read_u32(header.data());
        const auto logical_offset = count_and_offset & 0x00FFFFFFu;
        const auto command_count = count_and_offset >> 24u;
        if (command_count > kMaxBlockCommands)
            throw ParseError("IPAK block has more than 31 commands");

        struct Command { std::uint32_t size; std::uint8_t compression; };
        std::array<Command, kMaxBlockCommands> commands{};
        bool has_data_command = false;
        std::uint64_t commands_size = 0;
        for (std::uint32_t i = 0; i < command_count; ++i) {
            const auto word = read_u32(header.data() + 4 + i * 4);
            commands[i] = Command{word & 0x00FFFFFFu, static_cast<std::uint8_t>(word >> 24u)};
            commands_size = checked_add(commands_size, commands[i].size, "IPAK command sizes");
            if (commands[i].compression == 0 || commands[i].compression == 1)
                has_data_command = true;
        }
        if (has_data_command && logical_offset != output.size())
            throw ParseError("IPAK block logical offset does not match extracted size");

        pos += kBlockHeaderSize;
        if (commands_size > entry_end - pos)
            throw ParseError("IPAK commands extend past the indexed entry");

        for (std::uint32_t i = 0; i < command_count; ++i) {
            const auto& command = commands[i];
            const auto compressed = file.read(pos, command.size);
            pos += command.size;

            if (command.compression == 0) {
                if (compressed.size() > kMaxEntryOutput - output.size())
                    throw ParseError("entry exceeds the configured decompressed-size limit");
                output.insert(output.end(), compressed.begin(), compressed.end());
            } else if (command.compression == 1) {
                std::array<std::uint8_t, kLzoOutputLimit> decompressed{};
                lzo_uint output_size = static_cast<lzo_uint>(decompressed.size());
                const auto result = lzo1x_decompress_safe(
                    compressed.data(), static_cast<lzo_uint>(compressed.size()), decompressed.data(), &output_size, nullptr);
                if (result != LZO_E_OK)
                    throw ParseError("LZO decompression failed with code " + std::to_string(result));
                if (static_cast<std::size_t>(output_size) > kMaxEntryOutput - output.size())
                    throw ParseError("entry exceeds the configured decompressed-size limit");
                output.insert(output.end(), decompressed.begin(), decompressed.begin() + static_cast<std::size_t>(output_size));
            } else {
            }
        }
    }

    if (output.empty())
        throw ParseError("entry decompressed to an empty file");
    return output;
}

std::uint64_t calculate_mip_size(const std::uint8_t format, const std::uint32_t width, const std::uint32_t height, const std::uint32_t depth) {
    if (width == 0 || height == 0 || depth == 0)
        throw ParseError("IWI has a zero dimension");

    if (format == 11) {
        const auto blocks_w = std::max<std::uint64_t>(1, (width + 3u) / 4u);
        const auto blocks_h = std::max<std::uint64_t>(1, (height + 3u) / 4u);
        return checked_mul(checked_mul(checked_mul(blocks_w, blocks_h, "BC1 mip size"), 8, "BC1 mip size"), depth, "BC1 mip size");
    }
    if (format == 12 || format == 13 || format == 14) {
        const auto blocks_w = std::max<std::uint64_t>(1, (width + 3u) / 4u);
        const auto blocks_h = std::max<std::uint64_t>(1, (height + 3u) / 4u);
        return checked_mul(checked_mul(checked_mul(blocks_w, blocks_h, "BC mip size"), 16, "BC mip size"), depth, "BC mip size");
    }

    std::uint64_t bytes_per_pixel = 0;
    switch (format) {
        case 1: bytes_per_pixel = 4; break;
        case 2: bytes_per_pixel = 3; break;
        case 3: bytes_per_pixel = 2; break;
        case 4: bytes_per_pixel = 1; break;
        case 5: bytes_per_pixel = 1; break;
        case 19: bytes_per_pixel = 8; break;
        default: throw ParseError("unsupported T6 IWI format " + std::to_string(format));
    }
    return checked_mul(checked_mul(checked_mul(width, height, "IWI mip size"), depth, "IWI mip size"), bytes_per_pixel, "IWI mip size");
}

ImageInfo parse_iwi(const std::vector<std::uint8_t>& iwi) {
    if (iwi.size() < kIwi27HeaderSize)
        throw ParseError("decompressed entry is too small to be a T6 IWI");
    if (!(iwi[0] == 'I' && iwi[1] == 'W' && iwi[2] == 'i'))
        throw ParseError("decompressed entry does not have IWI magic");
    if (iwi[3] != 27)
        throw ParseError("unsupported IWI version " + std::to_string(iwi[3]) + " (expected T6 version 27)");

    ImageInfo info{};
    info.format = iwi[4];
    info.flags = iwi[5];
    info.width = read_u16(iwi.data() + 6);
    info.height = read_u16(iwi.data() + 8);
    info.depth = read_u16(iwi.data() + 10);
    info.cubemap = (info.flags & (1u << 2u)) != 0;
    info.volume = (info.flags & (1u << 3u)) != 0;
    if (info.cubemap && info.volume)
        throw ParseError("IWI cannot be both a cubemap and volume texture");
    if (info.width == 0 || info.height == 0 || info.depth == 0)
        throw ParseError("IWI contains a zero dimension");

    const bool has_mips = (info.flags & (1u << 1u)) == 0;
    if (!has_mips) {
        info.mip_count = 1;
    } else {
        auto largest = (std::max)({info.width, info.height, info.depth});
        info.mip_count = 1;
        while (largest > 1) {
            largest >>= 1u;
            ++info.mip_count;
        }
    }

    (void)calculate_mip_size(info.format, 1, 1, 1);
    return info;
}

std::array<std::uint8_t, 8> make_bc4_palette(const std::uint8_t first, const std::uint8_t second) {
    std::array<std::uint8_t, 8> palette{};
    palette[0] = first;
    palette[1] = second;

    if (first > second) {
        for (std::uint32_t i = 1; i <= 6; ++i) {
            palette[i + 1] = static_cast<std::uint8_t>(
                ((7u - i) * static_cast<std::uint32_t>(first) +
                 i * static_cast<std::uint32_t>(second) + 3u) / 7u);
        }
    } else {
        for (std::uint32_t i = 1; i <= 4; ++i) {
            palette[i + 1] = static_cast<std::uint8_t>(
                ((5u - i) * static_cast<std::uint32_t>(first) +
                 i * static_cast<std::uint32_t>(second) + 2u) / 5u);
        }
        palette[6] = 0;
        palette[7] = 255;
    }
    return palette;
}

std::array<std::uint8_t, 16> decode_bc4_block(const std::uint8_t* block) {
    const auto palette = make_bc4_palette(block[0], block[1]);
    std::uint64_t indices = 0;
    for (std::uint32_t i = 0; i < 6; ++i)
        indices |= static_cast<std::uint64_t>(block[2 + i]) << (8u * i);

    std::array<std::uint8_t, 16> values{};
    for (std::uint32_t pixel = 0; pixel < 16; ++pixel) {
        const auto index = static_cast<std::uint32_t>((indices >> (3u * pixel)) & 0x7u);
        values[pixel] = palette[index];
    }
    return values;
}

std::vector<std::uint8_t> decode_bc5_to_bgra(
    const std::uint8_t* blocks,
    const std::size_t block_data_size,
    const std::uint32_t width,
    const std::uint32_t height) {

    const auto blocks_wide = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto blocks_high = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto expected_size = checked_mul(
        checked_mul(blocks_wide, blocks_high, "BC5 block count"),
        16,
        "BC5 data size");
    if (block_data_size != expected_size)
        throw ParseError("BC5 mip size does not match its dimensions");

    const auto pixel_count = checked_mul(width, height, "normal-map pixel count");
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(checked_mul(pixel_count, 4, "normal-map output size")));

    for (std::uint32_t block_y = 0; block_y < blocks_high; ++block_y) {
        for (std::uint32_t block_x = 0; block_x < blocks_wide; ++block_x) {
            const auto block_index = static_cast<std::uint64_t>(block_y) * blocks_wide + block_x;
            const auto* block = blocks + static_cast<std::size_t>(block_index * 16u);
            const auto red = decode_bc4_block(block);
            const auto green = decode_bc4_block(block + 8);

            for (std::uint32_t local_y = 0; local_y < 4; ++local_y) {
                const auto y = block_y * 4u + local_y;
                if (y >= height)
                    continue;

                for (std::uint32_t local_x = 0; local_x < 4; ++local_x) {
                    const auto x = block_x * 4u + local_x;
                    if (x >= width)
                        continue;

                    const auto source = local_y * 4u + local_x;
                    const auto nx = static_cast<double>(red[source]) / 127.5 - 1.0;
                    const auto ny = static_cast<double>(green[source]) / 127.5 - 1.0;
                    const auto nz_squared = std::max(0.0, 1.0 - nx * nx - ny * ny);
                    const auto blue_value = static_cast<int>(std::sqrt(nz_squared) * 127.5 + 127.5 + 0.5);
                    const auto blue = static_cast<std::uint8_t>(std::clamp(blue_value, 0, 255));

                    const auto destination = (static_cast<std::uint64_t>(y) * width + x) * 4u;
                    pixels[static_cast<std::size_t>(destination + 0u)] = blue;
                    pixels[static_cast<std::size_t>(destination + 1u)] = green[source];
                    pixels[static_cast<std::size_t>(destination + 2u)] = red[source];
                    pixels[static_cast<std::size_t>(destination + 3u)] = 255;
                }
            }
        }
    }
    return pixels;
}

std::uint16_t pack_rgb565(
    const std::uint8_t red,
    const std::uint8_t green,
    const std::uint8_t blue) {

    const auto r = static_cast<std::uint16_t>((static_cast<std::uint32_t>(red) * 31u + 127u) / 255u);
    const auto g = static_cast<std::uint16_t>((static_cast<std::uint32_t>(green) * 63u + 127u) / 255u);
    const auto b = static_cast<std::uint16_t>((static_cast<std::uint32_t>(blue) * 31u + 127u) / 255u);
    return static_cast<std::uint16_t>((r << 11u) | (g << 5u) | b);
}

std::array<std::uint8_t, 3> unpack_rgb565(const std::uint16_t value) {
    const auto r = static_cast<std::uint32_t>((value >> 11u) & 31u);
    const auto g = static_cast<std::uint32_t>((value >> 5u) & 63u);
    const auto b = static_cast<std::uint32_t>(value & 31u);
    return {
        static_cast<std::uint8_t>((r * 255u + 15u) / 31u),
        static_cast<std::uint8_t>((g * 255u + 31u) / 63u),
        static_cast<std::uint8_t>((b * 255u + 15u) / 31u)
    };
}

std::array<std::array<std::uint8_t, 3>, 4> make_bc1_palette(
    const std::uint16_t color0,
    const std::uint16_t color1) {

    std::array<std::array<std::uint8_t, 3>, 4> palette{};
    palette[0] = unpack_rgb565(color0);
    palette[1] = unpack_rgb565(color1);

    for (std::size_t channel = 0; channel < 3; ++channel) {
        palette[2][channel] = static_cast<std::uint8_t>(
            (2u * static_cast<std::uint32_t>(palette[0][channel]) +
             static_cast<std::uint32_t>(palette[1][channel]) + 1u) / 3u);
        palette[3][channel] = static_cast<std::uint8_t>(
            (static_cast<std::uint32_t>(palette[0][channel]) +
             2u * static_cast<std::uint32_t>(palette[1][channel]) + 1u) / 3u);
    }
    return palette;
}

std::vector<std::uint8_t> encode_bgra_to_bc3(
    const std::vector<std::uint8_t>& pixels,
    const std::uint32_t width,
    const std::uint32_t height) {

    const auto expected_size = checked_mul(
        checked_mul(width, height, "BGRA pixel count"),
        4,
        "BGRA data size");
    if (pixels.size() != expected_size)
        throw ParseError("BGRA mip size does not match its dimensions");

    const auto blocks_wide = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto blocks_high = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto output_size = checked_mul(
        checked_mul(blocks_wide, blocks_high, "BC3 block count"),
        16,
        "BC3 data size");
    std::vector<std::uint8_t> output(static_cast<std::size_t>(output_size));

    for (std::uint32_t block_y = 0; block_y < blocks_high; ++block_y) {
        for (std::uint32_t block_x = 0; block_x < blocks_wide; ++block_x) {
            std::array<std::array<std::uint8_t, 3>, 16> colors{};
            std::array<std::uint8_t, 3> minimum{255, 255, 255};
            std::array<std::uint8_t, 3> maximum{0, 0, 0};

            for (std::uint32_t local_y = 0; local_y < 4; ++local_y) {
                const auto y = std::min(block_y * 4u + local_y, height - 1u);
                for (std::uint32_t local_x = 0; local_x < 4; ++local_x) {
                    const auto x = std::min(block_x * 4u + local_x, width - 1u);
                    const auto source = (static_cast<std::uint64_t>(y) * width + x) * 4u;
                    const auto pixel = local_y * 4u + local_x;
                    colors[pixel] = {
                        pixels[static_cast<std::size_t>(source + 2u)],
                        pixels[static_cast<std::size_t>(source + 1u)],
                        pixels[static_cast<std::size_t>(source + 0u)]
                    };
                    for (std::size_t channel = 0; channel < 3; ++channel) {
                        minimum[channel] = std::min(minimum[channel], colors[pixel][channel]);
                        maximum[channel] = std::max(maximum[channel], colors[pixel][channel]);
                    }
                }
            }

            auto color0 = pack_rgb565(maximum[0], maximum[1], maximum[2]);
            auto color1 = pack_rgb565(minimum[0], minimum[1], minimum[2]);
            if (color0 < color1)
                std::swap(color0, color1);
            if (color0 == color1) {
                if (color0 < 0xFFFFu)
                    ++color0;
                else
                    --color1;
            }

            const auto palette = make_bc1_palette(color0, color1);
            std::uint32_t indices = 0;
            for (std::uint32_t pixel = 0; pixel < 16; ++pixel) {
                std::uint32_t best_index = 0;
                std::uint32_t best_error = std::numeric_limits<std::uint32_t>::max();
                for (std::uint32_t candidate = 0; candidate < 4; ++candidate) {
                    std::uint32_t error = 0;
                    for (std::size_t channel = 0; channel < 3; ++channel) {
                        const auto delta = static_cast<int>(colors[pixel][channel]) -
                                           static_cast<int>(palette[candidate][channel]);
                        error += static_cast<std::uint32_t>(delta * delta);
                    }
                    if (error < best_error) {
                        best_error = error;
                        best_index = candidate;
                    }
                }
                indices |= best_index << (2u * pixel);
            }

            const auto block_index = static_cast<std::uint64_t>(block_y) * blocks_wide + block_x;
            auto* block = output.data() + static_cast<std::size_t>(block_index * 16u);
            block[0] = 255;
            block[1] = 255;
            for (std::size_t i = 2; i < 8; ++i)
                block[i] = 0;
            block[8] = static_cast<std::uint8_t>(color0);
            block[9] = static_cast<std::uint8_t>(color0 >> 8u);
            block[10] = static_cast<std::uint8_t>(color1);
            block[11] = static_cast<std::uint8_t>(color1 >> 8u);
            block[12] = static_cast<std::uint8_t>(indices);
            block[13] = static_cast<std::uint8_t>(indices >> 8u);
            block[14] = static_cast<std::uint8_t>(indices >> 16u);
            block[15] = static_cast<std::uint8_t>(indices >> 24u);
        }
    }
    return output;
}

std::vector<std::uint8_t> transcode_bc5_to_dxt5(
    const std::uint8_t* blocks,
    const std::size_t block_data_size,
    const std::uint32_t width,
    const std::uint32_t height) {

    return encode_bgra_to_bc3(
        decode_bc5_to_bgra(blocks, block_data_size, width, height),
        width,
        height);
}

void append_dds_header(std::vector<std::uint8_t>& dds, const ImageInfo& info, const std::uint64_t top_level_size, const std::uint32_t output_bpp) {
    const bool compressed = info.format == 11 || info.format == 12 || info.format == 13 || info.format == 14;
    const bool use_dx10 = info.format == 19;

    append_u32(dds, fourcc('D', 'D', 'S', ' '));
    append_u32(dds, 124);

    auto flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT;
    flags |= compressed ? DDSD_LINEARSIZE : DDSD_PITCH;
    if (info.mip_count > 1) flags |= DDSD_MIPMAPCOUNT;
    if (info.volume) flags |= DDSD_DEPTH;
    append_u32(dds, flags);
    append_u32(dds, info.height);
    append_u32(dds, info.width);

    if (compressed) {
        if (top_level_size > std::numeric_limits<std::uint32_t>::max())
            throw ParseError("DDS top-level size exceeds 32-bit header field");
        append_u32(dds, static_cast<std::uint32_t>(top_level_size));
    } else {
        const auto pitch = checked_mul(info.width, output_bpp / 8u, "DDS pitch");
        if (pitch > std::numeric_limits<std::uint32_t>::max())
            throw ParseError("DDS pitch exceeds 32-bit header field");
        append_u32(dds, static_cast<std::uint32_t>(pitch));
    }

    append_u32(dds, info.volume ? info.depth : 0);
    append_u32(dds, info.mip_count);
    for (int i = 0; i < 11; ++i) append_u32(dds, 0);

    append_u32(dds, 32);
    switch (info.format) {
        case 11:
            append_u32(dds, DDPF_FOURCC); append_u32(dds, fourcc('D', 'X', 'T', '1'));
            for (int i = 0; i < 5; ++i) append_u32(dds, 0);
            break;
        case 12:
            append_u32(dds, DDPF_FOURCC); append_u32(dds, fourcc('D', 'X', 'T', '3'));
            for (int i = 0; i < 5; ++i) append_u32(dds, 0);
            break;
        case 13:
        case 14:
            append_u32(dds, DDPF_FOURCC); append_u32(dds, fourcc('D', 'X', 'T', '5'));
            for (int i = 0; i < 5; ++i) append_u32(dds, 0);
            break;
        case 19:
            append_u32(dds, DDPF_FOURCC); append_u32(dds, fourcc('D', 'X', '1', '0'));
            for (int i = 0; i < 5; ++i) append_u32(dds, 0);
            break;
        case 1:
            append_u32(dds, DDPF_RGB | DDPF_ALPHAPIXELS); append_u32(dds, 0); append_u32(dds, 32);
            append_u32(dds, 0x000000FF); append_u32(dds, 0x0000FF00); append_u32(dds, 0x00FF0000); append_u32(dds, 0xFF000000);
            break;
        case 2:
            append_u32(dds, DDPF_RGB); append_u32(dds, 0); append_u32(dds, 32);
            append_u32(dds, 0x00FF0000); append_u32(dds, 0x0000FF00); append_u32(dds, 0x000000FF); append_u32(dds, 0);
            break;
        case 3:
            append_u32(dds, DDPF_LUMINANCE | DDPF_ALPHAPIXELS); append_u32(dds, 0); append_u32(dds, 16);
            append_u32(dds, 0x000000FF); append_u32(dds, 0); append_u32(dds, 0); append_u32(dds, 0x0000FF00);
            break;
        case 4:
            append_u32(dds, DDPF_LUMINANCE); append_u32(dds, 0); append_u32(dds, 8);
            append_u32(dds, 0x000000FF); append_u32(dds, 0); append_u32(dds, 0); append_u32(dds, 0);
            break;
        case 5:
            append_u32(dds, DDPF_ALPHA); append_u32(dds, 0); append_u32(dds, 8);
            append_u32(dds, 0); append_u32(dds, 0); append_u32(dds, 0); append_u32(dds, 0x000000FF);
            break;
        default:
            throw ParseError("unsupported DDS pixel format");
    }

    auto caps = DDSCAPS_TEXTURE;
    if (info.mip_count > 1) caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP;
    if (info.cubemap) caps |= DDSCAPS_COMPLEX;
    append_u32(dds, caps);

    std::uint32_t caps2 = 0;
    if (info.cubemap) {
        caps2 |= DDSCAPS2_CUBEMAP | DDSCAPS2_CUBEMAP_POSITIVEX | DDSCAPS2_CUBEMAP_NEGATIVEX |
                 DDSCAPS2_CUBEMAP_POSITIVEY | DDSCAPS2_CUBEMAP_NEGATIVEY |
                 DDSCAPS2_CUBEMAP_POSITIVEZ | DDSCAPS2_CUBEMAP_NEGATIVEZ;
    }
    if (info.volume) caps2 |= DDSCAPS2_VOLUME;
    append_u32(dds, caps2);
    append_u32(dds, 0); append_u32(dds, 0); append_u32(dds, 0);

    if (use_dx10) {
        append_u32(dds, DXGI_FORMAT_R16G16B16A16_FLOAT);
        append_u32(dds, info.volume ? D3D10_RESOURCE_DIMENSION_TEXTURE3D : D3D10_RESOURCE_DIMENSION_TEXTURE2D);
        append_u32(dds, info.cubemap ? DDS_RESOURCE_MISC_TEXTURECUBE : 0);
        append_u32(dds, info.cubemap ? 6 : 1);
        append_u32(dds, 0);
    }
}

std::vector<std::uint8_t> convert_iwi_to_dds(const std::vector<std::uint8_t>& iwi, ImageInfo& info_out) {
    const auto info = parse_iwi(iwi);
    const std::uint64_t face_count = info.cubemap ? 6 : 1;

    struct MipSpan { std::size_t offset; std::size_t size; };
    std::vector<MipSpan> spans(info.mip_count);
    std::uint64_t input_pos = kIwi27HeaderSize;
    std::uint64_t current_file_size = kIwi27HeaderSize;
    std::uint64_t output_data_size = 0;

    for (std::int32_t level = static_cast<std::int32_t>(info.mip_count) - 1; level >= 0; --level) {
        const auto width = std::max<std::uint32_t>(1, info.width >> level);
        const auto height = std::max<std::uint32_t>(1, info.height >> level);
        const auto depth = info.volume ? std::max<std::uint32_t>(1, info.depth >> level) : 1;
        auto size = checked_mul(calculate_mip_size(info.format, width, height, depth), face_count, "IWI face data");
        if (size > iwi.size() - input_pos)
            throw ParseError("IWI ends in the middle of a mip level");
        spans[static_cast<std::size_t>(level)] = MipSpan{static_cast<std::size_t>(input_pos), static_cast<std::size_t>(size)};
        input_pos += size;
        current_file_size += size;

        if (level < 8) {
            const auto recorded = read_u32(iwi.data() + 32 + static_cast<std::size_t>(level) * 4);
            if (recorded != 0 && recorded != current_file_size)
                throw ParseError("IWI picmip size table does not match image data");
        }

        if (info.format == 2)
            size = checked_mul(size / 3, 4, "RGB-to-BGRA DDS conversion");
        output_data_size = checked_add(output_data_size, size, "DDS output size");
    }
    if (input_pos != iwi.size())
        throw ParseError("IWI has unexpected trailing data");
    if (output_data_size > kMaxEntryOutput)
        throw ParseError("DDS output exceeds the configured size limit");

    const auto top_depth = info.volume ? info.depth : 1;
    auto top_level_size = checked_mul(calculate_mip_size(info.format, info.width, info.height, top_depth), face_count, "DDS top mip size");
    if (info.format == 2) top_level_size = checked_mul(top_level_size / 3, 4, "DDS top mip conversion");

    std::vector<std::uint8_t> dds;
    const std::uint32_t output_bpp = info.format == 2 ? 32 : (info.format == 1 ? 32 : info.format == 3 ? 16 : info.format == 4 || info.format == 5 ? 8 : info.format == 19 ? 64 : 0);
    dds.reserve(static_cast<std::size_t>(148 + output_data_size));
    append_dds_header(dds, info, top_level_size, output_bpp);

    for (std::uint32_t level = 0; level < info.mip_count; ++level) {
        const auto span = spans[level];
        const auto* begin = iwi.data() + span.offset;

        if (info.format == 2) {
            if (span.size % 3 != 0)
                throw ParseError("RGB IWI mip size is not divisible by three");
            for (std::size_t i = 0; i < span.size; i += 3) {
                const auto r = begin[i + 0];
                const auto g = begin[i + 1];
                const auto b = begin[i + 2];
                dds.push_back(b);
                dds.push_back(g);
                dds.push_back(r);
                dds.push_back(0xFF);
            }
            continue;
        }

        if (info.format == 14) {
            const auto width = std::max<std::uint32_t>(1, info.width >> level);
            const auto height = std::max<std::uint32_t>(1, info.height >> level);
            const auto depth = info.volume ? std::max<std::uint32_t>(1, info.depth >> level) : 1;
            const auto surface_size = calculate_mip_size(info.format, width, height, 1);
            const auto surface_count = checked_mul(face_count, depth, "BC5 surface count");
            const auto expected_size = checked_mul(surface_size, surface_count, "BC5 mip surfaces");
            if (span.size != expected_size)
                throw ParseError("BC5 IWI mip size does not match its surfaces");

            for (std::uint64_t surface = 0; surface < surface_count; ++surface) {
                const auto surface_offset = checked_mul(surface, surface_size, "BC5 surface offset");
                const auto converted = transcode_bc5_to_dxt5(
                    begin + static_cast<std::size_t>(surface_offset),
                    static_cast<std::size_t>(surface_size),
                    width,
                    height);
                dds.insert(dds.end(), converted.begin(), converted.end());
            }
            continue;
        }

        dds.insert(dds.end(), begin, begin + span.size);
    }

    info_out = info;
    return dds;
}

void write_output_file(const fs::path& target, const std::vector<std::uint8_t>& data, const bool overwrite) {
    if (!overwrite && fs::exists(target))
        throw ParseError("output file already exists");

    auto temp = target;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out)
            throw ParseError("could not create output file");
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out)
            throw ParseError("failed while writing output file");
    }

    std::error_code ec;
    if (overwrite) fs::remove(target, ec);
    ec.clear();
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp);
        throw ParseError("could not finalize output file: " + ec.message());
    }
}

std::pair<Section, Section> read_sections(RandomAccessFile& file, std::uint32_t& item_count) {
    const auto header = file.read(0, kIpakHeaderSize);
    if (!(header[0] == 'K' && header[1] == 'A' && header[2] == 'P' && header[3] == 'I'))
        throw ParseError("invalid IPAK magic (only little-endian T6 PC IPAKs are supported)");
    const auto version = read_u32(header.data() + 4);
    if (version != kIpakVersion)
        throw ParseError("unsupported IPAK version 0x" + format_hash(version));
    const auto recorded_size = read_u32(header.data() + 8);
    if (recorded_size != 0 && recorded_size != file.size())
        throw ParseError("IPAK header size does not match the actual file size");
    const auto section_count = read_u32(header.data() + 12);
    if (section_count == 0 || section_count > kMaxSections)
        throw ParseError("invalid IPAK section count");
    const auto table_size = checked_mul(section_count, kSectionSize, "section table size");
    if (kIpakHeaderSize + table_size > file.size())
        throw ParseError("truncated IPAK section table");

    const auto table = file.read(kIpakHeaderSize, static_cast<std::size_t>(table_size));
    std::optional<Section> index_section;
    std::optional<Section> data_section;
    for (std::uint32_t i = 0; i < section_count; ++i) {
        const auto* p = table.data() + i * kSectionSize;
        Section section{read_u32(p), read_u32(p + 4), read_u32(p + 8), read_u32(p + 12)};
        const auto end = checked_add(section.offset, section.size, "section bounds");
        if (end > file.size())
            throw ParseError("IPAK section points outside the file");
        if (section.type == kIndexSectionType) {
            if (index_section) throw ParseError("IPAK has duplicate index sections");
            index_section = section;
        } else if (section.type == kDataSectionType) {
            if (data_section) throw ParseError("IPAK has duplicate data sections");
            data_section = section;
        }
    }
    if (!index_section || !data_section)
        throw ParseError("IPAK is missing its index or data section");
    if (index_section->item_count > kMaxEntries)
        throw ParseError("IPAK index entry count exceeds the safety limit");
    if (checked_mul(index_section->item_count, kIndexEntrySize, "index size") > index_section->size)
        throw ParseError("IPAK index section is too small for its declared entry count");
    item_count = index_section->item_count;
    return {*index_section, *data_section};
}

std::vector<IndexEntry> read_index(RandomAccessFile& file, const Section& index_section) {
    const auto bytes_to_read = checked_mul(index_section.item_count, kIndexEntrySize, "index data");
    const auto data = file.read(index_section.offset, static_cast<std::size_t>(bytes_to_read));
    std::vector<IndexEntry> entries;
    entries.reserve(index_section.item_count);
    for (std::uint32_t i = 0; i < index_section.item_count; ++i) {
        const auto* p = data.data() + i * kIndexEntrySize;
        entries.push_back(IndexEntry{read_u32(p), read_u32(p + 4), read_u32(p + 8), read_u32(p + 12)});
    }
    return entries;
}

}

ExtractionResult extract_archive(const fs::path& input_path, const ExtractionOptions& options) {
    ExtractionResult result{};
    RandomAccessFile file(input_path);
    std::uint32_t item_count = 0;
    const auto [index_section, data_section] = read_sections(file, item_count);
    const auto entries = read_index(file, index_section);
    result.total = entries.size();
    if (options.progress_callback)
        options.progress_callback(ExtractionProgress{0, result.total, 0, 0, 0, 0});

    const auto absolute_input = fs::absolute(input_path);
    const auto output_root = options.output_root.empty()
        ? absolute_input.parent_path() / "exported_files"
        : options.output_root;
    result.output_directory = output_root / absolute_input.stem();
    if (!options.verify_only)
        fs::create_directories(result.output_directory);

    std::ofstream manifest;
    if (!options.verify_only) {
        manifest.open(result.output_directory / "manifest.csv", std::ios::trunc);
        if (!manifest) throw ParseError("could not create manifest.csv");
        manifest << "index,data_hash,name_hash,physical_offset,physical_size,decompressed_size,format,width,height,depth,mips,status,output,error\n";
    }

    std::unordered_set<std::string> used_output_names;

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        std::string status = "ok";
        std::string output_file;
        std::string error;
        std::size_t decompressed_size = 0;
        ImageInfo info{};
        try {
            auto iwi = decompress_entry(file, data_section, entry);
            decompressed_size = iwi.size();
            const auto actual_hash = calculate_crc32(iwi) & 0x1FFFFFFFu;
            if (actual_hash != entry.data_hash)
                throw ParseError("CRC32/data hash mismatch");
            auto dds = convert_iwi_to_dds(iwi, info);
            bool used_linked_name = false;
            output_file = make_output_filename(entry, used_output_names, used_linked_name);
            if (!options.verify_only)
                write_output_file(result.output_directory / output_file, dds, options.overwrite);
            ++result.converted;
            if (used_linked_name)
                ++result.named;
            else
                ++result.fallback;
        } catch (const std::exception& ex) {
            status = "failed";
            error = ex.what();
            ++result.failed;
        }

        if (manifest) {
            manifest << i << ',' << format_hash(entry.data_hash) << ',' << format_hash(entry.name_hash) << ','
                     << (static_cast<std::uint64_t>(data_section.offset) + entry.offset) << ',' << entry.physical_size << ','
                     << decompressed_size << ',' << static_cast<unsigned>(info.format) << ',' << info.width << ',' << info.height << ','
                     << info.depth << ',' << info.mip_count << ',' << status << ',' << escape_csv(output_file) << ',' << escape_csv(error) << '\n';
        }

        if (options.progress_callback) {
            options.progress_callback(ExtractionProgress{
                i + 1, result.total, result.converted, result.failed, result.named, result.fallback
            });
        }
    }
    return result;
}

}
