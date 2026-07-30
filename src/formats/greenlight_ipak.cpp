#include "greenlight_ipak.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if __has_include(<minilzo.h>)
#include <minilzo.h>
#else
#error MiniLZO is required
#endif

namespace fs = std::filesystem;

namespace greenlight_ipak {
namespace {

constexpr std::uint32_t kIpakVersion = 0x00050000;
constexpr std::size_t kHeaderSize = 16;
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
constexpr std::uint32_t kMetadataSectionType = 3;
constexpr std::uint32_t kMetadataKeysSectionType = 4;

constexpr std::uint32_t DDSD_CAPS = 0x1;
constexpr std::uint32_t DDSD_HEIGHT = 0x2;
constexpr std::uint32_t DDSD_WIDTH = 0x4;
constexpr std::uint32_t DDSD_PIXELFORMAT = 0x1000;
constexpr std::uint32_t DDSD_MIPMAPCOUNT = 0x20000;
constexpr std::uint32_t DDSD_LINEARSIZE = 0x80000;
constexpr std::uint32_t DDPF_FOURCC = 0x4;
constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8;
constexpr std::uint32_t DDSCAPS_TEXTURE = 0x1000;
constexpr std::uint32_t DDSCAPS_MIPMAP = 0x400000;

class ParseError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

std::uint32_t read_be24(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 16u) |
           (static_cast<std::uint32_t>(p[1]) << 8u) |
           static_cast<std::uint32_t>(p[2]);
}

std::uint32_t read_be32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24u) |
           (static_cast<std::uint32_t>(p[1]) << 16u) |
           (static_cast<std::uint32_t>(p[2]) << 8u) |
           static_cast<std::uint32_t>(p[3]);
}

void append_le32(std::vector<std::uint8_t>& out, const std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8u));
    out.push_back(static_cast<std::uint8_t>(value >> 16u));
    out.push_back(static_cast<std::uint8_t>(value >> 24u));
}

constexpr std::uint32_t fourcc(const char a, const char b, const char c, const char d) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(a)) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(b)) << 8u) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(c)) << 16u) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(d)) << 24u);
}

std::uint64_t checked_add(const std::uint64_t a, const std::uint64_t b, const char* label) {
    if (b > std::numeric_limits<std::uint64_t>::max() - a)
        throw ParseError(std::string("integer overflow while calculating ") + label);
    return a + b;
}

std::uint64_t checked_mul(const std::uint64_t a, const std::uint64_t b, const char* label) {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
        throw ParseError(std::string("integer overflow while calculating ") + label);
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

struct ArchiveSections {
    Section index;
    Section data;
    Section metadata;
    std::optional<Section> metadata_keys;
};

struct EntryKey {
    std::uint32_t image_hash = 0;
    std::uint32_t chunk_hash = 0;

    bool operator==(const EntryKey&) const = default;
};

struct EntryKeyHash {
    std::size_t operator()(const EntryKey& key) const noexcept {
        return static_cast<std::size_t>(
            (static_cast<std::uint64_t>(key.image_hash) << 32u) |
            static_cast<std::uint64_t>(key.chunk_hash));
    }
};

struct IndexEntry {
    EntryKey key;
    std::uint32_t offset = 0;
    std::uint32_t physical_size = 0;
};

struct MetadataRecord {
    EntryKey key;
    std::string source_name;
    std::uint32_t data_offset = 0;
    std::uint32_t data_size = 0;
};

struct ImageChunk {
    IndexEntry entry;
    MetadataRecord metadata;
    std::vector<std::uint8_t> raw;
};

enum class TextureKind {
    Dxt1,
    Dxt5,
    Dxn
};

struct TextureLayout {
    TextureKind kind = TextureKind::Dxt1;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::size_t exact_mips = 0;
    std::size_t first_mip_tiled_size = 0;
    std::size_t first_chunk_mips = 1;
    bool packed_mip_tail = false;
    double score = std::numeric_limits<double>::infinity();
    double confidence = 0.0;
};

std::string to_lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](const unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string format_hash(const std::uint32_t value) {
    std::ostringstream stream;
    stream << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
    return stream.str();
}

std::uint32_t parse_decimal(const std::string& value, const char* field) {
    std::size_t consumed = 0;
    unsigned long parsed = 0;
    try {
        parsed = std::stoul(value, &consumed, 10);
    } catch (...) {
        throw ParseError(std::string("invalid metadata value for ") + field);
    }
    if (consumed != value.size() || parsed > std::numeric_limits<std::uint32_t>::max())
        throw ParseError(std::string("invalid metadata value for ") + field);
    return static_cast<std::uint32_t>(parsed);
}

std::string csv_quote(const std::string& value) {
    if (value.find_first_of(",\"\r\n") == std::string::npos)
        return value;
    std::string result = "\"";
    for (const auto ch : value) {
        if (ch == '"')
            result += '"';
        result += ch;
    }
    result += '"';
    return result;
}

std::string sanitize_output_stem(std::string value) {
    std::replace(value.begin(), value.end(), '\\', '/');
    const auto separator = value.find_last_of('/');
    if (separator != std::string::npos)
        value.erase(0, separator + 1);

    auto lower = to_lower(value);
    if (lower.size() >= 4 && lower.ends_with(".iwi"))
        value.resize(value.size() - 4);

    for (auto& ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*')
            ch = '_';
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '.'))
        value.pop_back();
    return value;
}

