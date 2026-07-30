#include "xbox_ipak.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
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

namespace xbox_ipak {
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
constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x200;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEX = 0x400;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEX = 0x800;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEY = 0x1000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEY = 0x2000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_POSITIVEZ = 0x4000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_NEGATIVEZ = 0x8000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_ALLFACES =
    DDSCAPS2_CUBEMAP_POSITIVEX | DDSCAPS2_CUBEMAP_NEGATIVEX |
    DDSCAPS2_CUBEMAP_POSITIVEY | DDSCAPS2_CUBEMAP_NEGATIVEY |
    DDSCAPS2_CUBEMAP_POSITIVEZ | DDSCAPS2_CUBEMAP_NEGATIVEZ;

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
    std::string format;
    std::uint32_t data_offset = 0;
    std::uint32_t data_size = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t levels = 0;
    std::uint32_t mip = 0;
    std::uint32_t manual = 0;
};

struct ImageChunk {
    IndexEntry entry;
    MetadataRecord metadata;
};

struct TextureFormat {
    std::uint32_t bytes_per_block = 0;
    std::uint32_t dds_fourcc = 0;
    bool transcode_bc5_to_dxt5 = false;
};

std::string format_hash(const std::uint32_t value) {
    std::ostringstream stream;
    stream << std::uppercase << std::hex << std::setw(8) << std::setfill('0') << value;
    return stream.str();
}

