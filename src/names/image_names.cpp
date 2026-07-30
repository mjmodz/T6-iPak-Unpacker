#include "image_names.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

constexpr std::array<std::uint8_t, 10> kHeaderAndSegmentKey{
    0xA3, 0x87, 0x83, 0x79, 0x73, 0x77, 0xBB, 0x71, 0x61, 0x7E};

constexpr std::array<std::uint8_t, 32> kPayloadKey{
    0x0D, 0x9B, 0xDD, 0x0B, 0x0F, 0xBF, 0xB2, 0x1F,
    0x61, 0xA6, 0x2E, 0x2E, 0x48, 0x1A, 0x4E, 0x18,
    0x0E, 0x4A, 0xF5, 0x42, 0xDA, 0xAF, 0xEB, 0x23,
    0x19, 0x4E, 0x09, 0x03, 0x38, 0x2E, 0x57, 0x2C};

constexpr std::size_t kHeaderSize = 24;
constexpr std::size_t kChunkSize = 0xFFFF;
constexpr std::size_t kMaximumFileSize = 64u * 1024u * 1024u;
constexpr std::size_t kMaximumRecordCount = 2'000'000u;
constexpr std::size_t kMaximumDecodedSize = 256u * 1024u * 1024u;

std::unordered_map<std::uint32_t, std::string> g_names;
std::mutex g_names_mutex;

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

void write_error(char* buffer, const std::size_t buffer_size, const std::string& message) {
    if (buffer == nullptr || buffer_size == 0)
        return;
    const auto amount = (std::min)(buffer_size - 1, message.size());
    std::memcpy(buffer, message.data(), amount);
    buffer[amount] = '\0';
}

fs::path path_from_utf8(const char* text) {
#ifdef _WIN32
    const auto required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, nullptr, 0);
    if (required <= 0)
        throw std::runtime_error("the name database path is not valid UTF-8");
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide.data(), required) <= 0)
        throw std::runtime_error("could not convert the name database path");
    wide.resize(static_cast<std::size_t>(required - 1));
    return fs::path(wide);
#else
    return fs::path(text);
#endif
}

std::vector<std::uint8_t> read_binary_file(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        throw std::runtime_error("could not open " + path.string());

    stream.seekg(0, std::ios::end);
    const auto end = stream.tellg();
    if (end < 0)
        throw std::runtime_error("could not determine the size of " + path.string());
    const auto size = static_cast<std::uint64_t>(end);
    if (size > kMaximumFileSize)
        throw std::runtime_error("name database is larger than the safety limit: " + path.string());

    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    stream.seekg(0, std::ios::beg);
    if (!data.empty()) {
        stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (stream.gcount() != static_cast<std::streamsize>(data.size()))
            throw std::runtime_error("unexpected end of name database: " + path.string());
    }
    return data;
}

class BitReader {
public:
    explicit BitReader(const std::vector<std::uint8_t>& bytes) : bytes_(bytes) {}

    bool can_read(const unsigned bit_count) const {
        return bit_position_ <= bytes_.size() * 8ull &&
               bit_count <= bytes_.size() * 8ull - bit_position_;
    }

    std::uint32_t read(const unsigned bit_count) {
        if (bit_count > 32)
            throw std::runtime_error("invalid TILK bit count");
        if (bit_position_ > bytes_.size() * 8ull ||
            bit_count > bytes_.size() * 8ull - bit_position_)
            throw std::runtime_error("unexpected end of compressed TILK payload");

        std::uint32_t value = 0;
        for (unsigned i = 0; i < bit_count; ++i) {
            const auto position = bit_position_ + i;
            const auto bit = (bytes_[position / 8] >> (position % 8)) & 1u;
            value |= static_cast<std::uint32_t>(bit) << i;
        }
        bit_position_ += bit_count;
        return value;
    }

private:
    const std::vector<std::uint8_t>& bytes_;
    std::size_t bit_position_ = 0;
};

bool is_valid_name(const std::string& name) {
    if (name.empty())
        return false;
    for (const unsigned char ch : name) {
        if (ch < 0x20u || ch == 0x7Fu)
            return false;
    }
    return true;
}

void parse_records(
    const std::vector<std::uint8_t>& decoded,
    std::size_t& parse_position,
    const std::uint32_t declared_count,
    std::uint32_t& parsed_count,
    std::unordered_map<std::uint32_t, std::string>& destination) {

    while (parsed_count < declared_count && parse_position + 5 <= decoded.size()) {
        const auto hash = read_u32(decoded.data() + parse_position);
        const auto length = static_cast<std::size_t>(decoded[parse_position + 4]);
        if (parse_position + 5 + length > decoded.size())
            break;

        std::string name(
            reinterpret_cast<const char*>(decoded.data() + parse_position + 5),
            length);
        if (is_valid_name(name))
            destination.try_emplace(hash, std::move(name));

        parse_position += 5 + length;
        ++parsed_count;
    }
}