ArchiveSections read_sections(RandomAccessFile& file) {
    const auto header = file.read(0, kHeaderSize);
    if (!(header[0] == 'I' && header[1] == 'P' && header[2] == 'A' && header[3] == 'K'))
        throw ParseError("invalid GreenLight IPAK magic");

    const auto version = read_be32(header.data() + 4);
    if (version != kIpakVersion)
        throw ParseError("unsupported GreenLight IPAK version 0x" + format_hash(version));

    const auto recorded_size = read_be32(header.data() + 8);
    if (recorded_size != 0 && recorded_size != file.size())
        throw ParseError("IPAK header size does not match the actual file size");

    const auto section_count = read_be32(header.data() + 12);
    if (section_count == 0 || section_count > kMaxSections)
        throw ParseError("invalid IPAK section count");

    const auto table_size = checked_mul(section_count, kSectionSize, "section table size");
    if (kHeaderSize + table_size > file.size())
        throw ParseError("truncated IPAK section table");

    const auto table = file.read(kHeaderSize, static_cast<std::size_t>(table_size));
    std::optional<Section> index;
    std::optional<Section> data;
    std::optional<Section> metadata;
    std::optional<Section> metadata_keys;

    for (std::uint32_t i = 0; i < section_count; ++i) {
        const auto* p = table.data() + static_cast<std::size_t>(i) * kSectionSize;
        Section section{read_be32(p), read_be32(p + 4), read_be32(p + 8), read_be32(p + 12)};

        if (checked_add(section.offset, section.size, "section bounds") > file.size())
            throw ParseError("IPAK section points outside the file");

        switch (section.type) {
            case kIndexSectionType: index = section; break;
            case kDataSectionType: data = section; break;
            case kMetadataSectionType: metadata = section; break;
            case kMetadataKeysSectionType: metadata_keys = section; break;
            default: break;
        }
    }

    if (!index || !data || !metadata)
        throw ParseError("GreenLight IPAK is missing its index, data, or metadata section");
    if (index->item_count > kMaxEntries)
        throw ParseError("IPAK index entry count exceeds the safety limit");
    if (checked_mul(index->item_count, kIndexEntrySize, "index size") > index->size)
        throw ParseError("IPAK index section is too small for its entry count");

    return {*index, *data, *metadata, metadata_keys};
}

std::vector<IndexEntry> read_index(RandomAccessFile& file, const Section& section) {
    const auto byte_count = checked_mul(section.item_count, kIndexEntrySize, "index data");
    const auto data = file.read(section.offset, static_cast<std::size_t>(byte_count));

    std::vector<IndexEntry> entries;
    entries.reserve(section.item_count);
    for (std::uint32_t i = 0; i < section.item_count; ++i) {
        const auto* p = data.data() + static_cast<std::size_t>(i) * kIndexEntrySize;
        entries.push_back({
            {read_be32(p), read_be32(p + 4)},
            read_be32(p + 8),
            read_be32(p + 12)
        });
    }
    return entries;
}

std::unordered_map<EntryKey, MetadataRecord, EntryKeyHash> read_metadata(
    RandomAccessFile& file,
    const Section& section,
    std::unordered_map<std::uint32_t, std::size_t>& catalog_counts) {

    const auto data = file.read(section.offset, section.size);
    std::unordered_map<EntryKey, MetadataRecord, EntryKeyHash> records;
    records.reserve(section.item_count);

    std::size_t position = 0;
    while (position < data.size()) {
        if (data.size() - position < 16)
            throw ParseError("truncated GreenLight IPAK metadata record");

        const auto* p = data.data() + position;
        const EntryKey key{read_be32(p), read_be32(p + 4)};
        const auto text_size = read_be32(p + 8);
        if (text_size > data.size() - position - 16)
            throw ParseError("GreenLight IPAK metadata text extends past its section");

        const std::string text(
            reinterpret_cast<const char*>(p + 16),
            reinterpret_cast<const char*>(p + 16 + text_size));

        std::unordered_map<std::string, std::string> fields;
        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            const auto separator = line.find(": ");
            if (separator != std::string::npos)
                fields.emplace(line.substr(0, separator), line.substr(separator + 2));
        }

        for (const auto* field : {"iwi", "offset", "size"}) {
            if (!fields.contains(field))
                throw ParseError(std::string("GreenLight IPAK metadata is missing ") + field);
        }

        MetadataRecord record{};
        record.key = key;
        record.source_name = fields.at("iwi");
        record.data_offset = parse_decimal(fields.at("offset"), "offset");
        record.data_size = parse_decimal(fields.at("size"), "size");
        if (record.data_size == 0)
            throw ParseError("GreenLight IPAK metadata contains a zero-sized chunk");

        if (!records.emplace(key, record).second)
            throw ParseError("GreenLight IPAK contains duplicate metadata keys");
        ++catalog_counts[key.image_hash];

        position += 16 + text_size;
    }

    if (section.item_count != 0 && records.size() != section.item_count)
        throw ParseError("GreenLight IPAK metadata count does not match its section header");
    return records;
}

