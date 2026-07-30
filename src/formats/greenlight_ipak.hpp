#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>

namespace greenlight_ipak {

struct ExtractionProgress {
    std::size_t processed = 0;
    std::size_t total = 0;
    std::size_t converted = 0;
    std::size_t failed = 0;
    std::size_t skipped = 0;
    std::size_t named = 0;
    std::size_t fallback = 0;
};

using ProgressCallback = std::function<void(const ExtractionProgress&)>;

struct ExtractionOptions {
    bool overwrite = true;
    std::filesystem::path output_root;
    ProgressCallback progress_callback;
};

struct ExtractionResult {
    std::size_t archive_entries = 0;
    std::size_t image_groups = 0;
    std::size_t converted = 0;
    std::size_t failed = 0;
    std::size_t skipped = 0;
    std::size_t named = 0;
    std::size_t fallback = 0;
    std::size_t omitted_tail_mips = 0;
    std::filesystem::path output_directory;
};

ExtractionResult extract_archive(
    const std::filesystem::path& input_path,
    const ExtractionOptions& options);

}