std::string make_output_stem(const std::string& source_name, const std::uint32_t image_hash) {
    std::string name = source_name;
    std::replace(name.begin(), name.end(), '\\', '/');

    const auto separator = name.find_last_of('/');
    if (separator != std::string::npos)
        name.erase(0, separator + 1);

    if (name.size() >= 4) {
        std::string extension = name.substr(name.size() - 4);
        std::transform(extension.begin(), extension.end(), extension.begin(), [](const unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (extension == ".iwi")
            name.resize(name.size() - 4);
    }

    if (!name.empty() && name.front() == '*')
        name.erase(name.begin());

    constexpr std::string_view invalid = "<>:\"/\\|?*";
    for (auto& ch : name) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || invalid.find(ch) != std::string_view::npos)
            ch = '_';
    }

    while (!name.empty() && (name.back() == ' ' || name.back() == '.'))
        name.pop_back();

    if (name.empty())
        name = format_hash(image_hash);

    std::string uppercase = name;
    std::transform(uppercase.begin(), uppercase.end(), uppercase.begin(), [](const unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });
    static const std::unordered_set<std::string> reserved{
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    if (reserved.contains(uppercase))
        name.insert(name.begin(), '_');

    return name;
}

std::string escape_csv(const std::string& value) {
    if (value.find_first_of(",\"\r\n") == std::string::npos)
        return value;

    std::string result = "\"";
    for (const auto ch : value)
        result += ch == '"' ? "\"\"" : std::string(1, ch);
    result += '"';
    return result;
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

TextureFormat get_texture_format(const std::string& name) {
    if (name == "DXT1")
        return {8, fourcc('D', 'X', 'T', '1'), false};
    if (name == "DXT3")
        return {16, fourcc('D', 'X', 'T', '3'), false};
    if (name == "DXT5")
        return {16, fourcc('D', 'X', 'T', '5'), false};
    if (name == "DXN")
        return {16, fourcc('D', 'X', 'T', '5'), true};
    throw ParseError("unsupported Xbox texture format " + name);
}

ArchiveSections read_sections(RandomAccessFile& file) {
    const auto header = file.read(0, kHeaderSize);
    if (!(header[0] == 'I' && header[1] == 'P' && header[2] == 'A' && header[3] == 'K'))
        throw ParseError("invalid Xbox IPAK magic");

    const auto version = read_be32(header.data() + 4);
    if (version != kIpakVersion)
        throw ParseError("unsupported Xbox IPAK version 0x" + format_hash(version));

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
        Section section{
            read_be32(p),
            read_be32(p + 4),
            read_be32(p + 8),
            read_be32(p + 12)
        };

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
        throw ParseError("Xbox IPAK is missing its index, data, or metadata section");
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
    const Section& section) {

    const auto data = file.read(section.offset, section.size);
    std::unordered_map<EntryKey, MetadataRecord, EntryKeyHash> records;
    records.reserve(section.item_count);

    std::size_t position = 0;
    while (position < data.size()) {
        if (data.size() - position < 16)
            throw ParseError("truncated Xbox IPAK metadata record");

        const auto* p = data.data() + position;
        const EntryKey key{read_be32(p), read_be32(p + 4)};
        const auto text_size = read_be32(p + 8);
        if (text_size > data.size() - position - 16)
            throw ParseError("Xbox IPAK metadata text extends past its section");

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

        const std::array<const char*, 9> required{
            "iwi", "format", "offset", "size", "width", "height", "levels", "mip", "manual"
        };
        for (const auto* field : required) {
            if (!fields.contains(field))
                throw ParseError(std::string("Xbox IPAK metadata is missing ") + field);
        }

        MetadataRecord record{};
        record.key = key;
        record.source_name = fields.at("iwi");
        record.format = fields.at("format");
        record.data_offset = parse_decimal(fields.at("offset"), "offset");
        record.data_size = parse_decimal(fields.at("size"), "size");
        record.width = parse_decimal(fields.at("width"), "width");
        record.height = parse_decimal(fields.at("height"), "height");
        record.levels = parse_decimal(fields.at("levels"), "levels");
        record.mip = parse_decimal(fields.at("mip"), "mip");
        record.manual = parse_decimal(fields.at("manual"), "manual");

        if (record.width == 0 || record.height == 0 || record.levels == 0)
            throw ParseError("Xbox IPAK metadata contains a zero texture dimension or level count");
        if (!records.emplace(key, std::move(record)).second)
            throw ParseError("Xbox IPAK contains duplicate metadata keys");

        position += 16 + text_size;
    }

    if (section.item_count != 0 && records.size() != section.item_count)
        throw ParseError("Xbox IPAK metadata count does not match its section header");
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
            throw ParseError("truncated Xbox IPAK block header");

        const auto header = file.read(position, kBlockHeaderSize);
        const auto command_count = static_cast<std::uint32_t>(header[0]);
        const auto logical_offset = read_be24(header.data() + 1);
        if (command_count > kMaxBlockCommands)
            throw ParseError("Xbox IPAK block has more than 31 commands");
        if (logical_offset != output.size())
            throw ParseError("Xbox IPAK block logical offset does not match extracted size");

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
            throw ParseError("Xbox IPAK commands extend past their indexed entry");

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

std::vector<std::uint8_t> untile_texture_level(
    const std::vector<std::uint8_t>& tiled,
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t bytes_per_block,
    const std::uint32_t source_offset_x_blocks = 0,
    const std::uint32_t source_offset_y_blocks = 0) {

    const auto aligned_width = static_cast<std::uint32_t>(align_to(width, 128));
    const auto aligned_height = static_cast<std::uint32_t>(align_to(height, 128));
    const auto tiled_block_width = aligned_width / 4u;
    const auto tiled_block_height = aligned_height / 4u;
    const auto output_block_width = std::max<std::uint32_t>(1, (width + 3u) / 4u);
    const auto output_block_height = std::max<std::uint32_t>(1, (height + 3u) / 4u);
    const auto log_bytes_per_block = integer_log2(bytes_per_block);

    const auto output_size = checked_mul(
        checked_mul(output_block_width, output_block_height, "linear block count"),
        bytes_per_block,
        "linear texture size");
    if (output_size > kMaxEntryOutput)
        throw ParseError("linear texture exceeds the configured output-size limit");

    std::vector<std::uint8_t> linear(static_cast<std::size_t>(output_size));
    const auto tiled_block_count = checked_mul(tiled_block_width, tiled_block_height, "tiled block count");

    for (std::uint32_t y = 0; y < output_block_height; ++y) {
        for (std::uint32_t x = 0; x < output_block_width; ++x) {
            const auto source_x = x + source_offset_x_blocks;
            const auto source_y = y + source_offset_y_blocks;
            if (source_x >= tiled_block_width || source_y >= tiled_block_height)
                throw ParseError("Xbox tiled source coordinates fall outside the aligned surface");
            const auto source_block = tiled_offset(source_x, source_y, tiled_block_width, log_bytes_per_block);
            if (source_block >= tiled_block_count)
                throw ParseError("Xbox tiled address falls outside its aligned surface");

            const auto source_offset = checked_mul(source_block, bytes_per_block, "tiled source offset");
            const auto destination_block = checked_add(
                checked_mul(y, output_block_width, "linear destination row"),
                x,
                "linear destination block");
            const auto destination_offset = checked_mul(destination_block, bytes_per_block, "linear destination offset");

            if (source_offset + bytes_per_block > tiled.size())
                throw ParseError("Xbox tiled texture data is shorter than the addressed surface");

            std::copy_n(
                tiled.data() + static_cast<std::size_t>(source_offset),
                bytes_per_block,
                linear.data() + static_cast<std::size_t>(destination_offset));
        }
    }

    for (std::size_t i = 0; i + 1 < linear.size(); i += 2)
        std::swap(linear[i], linear[i + 1]);
    return linear;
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
    const TextureFormat& format,
    const bool cubemap = false) {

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
    append_le32(output, format.dds_fourcc);
    for (int i = 0; i < 5; ++i)
        append_le32(output, 0);

    auto caps = DDSCAPS_TEXTURE;
    if (cubemap)
        caps |= DDSCAPS_COMPLEX;
    if (mip_count > 1)
        caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP;
    append_le32(output, caps);
    append_le32(output, cubemap ? DDSCAPS2_CUBEMAP | DDSCAPS2_CUBEMAP_ALLFACES : 0);
    append_le32(output, 0);
    append_le32(output, 0);
    append_le32(output, 0);

}

std::vector<std::uint8_t> build_dds(
    RandomAccessFile& file,
    const Section& data_section,
    std::vector<ImageChunk> chunks,
    std::size_t& omitted_tail_mips) {

    if (chunks.empty())
        throw ParseError("image has no indexed chunks");

    std::sort(chunks.begin(), chunks.end(), [](const ImageChunk& left, const ImageChunk& right) {
        if (left.metadata.mip != right.metadata.mip)
            return left.metadata.mip < right.metadata.mip;
        return left.metadata.data_offset < right.metadata.data_offset;
    });

    const auto texture_format = get_texture_format(chunks.front().metadata.format);
    const auto first_mip = chunks.front().metadata.mip;
    std::vector<std::vector<std::uint8_t>> linear_mips;
    linear_mips.reserve(chunks.size());

    std::uint32_t expected_mip = first_mip;
    for (const auto& chunk : chunks) {
        if (chunk.metadata.manual == 5)
            throw ParseError("reflection-probe layout is not supported yet");
        if (chunk.metadata.format != chunks.front().metadata.format)
            throw ParseError("image chunks use different texture formats");
        if (chunk.metadata.mip < expected_mip)
            continue;
        if (chunk.metadata.mip != expected_mip)
            break;

        auto tiled = extract_entry(file, data_section, chunk.entry);
        if (tiled.size() != chunk.metadata.data_size)
            throw ParseError("extracted chunk size does not match Xbox metadata");

        auto linear = untile_texture_level(
            tiled,
            chunk.metadata.width,
            chunk.metadata.height,
            texture_format.bytes_per_block);
        if (texture_format.transcode_bc5_to_dxt5)
            linear = transcode_bc5_to_dxt5(linear, chunk.metadata.width, chunk.metadata.height);
        linear_mips.push_back(std::move(linear));

        if (chunk.metadata.levels > 1)
            omitted_tail_mips += chunk.metadata.levels - 1;
        ++expected_mip;
    }

    if (linear_mips.empty())
        throw ParseError("image did not contain a usable mip level");

    const auto& first = chunks.front().metadata;
    std::uint64_t data_size = 0;
    for (const auto& mip : linear_mips)
        data_size = checked_add(data_size, mip.size(), "DDS texture data");

    std::vector<std::uint8_t> dds;
    dds.reserve(static_cast<std::size_t>(128 + data_size));
    append_dds_header(
        dds,
        first.width,
        first.height,
        static_cast<std::uint32_t>(linear_mips.size()),
        static_cast<std::uint32_t>(linear_mips.front().size()),
        texture_format);

    for (const auto& mip : linear_mips)
        dds.insert(dds.end(), mip.begin(), mip.end());
    return dds;
}

std::pair<std::uint32_t, std::uint32_t> packed_mip_offset_blocks(
    const std::uint32_t packed_mip_index) {

    std::uint32_t x = 0;
    std::uint32_t y = 0;
    if (packed_mip_index < 3)
        x = 16u >> packed_mip_index;
    else
        y = 16u >> (packed_mip_index - 2u);
    return {x / 4u, y / 4u};
}

std::vector<std::uint8_t> build_reflection_probe_dds(
    RandomAccessFile& file,
    const Section& data_section,
    std::vector<ImageChunk> chunks,
    std::size_t& exported_mips) {

    if (chunks.empty())
        throw ParseError("reflection probe has no indexed chunks");

    std::sort(chunks.begin(), chunks.end(), [](const ImageChunk& left, const ImageChunk& right) {
        return left.metadata.data_offset < right.metadata.data_offset;
    });

    const auto texture_format = get_texture_format(chunks.front().metadata.format);
    constexpr std::uint32_t face_count = 6;
    constexpr std::uint32_t base_dimension = 128;
    const auto padded_face_size = checked_mul(
        checked_mul(32, 32, "reflection-probe padded block count"),
        texture_format.bytes_per_block,
        "reflection-probe padded face size");

    std::uint64_t packed_size = 0;
    for (const auto& chunk : chunks) {
        if (chunk.metadata.manual != 5)
            throw ParseError("image group mixes reflection-probe and regular chunks");
        if (chunk.metadata.format != chunks.front().metadata.format)
            throw ParseError("reflection-probe chunks use different texture formats");
        packed_size = std::max(
            packed_size,
            checked_add(chunk.metadata.data_offset, chunk.metadata.data_size, "reflection-probe data size"));
    }

    if (packed_size == 0 || packed_size % padded_face_size != 0)
        throw ParseError("reflection-probe data does not contain whole tiled face surfaces");

    const auto surface_count = packed_size / padded_face_size;
    if (surface_count % face_count != 0)
        throw ParseError("reflection-probe surface count is not divisible by six faces");

    const auto mip_count64 = surface_count / face_count;
    if (mip_count64 == 0 || mip_count64 > 8)
        throw ParseError("unsupported reflection-probe mip count");
    const auto mip_count = static_cast<std::uint32_t>(mip_count64);
    exported_mips = mip_count;

    std::vector<std::uint8_t> packed(static_cast<std::size_t>(packed_size));
    std::vector<bool> written(static_cast<std::size_t>(packed_size));
    for (const auto& chunk : chunks) {
        const auto raw = extract_entry(file, data_section, chunk.entry);
        if (raw.size() != chunk.metadata.data_size)
            throw ParseError("extracted reflection-probe chunk size does not match Xbox metadata");

        const auto destination = static_cast<std::size_t>(chunk.metadata.data_offset);
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (written[destination + i])
                throw ParseError("reflection-probe chunks overlap");
            packed[destination + i] = raw[i];
            written[destination + i] = true;
        }
    }
    if (std::find(written.begin(), written.end(), false) != written.end())
        throw ParseError("reflection-probe chunks leave gaps in the packed data");

    std::vector<std::vector<std::vector<std::uint8_t>>> faces(
        face_count,
        std::vector<std::vector<std::uint8_t>>(mip_count));

    for (std::uint32_t mip = 0; mip < mip_count; ++mip) {
        const auto dimension = std::max<std::uint32_t>(1, base_dimension >> mip);
        for (std::uint32_t face = 0; face < face_count; ++face) {
            const auto surface_index = static_cast<std::uint64_t>(mip) * face_count + face;
            const auto surface_offset = checked_mul(surface_index, padded_face_size, "reflection-probe surface offset");
            const auto begin = packed.begin() + static_cast<std::ptrdiff_t>(surface_offset);
            const auto end = begin + static_cast<std::ptrdiff_t>(padded_face_size);
            const std::vector<std::uint8_t> tiled(begin, end);
            std::uint32_t source_offset_x = 0;
            std::uint32_t source_offset_y = 0;
            if (dimension <= 16) {
                const auto packed_base_mip = integer_log2(base_dimension) - 4u;
                const auto offsets = packed_mip_offset_blocks(mip - packed_base_mip);
                source_offset_x = offsets.first;
                source_offset_y = offsets.second;
            }
            auto linear = untile_texture_level(
                tiled,
                dimension,
                dimension,
                texture_format.bytes_per_block,
                source_offset_x,
                source_offset_y);
            if (texture_format.transcode_bc5_to_dxt5)
                linear = transcode_bc5_to_dxt5(linear, dimension, dimension);
            faces[face][mip] = std::move(linear);
        }
    }

    std::uint64_t linear_size = 0;
    for (const auto& face : faces) {
        for (const auto& mip : face)
            linear_size = checked_add(linear_size, mip.size(), "reflection-probe DDS data");
    }

    std::vector<std::uint8_t> dds;
    dds.reserve(static_cast<std::size_t>(128 + linear_size));
    append_dds_header(
        dds,
        base_dimension,
        base_dimension,
        mip_count,
        static_cast<std::uint32_t>(faces.front().front().size()),
        texture_format,
        true);

    for (const auto& face : faces) {
        for (const auto& mip : face)
            dds.insert(dds.end(), mip.begin(), mip.end());
    }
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
        fs::remove(temporary);
        throw ParseError("could not finalize output file: " + error.message());
    }
}

void save_raw_chunks(
    RandomAccessFile& file,
    const Section& data_section,
    const fs::path& output_directory,
    const std::vector<ImageChunk>& chunks,
    const bool overwrite) {

    const auto raw_directory = output_directory / "raw_chunks";
    fs::create_directories(raw_directory);
    for (const auto& chunk : chunks) {
        try {
            const auto raw = extract_entry(file, data_section, chunk.entry);
            const auto name = format_hash(chunk.entry.key.image_hash) + "_" +
                              format_hash(chunk.entry.key.chunk_hash) + ".bin";
            write_file(raw_directory / name, raw, overwrite);
        } catch (...) {
        }
    }
}

void remove_raw_chunks(const fs::path& output_directory, const std::uint32_t image_hash) {
    const auto raw_directory = output_directory / "raw_chunks";
    if (!fs::exists(raw_directory))
        return;

    const auto prefix = format_hash(image_hash) + "_";
    std::error_code error;
    for (const auto& item : fs::directory_iterator(raw_directory, error)) {
        if (error)
            break;
        if (item.is_regular_file() && item.path().filename().string().starts_with(prefix))
            fs::remove(item.path(), error);
    }
    error.clear();
    if (fs::is_empty(raw_directory, error) && !error)
        fs::remove(raw_directory, error);
}

}