std::vector<std::uint8_t> extract_entry(
    RandomAccessFile& file,
    const Section& data_section,
    const IndexEntry& entry) {

    const auto entry_start = checked_add(data_section.offset, entry.offset, "entry offset");
    const auto entry_end = checked_add(entry_start, entry.physical_size, "entry end");
    const auto data_end = checked_add(data_section.offset, data_section.size, "data section end");
    if (entry_end > data_end || entry_end > file.size())
        throw ParseError("index entry points outside the data section");

    std::vector<std::uint8_t> output;
    std::uint64_t position = entry_start;

    while (position < entry_end) {
        position = align_to(position, kBlockHeaderSize);
        if (position == entry_end)
            break;
        if (position > entry_end || kBlockHeaderSize > entry_end - position)
            throw ParseError("truncated GreenLight IPAK block header");

        const auto header = file.read(position, kBlockHeaderSize);
        const auto command_count = static_cast<std::uint32_t>(header[0]);
        const auto logical_offset = read_be24(header.data() + 1);
        if (command_count > kMaxBlockCommands)
            throw ParseError("GreenLight IPAK block has more than 31 commands");
        if (logical_offset != output.size())
            throw ParseError("GreenLight IPAK block logical offset does not match extracted size");

        struct Command {
            std::uint32_t size = 0;
            std::uint8_t compression = 0;
        };
        std::array<Command, kMaxBlockCommands> commands{};
        std::uint64_t command_bytes = 0;

        for (std::uint32_t i = 0; i < command_count; ++i) {
            const auto* command = header.data() + 4 + static_cast<std::size_t>(i) * 4;
            commands[i] = {read_be24(command + 1), command[0]};
            command_bytes = checked_add(command_bytes, commands[i].size, "command data size");
        }

        position += kBlockHeaderSize;
        if (command_bytes > entry_end - position)
            throw ParseError("GreenLight IPAK commands extend past their indexed entry");

        for (std::uint32_t i = 0; i < command_count; ++i) {
            const auto& command = commands[i];
            const auto input = file.read(position, command.size);
            position += command.size;

            if (command.compression == 0) {
                if (input.size() > kMaxEntryOutput - output.size())
                    throw ParseError("entry exceeds the configured output-size limit");
                output.insert(output.end(), input.begin(), input.end());
            } else if (command.compression == 1) {
                std::array<std::uint8_t, kLzoOutputLimit> decompressed{};
                lzo_uint output_size = static_cast<lzo_uint>(decompressed.size());
                const auto result = lzo1x_decompress_safe(
                    input.data(),
                    static_cast<lzo_uint>(input.size()),
                    decompressed.data(),
                    &output_size,
                    nullptr);
                if (result != LZO_E_OK)
                    throw ParseError("LZO decompression failed with code " + std::to_string(result));
                if (static_cast<std::size_t>(output_size) > kMaxEntryOutput - output.size())
                    throw ParseError("entry exceeds the configured output-size limit");
                output.insert(
                    output.end(),
                    decompressed.begin(),
                    decompressed.begin() + static_cast<std::size_t>(output_size));
            } else {
                throw ParseError("unsupported GreenLight IPAK compression mode " +
                    std::to_string(command.compression));
            }
        }
    }

    if (output.empty())
        throw ParseError("entry extracted to an empty buffer");
    return output;
}

std::uint32_t integer_log2(std::uint32_t value) {
    std::uint32_t result = 0;
    while (value > 1) {
        value >>= 1u;
        ++result;
    }
    return result;
}

std::uint32_t tiled_offset(
    const std::uint32_t x,
    const std::uint32_t y,
    const std::uint32_t width,
    const std::uint32_t log_bytes_per_block) {

    const auto aligned_width = static_cast<std::uint32_t>(align_to(width, 32));
    const auto macro = ((x >> 5u) + (y >> 5u) * (aligned_width >> 5u)) << (log_bytes_per_block + 7u);
    const auto micro = ((x & 7u) + ((y & 0xEu) << 2u)) << log_bytes_per_block;
    const auto offset = macro + ((micro & ~0xFu) << 1u) + (micro & 0xFu) + ((y & 1u) << 4u);

    return (((offset & ~0x1FFu) << 3u) +
            ((y & 16u) << 7u) +
            ((offset & 0x1C0u) << 2u) +
            (((((y & 8u) >> 2u) + (x >> 3u)) & 3u) << 6u) +
            (offset & 0x3Fu)) >> log_bytes_per_block;
}

std::uint32_t bytes_per_block(const TextureKind kind) {
    return kind == TextureKind::Dxt1 ? 8u : 16u;
}

std::uint64_t tiled_surface_size(
    const std::uint32_t width,
    const std::uint32_t height,
    const TextureKind kind) {

    const auto aligned_width = align_to(width, 128);
    const auto aligned_height = align_to(height, 128);
    return checked_mul(
        checked_mul(aligned_width / 4u, aligned_height / 4u, "tiled block count"),
        bytes_per_block(kind),
        "tiled surface size");
}