void decompress_records(
    const std::vector<std::uint8_t>& compressed,
    const std::uint32_t declared_count,
    std::unordered_map<std::uint32_t, std::string>& destination) {

    BitReader bits(compressed);
    std::vector<std::uint8_t> decoded;
    decoded.reserve(std::min<std::size_t>(kMaximumDecodedSize, declared_count * 40ull));

    std::size_t parse_position = 0;
    std::uint32_t parsed_count = 0;

    while (parsed_count < declared_count) {
        std::vector<std::uint8_t> chunk;
        chunk.reserve(kChunkSize);

        while (chunk.size() < kChunkSize) {
            if (!bits.can_read(1))
                break;
            const auto is_match = bits.read(1);
            if (is_match == 0) {
                if (!bits.can_read(8))
                    break;
                chunk.push_back(static_cast<std::uint8_t>(bits.read(8)));
                continue;
            }

            if (!bits.can_read(16))
                break;
            const auto distance = static_cast<std::size_t>(bits.read(11));
            const auto length = static_cast<std::size_t>(bits.read(5)) + 3;
            if (distance == 0 || distance > chunk.size())
                throw std::runtime_error("invalid back-reference in compressed TILK payload");

            auto source = chunk.size() - distance;
            for (std::size_t i = 0; i < length && chunk.size() < kChunkSize; ++i) {
                chunk.push_back(chunk[source]);
                ++source;
            }
        }

        if (chunk.empty())
            throw std::runtime_error("compressed TILK payload ended before all records were decoded");
        if (decoded.size() > kMaximumDecodedSize - chunk.size())
            throw std::runtime_error("decoded TILK data exceeds the safety limit");
        decoded.insert(decoded.end(), chunk.begin(), chunk.end());
        parse_records(decoded, parse_position, declared_count, parsed_count, destination);
    }

    if (parsed_count != declared_count)
        throw std::runtime_error("TILK record count does not match its header");
}

void load_tilk(
    const fs::path& path,
    std::unordered_map<std::uint32_t, std::string>& destination) {

    auto file = read_binary_file(path);
    if (file.size() < kHeaderSize ||
        file[0] != 'T' || file[1] != 'I' || file[2] != 'L' || file[3] != 'K')
        throw std::runtime_error("invalid TILK header in " + path.string());

    for (std::size_t i = 4; i < kHeaderSize; ++i)
        file[i] ^= kHeaderAndSegmentKey[(i - 4) % kHeaderAndSegmentKey.size()];

    const auto record_count = read_u32(file.data() + 4);
    const auto payload_size = read_u32(file.data() + 8);
    const auto version = read_u16(file.data() + 12);
    const auto method = read_u16(file.data() + 14);
    const auto secondary_offset = read_u32(file.data() + 16);
    const auto secondary_length = read_u32(file.data() + 20);

    if (record_count > kMaximumRecordCount)
        throw std::runtime_error("TILK record count exceeds the safety limit in " + path.string());
    if (version != 5)
        throw std::runtime_error("unsupported TILK version in " + path.string());
    if (method != 1)
        throw std::runtime_error("unsupported TILK compression method in " + path.string());
    if (payload_size != file.size() - kHeaderSize)
        throw std::runtime_error("TILK payload size does not match the file in " + path.string());
    if (secondary_offset > payload_size || secondary_length > payload_size - secondary_offset)
        throw std::runtime_error("invalid TILK secondary XOR range in " + path.string());

    std::vector<std::uint8_t> payload(file.begin() + static_cast<std::ptrdiff_t>(kHeaderSize), file.end());
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] ^= kPayloadKey[i % kPayloadKey.size()];
    for (std::size_t i = 0; i < secondary_length; ++i)
        payload[secondary_offset + i] ^= kHeaderAndSegmentKey[i % kHeaderAndSegmentKey.size()];

    decompress_records(payload, record_count, destination);
}


std::string trim(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0)
        value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0)
        value.pop_back();
    return value;
}