ExtractionResult extract_archive(const fs::path& input_path, const ExtractionOptions& options) {
    if (lzo_init() != LZO_E_OK)
        throw ParseError("MiniLZO initialization failed");

    RandomAccessFile file(input_path);
    const auto sections = read_sections(file);
    const auto entries = read_index(file, sections.index);
    const auto metadata = read_metadata(file, sections.metadata);

    std::map<std::uint32_t, std::vector<ImageChunk>> images;
    for (const auto& entry : entries) {
        const auto found = metadata.find(entry.key);
        if (found == metadata.end())
            throw ParseError("indexed Xbox IPAK chunk has no matching metadata record");
        images[entry.key.image_hash].push_back({entry, found->second});
    }

    ExtractionResult result{};
    result.archive_entries = entries.size();
    result.image_groups = images.size();

    const auto absolute_input = fs::absolute(input_path);
    const auto output_root = options.output_root.empty()
        ? absolute_input.parent_path() / "exported_files"
        : options.output_root;
    result.output_directory = output_root / absolute_input.stem();
    fs::create_directories(result.output_directory);

    std::ofstream manifest(result.output_directory / "manifest.csv", std::ios::trunc);
    if (!manifest)
        throw ParseError("could not create manifest.csv");
    manifest << "image_hash,source_name,format,width,height,indexed_chunks,exported_mips,omitted_tail_mips,status,output,error\n";

    if (options.progress_callback)
        options.progress_callback({0, result.image_groups, 0, 0, 0, 0, 0});

    std::unordered_map<std::string, std::uint32_t> used_output_names;
    std::size_t processed = 0;
    for (auto& [image_hash, chunks] : images) {
        std::string status = "ok";
        std::string output_name;
        std::string error;
        std::size_t exported_mips = 0;
        std::size_t omitted_for_image = 0;

        const auto& metadata_record = chunks.front().metadata;
        auto output_stem = make_output_stem(metadata_record.source_name, image_hash);
        if (output_stem == format_hash(image_hash))
            ++result.fallback;
        else
            ++result.named;

        auto normalized_stem = output_stem;
        std::transform(normalized_stem.begin(), normalized_stem.end(), normalized_stem.begin(), [](const unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        const auto [used, inserted] = used_output_names.emplace(normalized_stem, image_hash);
        if (!inserted && used->second != image_hash)
            output_stem += "_" + format_hash(image_hash);

        try {
            if (metadata_record.manual == 5) {
                auto dds = build_reflection_probe_dds(file, sections.data, chunks, exported_mips);
                output_name = output_stem + ".dds";
                write_file(result.output_directory / output_name, dds, options.overwrite);
                remove_raw_chunks(result.output_directory, image_hash);
                ++result.converted;
            } else {
                auto dds = build_dds(file, sections.data, chunks, omitted_for_image);
                output_name = output_stem + ".dds";
                write_file(result.output_directory / output_name, dds, options.overwrite);
                remove_raw_chunks(result.output_directory, image_hash);
                ++result.converted;

                std::sort(chunks.begin(), chunks.end(), [](const ImageChunk& left, const ImageChunk& right) {
                    return left.metadata.mip < right.metadata.mip;
                });
                auto expected = chunks.front().metadata.mip;
                for (const auto& chunk : chunks) {
                    if (chunk.metadata.mip != expected)
                        break;
                    ++exported_mips;
                    ++expected;
                }
            }
        } catch (const std::exception& exception) {
            status = "failed";
            error = exception.what();
            ++result.failed;
            save_raw_chunks(file, sections.data, result.output_directory, chunks, options.overwrite);
        }

        result.omitted_tail_mips += omitted_for_image;
        manifest << format_hash(image_hash) << ','
                 << escape_csv(metadata_record.source_name) << ','
                 << metadata_record.format << ','
                 << metadata_record.width << ','
                 << metadata_record.height << ','
                 << chunks.size() << ','
                 << exported_mips << ','
                 << omitted_for_image << ','
                 << status << ','
                 << escape_csv(output_name) << ','
                 << escape_csv(error) << '\n';

        ++processed;
        if (options.progress_callback) {
            options.progress_callback({
                processed,
                result.image_groups,
                result.converted,
                result.failed,
                result.skipped,
                result.named,
                result.fallback
            });
        }
    }

    return result;
}

}