std::vector<std::uint8_t> untile_texture_level(
    const std::vector<std::uint8_t>& tiled,
    const std::uint32_t width,
    const std::uint32_t height,
    const TextureKind kind) {

    const auto block_size = bytes_per_block(kind);
    const auto aligned_width = static_cast<std::uint32_t>(align_to(width, 128));
    const auto aligned_height = static_cast<std::uint32_t>(align_to(height, 128));
    const auto tiled_block_width = aligned_width / 4u;
    const auto tiled_block_height = aligned_height / 4u;
    const auto output_block_width = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto output_block_height = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto log_bytes_per_block = integer_log2(block_size);

    const auto required_tiled_size = checked_mul(
        checked_mul(tiled_block_width, tiled_block_height, "tiled block count"),
        block_size,
        "tiled texture size");
    if (tiled.size() != required_tiled_size)
        throw ParseError("tiled mip size does not match its inferred dimensions");

    const auto output_size = checked_mul(
        checked_mul(output_block_width, output_block_height, "linear block count"),
        block_size,
        "linear texture size");
    if (output_size > kMaxEntryOutput)
        throw ParseError("linear texture exceeds the configured output-size limit");

    std::vector<std::uint8_t> linear(static_cast<std::size_t>(output_size));
    const auto tiled_block_count = checked_mul(tiled_block_width, tiled_block_height, "tiled block count");

    for (std::uint32_t y = 0; y < output_block_height; ++y) {
        for (std::uint32_t x = 0; x < output_block_width; ++x) {
            const auto source_block = tiled_offset(x, y, tiled_block_width, log_bytes_per_block);
            if (source_block >= tiled_block_count)
                throw ParseError("GreenLight tiled address falls outside its aligned surface");

            const auto source_offset = checked_mul(source_block, block_size, "tiled source offset");
            const auto destination_block = checked_add(
                checked_mul(y, output_block_width, "linear destination row"),
                x,
                "linear destination block");
            const auto destination_offset = checked_mul(destination_block, block_size, "linear destination offset");

            std::copy_n(
                tiled.data() + static_cast<std::size_t>(source_offset),
                block_size,
                linear.data() + static_cast<std::size_t>(destination_offset));
        }
    }

    for (std::size_t i = 0; i + 1 < linear.size(); i += 2)
        std::swap(linear[i], linear[i + 1]);
    return linear;
}

std::array<double, 4> decode_rgb565_average(
    const std::uint8_t* block,
    const std::size_t offset,
    const bool include_alpha,
    const bool dxt5_alpha) {

    const auto first = static_cast<std::uint16_t>(block[offset]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(block[offset + 1]) << 8u);
    const auto second = static_cast<std::uint16_t>(block[offset + 2]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(block[offset + 3]) << 8u);

    const auto channel = [](const std::uint16_t value, const std::uint16_t mask, const unsigned shift, const double scale) {
        return static_cast<double>((value & mask) >> shift) * scale;
    };

    const double r = (channel(first, static_cast<std::uint16_t>(0xF800u), 11u, 255.0 / 31.0) +
                      channel(second, static_cast<std::uint16_t>(0xF800u), 11u, 255.0 / 31.0)) * 0.5;
    const double g = (channel(first, static_cast<std::uint16_t>(0x07E0u), 5u, 255.0 / 63.0) +
                      channel(second, static_cast<std::uint16_t>(0x07E0u), 5u, 255.0 / 63.0)) * 0.5;
    const double b = (channel(first, static_cast<std::uint16_t>(0x001Fu), 0u, 255.0 / 31.0) +
                      channel(second, static_cast<std::uint16_t>(0x001Fu), 0u, 255.0 / 31.0)) * 0.5;
    const double a = include_alpha && dxt5_alpha
        ? (static_cast<double>(block[0]) + static_cast<double>(block[1])) * 0.5
        : 255.0;
    return {r, g, b, a};
}

std::array<double, 4> block_signature(const std::uint8_t* block, const TextureKind kind) {
    if (kind == TextureKind::Dxt1)
        return decode_rgb565_average(block, 0, false, false);
    if (kind == TextureKind::Dxt5)
        return decode_rgb565_average(block, 8, true, true);

    return {
        (static_cast<double>(block[0]) + static_cast<double>(block[1])) * 0.5,
        (static_cast<double>(block[8]) + static_cast<double>(block[9])) * 0.5,
        128.0,
        255.0
    };
}