std::vector<std::string> parse_csv_row(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    bool quoted = false;
    for (std::size_t i = 0; i <= line.size(); ++i) {
        const char ch = i < line.size() ? line[i] : ',';
        if (quoted) {
            if (ch == '"' && i + 1 < line.size() && line[i + 1] == '"') {
                field.push_back('"');
                ++i;
            } else if (ch == '"') {
                quoted = false;
            } else {
                field.push_back(ch);
            }
        } else if (ch == '"') {
            quoted = true;
        } else if (ch == ',') {
            fields.push_back(field);
            field.clear();
        } else {
            field.push_back(ch);
        }
    }
    return fields;
}

void load_image_names(
    const fs::path& path,
    std::unordered_map<std::uint32_t, std::string>& destination) {

    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        throw std::runtime_error("could not open " + path.string());

    std::string line;
    std::size_t line_number = 0;
    while (std::getline(stream, line)) {
        ++line_number;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line_number == 1 && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEFu &&
            static_cast<unsigned char>(line[1]) == 0xBBu &&
            static_cast<unsigned char>(line[2]) == 0xBFu)
            line.erase(0, 3);

        const auto trimmed = trim(line);
        if (trimmed.empty() || trimmed.front() == '#')
            continue;

        const auto fields = parse_csv_row(line);
        if (fields.size() < 2)
            throw std::runtime_error("invalid image_names.csv row " + std::to_string(line_number));

        auto hash_text = trim(fields[0]);
        auto name = trim(fields[1]);
        std::string lowered_hash = hash_text;
        std::transform(lowered_hash.begin(), lowered_hash.end(), lowered_hash.begin(),
                       [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (line_number == 1 && lowered_hash == "name_hash")
            continue;
        if (hash_text.starts_with("0x") || hash_text.starts_with("0X"))
            hash_text.erase(0, 2);
        if (hash_text.empty() || hash_text.size() > 8 ||
            !std::all_of(hash_text.begin(), hash_text.end(), [](const unsigned char ch) {
                return std::isxdigit(ch) != 0;
            }))
            throw std::runtime_error("invalid hash in image_names.csv row " + std::to_string(line_number));
        if (!is_valid_name(name))
            throw std::runtime_error("invalid name in image_names.csv row " + std::to_string(line_number));

        const auto parsed = std::stoul(hash_text, nullptr, 16);
        const auto hash = static_cast<std::uint32_t>(parsed);
        destination.try_emplace(hash, std::move(name));
    }
    if (stream.bad())
        throw std::runtime_error("failed while reading " + path.string());
}

}

bool image_names::load(
    const char* directory,
    char* error_buffer,
    const std::size_t error_buffer_size) {

    try {
        if (directory == nullptr || *directory == '\0')
            throw std::runtime_error("the name database directory was not supplied");

        const fs::path names_directory = path_from_utf8(directory);
        if (!fs::is_directory(names_directory))
            throw std::runtime_error("name database directory was not found: " + names_directory.string());

        std::vector<fs::path> files;
        for (const auto& item : fs::directory_iterator(names_directory)) {
            if (!item.is_regular_file())
                continue;
            auto extension = item.path().extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (extension == ".tilk")
                files.push_back(item.path());
        }
        std::sort(files.begin(), files.end());
        if (files.empty())
            throw std::runtime_error("no .tilk name databases were found in " + names_directory.string());

        std::unordered_map<std::uint32_t, std::string> loaded;
        for (const auto& file : files)
            load_tilk(file, loaded);

        const auto image_names_file = names_directory / "image_names.csv";
        if (fs::is_regular_file(image_names_file))
            load_image_names(image_names_file, loaded);

        if (loaded.empty())
            throw std::runtime_error("the name databases did not contain any usable names");

        {
            const std::lock_guard<std::mutex> lock(g_names_mutex);
            g_names = std::move(loaded);
        }
        write_error(error_buffer, error_buffer_size, "");
        return true;
    } catch (const std::exception& ex) {
        write_error(error_buffer, error_buffer_size, ex.what());
        return false;
    }
}

bool image_names::find(
    const std::uint32_t hash,
    char* output_buffer,
    const std::size_t output_buffer_size) {

    if (output_buffer == nullptr || output_buffer_size == 0)
        return false;

    const std::lock_guard<std::mutex> lock(g_names_mutex);
    const auto found = g_names.find(hash);
    if (found == g_names.end() || found->second.size() + 1 > output_buffer_size) {
        output_buffer[0] = '\0';
        return false;
    }

    std::memcpy(output_buffer, found->second.c_str(), found->second.size() + 1);
    return true;
}

std::size_t image_names::count() {
    const std::lock_guard<std::mutex> lock(g_names_mutex);
    return g_names.size();
}

void image_names::clear() {
    const std::lock_guard<std::mutex> lock(g_names_mutex);
    g_names.clear();
}
