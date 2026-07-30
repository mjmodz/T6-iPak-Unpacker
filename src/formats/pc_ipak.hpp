#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>

namespace pc_ipak {

struct ExtractionProgress {
    std::size_t processed = 0;
    std::size_t total = 0;
    std::size_t converted = 0;
    std::size_t failed = 0;
    std::size_t named = 0;
    std::size_t fallback = 0;
};

using ProgressCallback = std::function<void(const ExtractionProgress&)>;

struct ExtractionOptions {
    bool verify_only = false;
    bool overwrite = true;
    std::filesystem::path output_root;
    ProgressCallback progress_callback;
};

struct ExtractionResult {
    std::size_t total = 0;
    std::size_t converted = 0;
    std::size_t failed = 0;
    std::size_t named = 0;
    std::size_t fallback = 0;
    std::filesystem::path output_directory;
};

ExtractionResult extract_archive(const std::filesystem::path& input_path, const ExtractionOptions& options);

}