double coherence_score(
    const std::vector<std::uint8_t>& tiled,
    const std::uint32_t width,
    const std::uint32_t height,
    const TextureKind kind) {

    const auto linear = untile_texture_level(tiled, width, height, kind);
    const auto block_size = bytes_per_block(kind);
    const auto blocks_wide = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto blocks_high = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto block_count = checked_mul(blocks_wide, blocks_high, "coherence block count");
    const auto step = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(
        std::sqrt(static_cast<double>(block_count) / 50'000.0)));

    double sum = 0.0;
    double squared_sum = 0.0;
    std::size_t component_count = 0;
    double edge_sum = 0.0;
    std::size_t edge_count = 0;

    const auto signature_at = [&](const std::uint32_t x, const std::uint32_t y) {
        const auto index = static_cast<std::uint64_t>(y) * blocks_wide + x;
        return block_signature(
            linear.data() + static_cast<std::size_t>(index * block_size),
            kind);
    };

    for (std::uint32_t y = 0; y < blocks_high; y += step) {
        std::optional<std::array<double, 4>> previous;
        for (std::uint32_t x = 0; x < blocks_wide; x += step) {
            const auto current = signature_at(x, y);
            for (const auto value : current) {
                sum += value;
                squared_sum += value * value;
                ++component_count;
            }
            if (previous) {
                double difference = 0.0;
                for (std::size_t component = 0; component < current.size(); ++component) {
                    const auto delta = current[component] - (*previous)[component];
                    difference += delta * delta;
                }
                edge_sum += difference / static_cast<double>(current.size());
                ++edge_count;
            }
            previous = current;
        }
    }

    for (std::uint32_t x = 0; x < blocks_wide; x += step) {
        std::optional<std::array<double, 4>> previous;
        for (std::uint32_t y = 0; y < blocks_high; y += step) {
            const auto current = signature_at(x, y);
            if (previous) {
                double difference = 0.0;
                for (std::size_t component = 0; component < current.size(); ++component) {
                    const auto delta = current[component] - (*previous)[component];
                    difference += delta * delta;
                }
                edge_sum += difference / static_cast<double>(current.size());
                ++edge_count;
            }
            previous = current;
        }
    }

    if (component_count == 0 || edge_count == 0)
        return 10.0;

    const auto mean = sum / static_cast<double>(component_count);
    const auto variance = std::max(
        1.0,
        squared_sum / static_cast<double>(component_count) - mean * mean);
    return (edge_sum / static_cast<double>(edge_count)) / variance;
}

bool is_packed_texture_name(const std::string& lower_name) {
    return lower_name.find("images/~~") != std::string::npos ||
           lower_name.find("-rgb&") != std::string::npos ||
           lower_name.find("_spc") != std::string::npos ||
           lower_name.find("_q-rgb") != std::string::npos;
}

bool is_normal_texture_name(const std::string& lower_name) {
    auto stem = lower_name;
    const auto separator = stem.find_last_of("/\\");
    if (separator != std::string::npos)
        stem.erase(0, separator + 1);
    if (stem.ends_with(".iwi"))
        stem.resize(stem.size() - 4);

    return stem.ends_with("_n") || stem.ends_with("_nml") ||
           stem.find("normal") != std::string::npos;
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> explicit_dimensions(const std::string& name) {
    static const std::regex expression(R"((\d{2,4})x(\d{2,4}))", std::regex::icase);
    std::smatch match;
    if (!std::regex_search(name, match, expression))
        return std::nullopt;

    const auto width = std::stoul(match[1].str());
    const auto height = std::stoul(match[2].str());
    if (width == 0 || height == 0 || width > 8192 || height > 8192)
        return std::nullopt;
    return std::pair{
        static_cast<std::uint32_t>(width),
        static_cast<std::uint32_t>(height)};
}

std::string texture_kind_name(const TextureKind kind) {
    switch (kind) {
        case TextureKind::Dxt1: return "DXT1";
        case TextureKind::Dxt5: return "DXT5";
        case TextureKind::Dxn: return "DXN/ATI2";
    }
    return "unknown";
}

std::uint32_t texture_fourcc(const TextureKind kind) {
    switch (kind) {
        case TextureKind::Dxt1: return fourcc('D', 'X', 'T', '1');
        case TextureKind::Dxt5: return fourcc('D', 'X', 'T', '5');
        case TextureKind::Dxn: return fourcc('A', 'T', 'I', '2');
    }
    return 0;
}

TextureLayout infer_layout(const std::string& source_name, const std::vector<ImageChunk>& chunks) {
    if (chunks.empty() || chunks.front().metadata.data_offset != 0)
        throw ParseError("image does not contain its top-level streamed chunk");

    const auto lower_name = to_lower(source_name);
    const bool packed_hint = is_packed_texture_name(lower_name);
    const bool normal_hint = !packed_hint && is_normal_texture_name(lower_name);

    std::vector<TextureKind> kinds;
    if (normal_hint)
        kinds = {TextureKind::Dxn};
    else if (packed_hint)
        kinds = {TextureKind::Dxt5};
    else
        kinds = {TextureKind::Dxt1, TextureKind::Dxt5};

    constexpr std::array<std::uint32_t, 9> dimensions{
        16, 32, 64, 128, 256, 512, 1024, 2048, 4096
    };

    std::vector<TextureLayout> candidates;
    const auto explicit_size = explicit_dimensions(lower_name);

    for (const auto kind : kinds) {
        struct DimensionCandidate {
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::size_t first_mip_size = 0;
            std::size_t first_chunk_mips = 1;
            bool packed_tail = false;
        };

        std::vector<DimensionCandidate> dimension_candidates;
        const auto add_dimension_candidate = [&](const std::uint32_t width, const std::uint32_t height) {
            const auto first_surface_size = tiled_surface_size(width, height, kind);
            const auto chunk_size = static_cast<std::uint64_t>(chunks.front().raw.size());
            if (first_surface_size == chunk_size) {
                dimension_candidates.push_back({
                    width,
                    height,
                    static_cast<std::size_t>(first_surface_size),
                    1,
                    false});
                return;
            }

            if (chunks.size() == 1 && first_surface_size < chunk_size) {
                auto mip_width = width;
                auto mip_height = height;
                std::uint64_t consumed = 0;
                std::size_t full_mips = 0;

                while (full_mips < 16) {
                    const auto mip_size = tiled_surface_size(mip_width, mip_height, kind);
                    if (mip_size > chunk_size - consumed)
                        break;
                    consumed = checked_add(consumed, mip_size, "packed mip allocation");
                    ++full_mips;
                    mip_width = std::max<std::uint32_t>(1, mip_width / 2u);
                    mip_height = std::max<std::uint32_t>(1, mip_height / 2u);
                    if (consumed == chunk_size)
                        break;
                }

                if (full_mips != 0) {
                    const auto tail_size = chunk_size - consumed;
                    const auto next_mip_size = tiled_surface_size(mip_width, mip_height, kind);
                    const bool exact_multi_mip_chunk = tail_size == 0 && full_mips > 1;
                    const bool has_packed_tail = tail_size >= 4096 &&
                        tail_size < next_mip_size &&
                        tail_size % 4096 == 0;

                    if (exact_multi_mip_chunk || has_packed_tail) {
                        dimension_candidates.push_back({
                            width,
                            height,
                            static_cast<std::size_t>(first_surface_size),
                            full_mips,
                            has_packed_tail});
                    }
                }
            }
        };

        if (explicit_size) {
            add_dimension_candidate(explicit_size->first, explicit_size->second);
        } else {
            for (const auto width : dimensions) {
                for (const auto height : dimensions) {
                    const auto aspect = std::max(
                        static_cast<double>(width) / static_cast<double>(height),
                        static_cast<double>(height) / static_cast<double>(width));
                    if (aspect > 16.0)
                        continue;
                    add_dimension_candidate(width, height);
                }
            }
        }

        for (const auto& dimension : dimension_candidates) {
            const auto width = dimension.width;
            const auto height = dimension.height;
            std::size_t exact_mips = 0;
            std::uint64_t expected_offset = 0;
            auto mip_width = width;
            auto mip_height = height;

            for (std::size_t chunk_index = 0; chunk_index < chunks.size(); ++chunk_index) {
                const auto& chunk = chunks[chunk_index];
                if (chunk.metadata.data_offset != expected_offset)
                    break;

                if (chunk_index == 0 &&
                    (dimension.first_chunk_mips > 1 || dimension.packed_tail)) {
                    std::uint64_t packed_size = 0;
                    for (std::size_t mip = 0; mip < dimension.first_chunk_mips; ++mip) {
                        packed_size = checked_add(
                            packed_size,
                            tiled_surface_size(mip_width, mip_height, kind),
                            "packed mip size");
                        mip_width = std::max<std::uint32_t>(1, mip_width / 2u);
                        mip_height = std::max<std::uint32_t>(1, mip_height / 2u);
                    }
                    if (chunk.raw.size() < packed_size)
                        break;
                    exact_mips += dimension.first_chunk_mips;
                    expected_offset = checked_add(
                        expected_offset,
                        chunk.raw.size(),
                        "inferred mip offset");
                    continue;
                }

                const auto expected_size = tiled_surface_size(mip_width, mip_height, kind);
                if (chunk.raw.size() != expected_size)
                    break;
                ++exact_mips;
                expected_offset = checked_add(
                    expected_offset,
                    chunk.raw.size(),
                    "inferred mip offset");
                mip_width = std::max<std::uint32_t>(1, mip_width / 2u);
                mip_height = std::max<std::uint32_t>(1, mip_height / 2u);
            }
            if (exact_mips == 0)
                continue;

            std::vector<std::uint8_t> top_level(
                chunks.front().raw.begin(),
                chunks.front().raw.begin() + static_cast<std::ptrdiff_t>(dimension.first_mip_size));
            double score = coherence_score(top_level, width, height, kind);
            const auto aligned_width = static_cast<double>(align_to(width, 128));
            const auto aligned_height = static_cast<double>(align_to(height, 128));
            const auto padding_waste = 1.0 -
                (static_cast<double>(width) * static_cast<double>(height)) /
                (aligned_width * aligned_height);
            score += padding_waste * 0.65;

            const auto aspect_log = std::abs(std::log2(
                static_cast<double>(width) / static_cast<double>(height)));
            score += aspect_log * 0.04;
            score -= static_cast<double>(exact_mips - 1) * 0.12;

            if (!packed_hint && !normal_hint && kind == TextureKind::Dxt5)
                score += 0.14;

            const bool alpha_likely = lower_name.find("emblem") != std::string::npos ||
                lower_name.find("alpha") != std::string::npos ||
                lower_name.find("distortion") != std::string::npos ||
                lower_name.find("trans") != std::string::npos;
            if (alpha_likely) {
                if (kind == TextureKind::Dxt1)
                    score += 0.18;
                else if (kind == TextureKind::Dxt5)
                    score -= 0.05;
            }

            const bool landscape_likely = lower_name.find("loadscreen") != std::string::npos ||
                lower_name.find("emblem") != std::string::npos ||
                lower_name.find("banner") != std::string::npos ||
                lower_name.find("screen") != std::string::npos ||
                lower_name.find("atlas") != std::string::npos;
            if (landscape_likely && height > width)
                score += 0.10;

            if (lower_name.find("loadscreen") != std::string::npos) {
                const bool common_loadscreen =
                    (width == 1024 && height == 1024) ||
                    (width == 1024 && height == 512) ||
                    (width == 2048 && height == 1024);
                if (!common_loadscreen)
                    score += 0.45;
            }

            if (dimension.packed_tail)
                score += 0.02;

            candidates.push_back({
                kind,
                width,
                height,
                exact_mips,
                dimension.first_mip_size,
                dimension.first_chunk_mips,
                dimension.packed_tail,
                score,
                0.0});
        }
    }

    if (candidates.empty())
        throw ParseError("could not infer texture dimensions or compression format");

    std::sort(candidates.begin(), candidates.end(), [](const TextureLayout& left, const TextureLayout& right) {
        if (left.score != right.score)
            return left.score < right.score;
        if (left.exact_mips != right.exact_mips)
            return left.exact_mips > right.exact_mips;
        return static_cast<std::uint64_t>(left.width) * left.height >
               static_cast<std::uint64_t>(right.width) * right.height;
    });

    auto result = candidates.front();
    if (candidates.size() == 1)
        result.confidence = 1.0;
    else {
        const auto gap = std::max(0.0, candidates[1].score - result.score);
        result.confidence = std::clamp(gap / 0.35, 0.0, 1.0);
    }
    return result;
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
    const std::vector<std::uint8_t>& blocks,
    const std::uint32_t width,
    const std::uint32_t height) {

    const auto blocks_wide = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto blocks_high = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto expected_size = checked_mul(
        checked_mul(blocks_wide, blocks_high, "BC5 block count"),
        16,
        "BC5 data size");
    if (blocks.size() != expected_size)
        throw ParseError("BC5 mip size does not match its dimensions");

    const auto pixel_count = checked_mul(width, height, "normal-map pixel count");
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(checked_mul(pixel_count, 4, "normal-map output size")));

    for (std::uint32_t block_y = 0; block_y < blocks_high; ++block_y) {
        for (std::uint32_t block_x = 0; block_x < blocks_wide; ++block_x) {
            const auto block_index = static_cast<std::uint64_t>(block_y) * blocks_wide + block_x;
            const auto* block = blocks.data() + static_cast<std::size_t>(block_index * 16u);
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
    const std::vector<std::uint8_t>& blocks,
    const std::uint32_t width,
    const std::uint32_t height) {

    return encode_bgra_to_bc3(decode_bc5_to_bgra(blocks, width, height), width, height);
}

void append_dds_header(
    std::vector<std::uint8_t>& output,
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t mip_count,
    const std::uint32_t top_level_size,
    const TextureKind kind) {

    append_le32(output, fourcc('D', 'D', 'S', ' '));
    append_le32(output, 124);

    auto flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_LINEARSIZE;
    if (mip_count > 1)
        flags |= DDSD_MIPMAPCOUNT;
    append_le32(output, flags);
    append_le32(output, height);
    append_le32(output, width);
    append_le32(output, top_level_size);
    append_le32(output, 0);
    append_le32(output, mip_count);
    for (int i = 0; i < 11; ++i)
        append_le32(output, 0);

    append_le32(output, 32);
    append_le32(output, DDPF_FOURCC);
    append_le32(output, texture_fourcc(kind));
    for (int i = 0; i < 5; ++i)
        append_le32(output, 0);

    auto caps = DDSCAPS_TEXTURE;
    if (mip_count > 1)
        caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP;
    append_le32(output, caps);
    append_le32(output, 0);
    append_le32(output, 0);
    append_le32(output, 0);
    append_le32(output, 0);
}

std::vector<std::uint8_t> build_dds(
    const TextureLayout& layout,
    const std::vector<ImageChunk>& chunks,
    std::size_t& exported_mips) {

    std::vector<std::vector<std::uint8_t>> linear_mips;
    linear_mips.reserve(layout.exact_mips);

    auto width = layout.width;
    auto height = layout.height;
    std::uint64_t expected_offset = 0;

    for (std::size_t chunk_index = 0; chunk_index < chunks.size(); ++chunk_index) {
        const auto& chunk = chunks[chunk_index];
        if (linear_mips.size() >= layout.exact_mips)
            break;
        if (chunk.metadata.data_offset != expected_offset)
            break;

        const bool first_multi_mip_chunk = chunk_index == 0 &&
            (layout.first_chunk_mips > 1 || layout.packed_mip_tail);
        if (first_multi_mip_chunk) {
            std::size_t local_offset = 0;
            for (std::size_t mip = 0; mip < layout.first_chunk_mips; ++mip) {
                const auto expected_size = tiled_surface_size(width, height, layout.kind);
                if (expected_size > chunk.raw.size() - local_offset)
                    throw ParseError("packed GreenLight mip chunk is truncated");

                std::vector<std::uint8_t> tiled_level(
                    chunk.raw.begin() + static_cast<std::ptrdiff_t>(local_offset),
                    chunk.raw.begin() + static_cast<std::ptrdiff_t>(local_offset + expected_size));
                auto linear = untile_texture_level(tiled_level, width, height, layout.kind);
                if (layout.kind == TextureKind::Dxn)
                    linear = transcode_bc5_to_dxt5(linear, width, height);
                linear_mips.push_back(std::move(linear));

                local_offset += static_cast<std::size_t>(expected_size);
                width = std::max<std::uint32_t>(1, width / 2u);
                height = std::max<std::uint32_t>(1, height / 2u);
            }
            expected_offset = checked_add(expected_offset, chunk.raw.size(), "DDS mip offset");
            continue;
        }

        const auto expected_size = tiled_surface_size(width, height, layout.kind);
        if (chunk.raw.size() != expected_size)
            break;
        auto linear = untile_texture_level(chunk.raw, width, height, layout.kind);
        if (layout.kind == TextureKind::Dxn)
            linear = transcode_bc5_to_dxt5(linear, width, height);
        linear_mips.push_back(std::move(linear));
        expected_offset = checked_add(expected_offset, chunk.raw.size(), "DDS mip offset");
        width = std::max<std::uint32_t>(1, width / 2u);
        height = std::max<std::uint32_t>(1, height / 2u);
    }

    if (linear_mips.empty())
        throw ParseError("image did not contain a usable mip level");

    std::uint64_t data_size = 0;
    for (const auto& mip : linear_mips)
        data_size = checked_add(data_size, mip.size(), "DDS texture data");

    std::vector<std::uint8_t> dds;
    dds.reserve(static_cast<std::size_t>(128 + data_size));
    append_dds_header(
        dds,
        layout.width,
        layout.height,
        static_cast<std::uint32_t>(linear_mips.size()),
        static_cast<std::uint32_t>(linear_mips.front().size()),
        layout.kind == TextureKind::Dxn ? TextureKind::Dxt5 : layout.kind);
    for (const auto& mip : linear_mips)
        dds.insert(dds.end(), mip.begin(), mip.end());

    exported_mips = linear_mips.size();
    return dds;
}

void write_file(const fs::path& target, const std::vector<std::uint8_t>& data, const bool overwrite) {
    if (!overwrite && fs::exists(target))
        throw ParseError("output file already exists");

    auto temporary = target;
    temporary += ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output)
            throw ParseError("could not create output file");
        output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!output)
            throw ParseError("failed while writing output file");
    }

    std::error_code error;
    if (overwrite)
        fs::remove(target, error);
    error.clear();
    fs::rename(temporary, target, error);
    if (error) {
        fs::remove(temporary, error);
        throw ParseError("could not finalize output file");
    }
}

void write_raw_fallback(
    const fs::path& output_directory,
    const std::string& stem,
    const std::vector<ImageChunk>& chunks,
    const bool overwrite) {

    const auto directory = output_directory / "raw_chunks" / stem;
    std::error_code error;
    fs::create_directories(directory, error);
    if (error)
        throw ParseError("could not create raw fallback directory");

    for (const auto& chunk : chunks) {
        std::ostringstream name;
        name << std::setw(8) << std::setfill('0') << chunk.metadata.data_offset << '_'
             << format_hash(chunk.entry.key.chunk_hash) << ".bin";
        write_file(directory / name.str(), chunk.raw, overwrite);
    }
}

}

ExtractionResult extract_archive(const fs::path& input_path, const ExtractionOptions& options) {
    RandomAccessFile file(input_path);
    const auto sections = read_sections(file);
    const auto entries = read_index(file, sections.index);

    std::unordered_map<std::uint32_t, std::size_t> catalog_counts;
    const auto metadata = read_metadata(file, sections.metadata, catalog_counts);

    std::map<std::uint32_t, std::vector<ImageChunk>> grouped;
    for (const auto& entry : entries) {
        const auto metadata_it = metadata.find(entry.key);
        if (metadata_it == metadata.end())
            throw ParseError("indexed GreenLight chunk is missing its metadata record");
        auto raw = extract_entry(file, sections.data, entry);
        if (raw.size() != metadata_it->second.data_size)
            throw ParseError("extracted chunk size does not match GreenLight metadata");
        grouped[entry.key.image_hash].push_back({entry, metadata_it->second, std::move(raw)});
    }

    for (auto& [image_hash, chunks] : grouped) {
        std::sort(chunks.begin(), chunks.end(), [](const ImageChunk& left, const ImageChunk& right) {
            if (left.metadata.data_offset != right.metadata.data_offset)
                return left.metadata.data_offset < right.metadata.data_offset;
            return left.entry.key.chunk_hash < right.entry.key.chunk_hash;
        });
    }

    ExtractionResult result{};
    result.archive_entries = entries.size();
    result.image_groups = grouped.size();
    result.output_directory = options.output_root / input_path.stem();

    std::error_code error;
    fs::create_directories(result.output_directory, error);
    if (error)
        throw ParseError("could not create output directory");

    std::ofstream manifest(result.output_directory / "manifest.csv", std::ios::trunc);
    if (!manifest)
        throw ParseError("could not create manifest.csv");
    manifest << "image_hash,source_name,format,width,height,catalog_chunks,indexed_chunks,exported_mips,confidence,status,output,error\n";

    ExtractionProgress progress{};
    progress.total = grouped.size();
    if (options.progress_callback)
        options.progress_callback(progress);

    std::unordered_set<std::string> used_names;

    for (const auto& [image_hash, chunks] : grouped) {
        const auto& source_name = chunks.front().metadata.source_name;
        auto stem = sanitize_output_stem(source_name);
        if (stem.empty()) {
            stem = format_hash(image_hash);
            ++result.fallback;
            ++progress.fallback;
        } else {
            ++result.named;
            ++progress.named;
        }

        auto unique_stem = stem;
        const auto lower_stem = to_lower(unique_stem);
        if (!used_names.insert(lower_stem).second) {
            unique_stem += '_' + format_hash(image_hash);
            used_names.insert(to_lower(unique_stem));
        }

        std::string status = "ok";
        std::string output_name;
        std::string error_message;
        std::string format_name;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::size_t exported_mips = 0;
        double confidence = 0.0;

        try {
            const auto layout = infer_layout(source_name, chunks);
            const auto dds = build_dds(layout, chunks, exported_mips);
            output_name = unique_stem + ".dds";
            write_file(result.output_directory / output_name, dds, options.overwrite);

            format_name = texture_kind_name(layout.kind);
            width = layout.width;
            height = layout.height;
            confidence = layout.confidence;
            ++result.converted;
            ++progress.converted;

            const auto catalog_count = catalog_counts.contains(image_hash)
                ? catalog_counts.at(image_hash)
                : chunks.size();
            if (catalog_count > exported_mips)
                result.omitted_tail_mips += catalog_count - exported_mips;
        } catch (const std::exception& exception) {
            status = "raw_only";
            error_message = exception.what();
            try {
                write_raw_fallback(result.output_directory, unique_stem, chunks, options.overwrite);
                output_name = "raw_chunks/" + unique_stem;
            } catch (const std::exception& fallback_exception) {
                error_message += std::string("; raw fallback failed: ") + fallback_exception.what();
            }
            ++result.failed;
            ++progress.failed;
        }

        const auto catalog_count = catalog_counts.contains(image_hash)
            ? catalog_counts.at(image_hash)
            : chunks.size();
        manifest << format_hash(image_hash) << ','
                 << csv_quote(source_name) << ','
                 << csv_quote(format_name) << ','
                 << width << ','
                 << height << ','
                 << catalog_count << ','
                 << chunks.size() << ','
                 << exported_mips << ','
                 << std::fixed << std::setprecision(3) << confidence << ','
                 << status << ','
                 << csv_quote(output_name) << ','
                 << csv_quote(error_message) << '\n';

        ++progress.processed;
        if (options.progress_callback)
            options.progress_callback(progress);
    }

    if (!manifest)
        throw ParseError("failed while writing manifest.csv");
    return result;
}

}
